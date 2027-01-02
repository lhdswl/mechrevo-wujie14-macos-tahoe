/*
 * NinpiaFramebuffer.cpp — Clean-room 4-head AMD DCN 3.1.4 IOFramebuffer implementation.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include "NinpiaFramebuffer.hpp"
#include "NinpiaAccelerator.hpp"
#include "NinpiaBacklight.hpp"
#include "ninpia/NinpiaKmdAbi.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/i2c/IOI2CInterface.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/OSAtomic.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <kern/clock.h>

#define super IOFramebuffer
OSDefineMetaClassAndStructors(NinpiaAMDFramebuffer, IOFramebuffer);

namespace {

static NinpiaAMDFramebuffer *gHeads[NinpiaAMDFramebuffer::kMaxHeads] = {};
static volatile uint32_t     gHeadAlloc = 0;

/* Shared DCN 3.1.4 VMID15 flat page-table state across all 4 heads (20 x 40 MiB = 1600 KiB @ +0x2600000).
 * Canonical lock order across NinpiaDisplay: fVblLock -> fLock -> gZcVmLock (NEVER inverted!). */
static IOLock      *gZcVmLock        = nullptr;
static IOMemoryMap *gZcPtMap         = nullptr;
static bool         gZcVmReady       = false;
static bool         gZcPowerDirty    = true;
static uint32_t     gZcVmGen         = 1u;
static uint32_t     gZcHeadCleanMask = 0u;

/* Runtime tunable sysctls (debug.ninpia_fb_*) */
static int gFbZeroCopy        = 0; /* Boot on fast WC BAR0 (~0.8 ms); toggle 1 live for 2-6 us DCN VMID15 ZC */
static int gFbZc10Bit         = 1; /* 1 = native DCN 3.1.4 10-bit 'l10r' (ARGB2101010) hardware zero-copy */
static int gFbAsyncFlip       = 1;
static int gFbZcFaults        = 0;
static int gFbDrr             = 0; /* Armed by ninpiaboot/ninpiappcd ONLY after DPCD/EDID VRR probe confirms panel support */
static int gFbDrrAuto         = 1;
static int gFbDrrHz           = 0;
static int gFbDrrIdleHz       = 48;
static int gFbDrrIdleMs       = 400;
static int gFbVblStaged       = 1;
static int gFbVblIdleRelax    = 0; /* Phase 3B: opt-in safe 48->20 Hz idle VBL relaxation (default OFF) */
static int gFbHwVbl           = 1; /* Wave 3: true HW DCN OTG VUPDATE_NO_LOCK VBL via IH v6.0 (default ON, toggleable) */
static volatile NinpiaVblRegFn gKmdVblRegFn = nullptr;
static volatile NinpiaVblCtlFn gKmdVblCtlFn = nullptr;
static volatile bool           gKmdVblCbRegistered = false;
static int gFbGamma           = 1;
static int gFbGammaRgb        = 0;
static int gFbCsc             = 0; /* Phase 3A: DCN 3.1.4 MPC_OUT0_CSC preset (0=bypass,1=sRGB,2=D55,3=vivid) */
static int gFbPsr             = 0; /* Phase 3D: gated experimental eDP PSR1 (default OFF; LINK_TRAIN_REQ=1 safe) */
static int gFbDeflashAuto     = 1;
static int gFbHold            = 0;
static int gFbWakeCurtain     = 0;
static int gBlZeroGuard       = 0;
static volatile SInt64 gVblSeq[NinpiaAMDFramebuffer::kMaxHeads] = {};
static volatile SInt64 gHead0Flips = 0;

static void resolveKmdVblHooks(IOPCIDevice *pci) {
    if (!pci) return;
    if (__atomic_load_n(&gKmdVblRegFn, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&gKmdVblCtlFn, __ATOMIC_ACQUIRE)) {
        return;
    }
    OSIterator *it = pci->getClientIterator();
    if (!it) return;
    bool found = false;
    for (int tries = 0; tries < 4 && !found; tries++) {
        while (OSObject *obj = it->getNextObject()) {
            if (IOService *svc = OSDynamicCast(IOService, obj)) {
                if (svc->metaCast(NINPIA_SERVICE_NAME) != nullptr && !svc->isInactive()) {
                    if (OSNumber *rn = OSDynamicCast(OSNumber, svc->getProperty(NINPIA_PROP_VBL_REG_CB))) {
                        const uint64_t addr = rn->unsigned64BitValue();
                        if (addr != 0ull)
                            __atomic_store_n(&gKmdVblRegFn, reinterpret_cast<NinpiaVblRegFn>(addr), __ATOMIC_RELEASE);
                    }
                    if (OSNumber *cn = OSDynamicCast(OSNumber, svc->getProperty(NINPIA_PROP_VBL_CTL_CB))) {
                        const uint64_t addr = cn->unsigned64BitValue();
                        if (addr != 0ull)
                            __atomic_store_n(&gKmdVblCtlFn, reinterpret_cast<NinpiaVblCtlFn>(addr), __ATOMIC_RELEASE);
                    }
                    found = true;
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

static bool queryKmdIhActive() {
    NinpiaVblRegFn regFn = __atomic_load_n(&gKmdVblRegFn, __ATOMIC_ACQUIRE);
    if (!regFn)
        return false;
    if (!__atomic_exchange_n(&gKmdVblCbRegistered, true, __ATOMIC_ACQ_REL)) {
        return regFn(&NinpiaAMDFramebuffer::onKmdHwVbl, 0) > 0;
    }
    return regFn(nullptr, 1) > 0;
}

static int hwVblSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int v = __atomic_load_n(&gFbHwVbl, __ATOMIC_ACQUIRE);
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (!err && req->newptr) {
        const int want = (v != 0) ? 1 : 0;
        __atomic_store_n(&gFbHwVbl, want, __ATOMIC_RELEASE);
        if (want != 0) {
            if (NinpiaAMDFramebuffer *h0 = NinpiaAMDFramebuffer::head(0))
                resolveKmdVblHooks(h0->pciDevice());
        }
        for (uint32_t h = 0u; h < NinpiaAMDFramebuffer::kMaxHeads; h++) {
            if (NinpiaAMDFramebuffer *fb = NinpiaAMDFramebuffer::head(h))
                fb->syncHwVblSysctlChanged(want != 0);
        }
    }
    return err;
}

static int drrStatSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    char buf[576];
    NinpiaAMDFramebuffer *h0 = NinpiaAMDFramebuffer::head(0);
    int n = snprintf(buf, sizeof(buf),
                     "en=%d auto=%d ov_hz=%d idle_hz=%d idle_ms=%d vbl_staged=%d vbl_relax=%d/%d(%u/%u) mode_mhz=%u eff_mhz=%u vmin=%u drops=%u snaps=%u vbl=%lld flips=%lld wc=%d blits=%llu(l10r=%llu) zc=%llu(zc10=%llu,hit=%llu,miss=%llu,flt=%d) last_us=%u max_us=%u plock=%u scl=%d(%ux%u) hwvbl=%d/%d(%llu,%u)",
                     gFbDrr, gFbDrrAuto, gFbDrrHz, gFbDrrIdleHz, gFbDrrIdleMs, gFbVblStaged,
                     gFbVblIdleRelax, (h0 && h0->vblRelaxed()) ? 1 : 0,
                     h0 ? h0->vblRelaxEnters() : 0u,
                     h0 ? h0->vblRelaxExits() : 0u,
                     h0 ? h0->refreshMilliHz() : 0u,
                     h0 ? h0->drrEffMilliHz() : 0u,
                     h0 ? h0->drrVmin() : 0u,
                     h0 ? h0->drrDrops() : 0u,
                     h0 ? h0->drrSnaps() : 0u,
                     static_cast<long long>(gVblSeq[0]),
                     static_cast<long long>(gHead0Flips),
                     h0 ? (h0->isFbWriteCombined() ? 1 : 0) : 0,
                     h0 ? static_cast<unsigned long long>(h0->sseBlits()) : 0ull,
                     h0 ? static_cast<unsigned long long>(h0->l10rBlits()) : 0ull,
                     h0 ? static_cast<unsigned long long>(h0->zcFlips()) : 0ull,
                     h0 ? static_cast<unsigned long long>(h0->zc10BitFlips()) : 0ull,
                     h0 ? static_cast<unsigned long long>(h0->zcHits()) : 0ull,
                     h0 ? static_cast<unsigned long long>(h0->zcMisses()) : 0ull,
                     gFbZcFaults,
                     h0 ? h0->lastBlitUs() : 0u,
                     h0 ? h0->maxBlitUs() : 0u,
                     h0 ? h0->vblPhaseLocks() : 0u,
                     (h0 && h0->scaleActive()) ? 1 : 0,
                     h0 ? h0->width() : 0u,
                     h0 ? h0->height() : 0u,
                     __atomic_load_n(&gFbHwVbl, __ATOMIC_ACQUIRE),
                     (h0 && h0->hwVblArmed()) ? 1 : 0,
                     h0 ? static_cast<unsigned long long>(h0->hwVblIrqs()) : 0ull,
                     h0 ? h0->hwVblFallbacks() : 0u);
    if (n < 0) n = 0;
    return SYSCTL_OUT(req, buf, static_cast<size_t>(n) + 1);
}

static int gammaStatSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    char buf[288];
    NinpiaAMDFramebuffer *h0 = NinpiaAMDFramebuffer::head(0);
    const bool act = h0 && h0->gammaActive();
    const uint32_t ctrl = h0 ? h0->readOgamCtrl() : 0u;
    const uint32_t pwr  = h0 ? h0->readOgamPwr()  : 0u;
    int n = snprintf(buf, sizeof(buf),
                     "en=%d active=%d bypass=%d ctrl=0x%08x pwr=0x%08x applies=%u bypasses=%u pwr_fails=%u rgb_ov=0x%06x scale=%u,%u,%u end_rgb=%u,%u,%u",
                     gFbGamma, act ? 1 : 0, act ? 0 : 1, ctrl, pwr,
                     h0 ? h0->gammaApplies() : 0u,
                     h0 ? h0->gammaBypasses() : 0u,
                     h0 ? h0->gammaPwrFails() : 0u,
                     static_cast<unsigned>(gFbGammaRgb),
                     h0 ? h0->gammaScaleR() : 65536u,
                     h0 ? h0->gammaScaleG() : 65536u,
                     h0 ? h0->gammaScaleB() : 65536u,
                     h0 ? h0->gammaEndQ16(0) : 65535u,
                     h0 ? h0->gammaEndQ16(1) : 65535u,
                     h0 ? h0->gammaEndQ16(2) : 65535u);
    if (n < 0) n = 0;
    return SYSCTL_OUT(req, buf, static_cast<size_t>(n) + 1);
}

static int gammaEnableSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int v = gFbGamma;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (!err && req->newptr) {
        gFbGamma = (v != 0) ? 1 : 0;
        if (NinpiaAMDFramebuffer *h0 = NinpiaAMDFramebuffer::head(0))
            h0->refreshHardwareGamma();
    }
    return err;
}

static int gammaRgbSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int v = gFbGammaRgb;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (!err && req->newptr) {
        gFbGammaRgb = v & 0x00FFFFFF;
        if (NinpiaAMDFramebuffer *h0 = NinpiaAMDFramebuffer::head(0))
            h0->refreshHardwareGamma();
    }
    return err;
}

static int cscPresetSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int v = gFbCsc;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (!err && req->newptr) {
        gFbCsc = ninpia::display::clampCscPreset(v);
        if (NinpiaAMDFramebuffer *h0 = NinpiaAMDFramebuffer::head(0))
            h0->refreshHardwareCsc();
    }
    return err;
}

static int cscStatSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    char buf[256];
    NinpiaAMDFramebuffer *h0 = NinpiaAMDFramebuffer::head(0);
    const bool act = h0 && h0->cscActive();
    const char *bank = !act ? "BYPASS" : (h0->cscBankB() ? "B" : "A");
    int n = snprintf(buf, sizeof(buf),
                     "preset=%d active=%d bank=%s mode=0x%08x fmt=0x%08x applies=%u bypasses=%u diag=0x%04x,0x%04x,0x%04x",
                     gFbCsc, act ? 1 : 0, bank,
                     h0 ? h0->readCscMode() : 0u,
                     h0 ? h0->readCscFmt() : 0u,
                     h0 ? h0->cscApplies() : 0u,
                     h0 ? h0->cscBypasses() : 0u,
                     h0 ? h0->cscDiag(0) : 8192u,
                     h0 ? h0->cscDiag(1) : 8192u,
                     h0 ? h0->cscDiag(2) : 8192u);
    if (n < 0) n = 0;
    return SYSCTL_OUT(req, buf, static_cast<size_t>(n) + 1);
}

static int psrEnableSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int v = __atomic_load_n(&gFbPsr, __ATOMIC_ACQUIRE);
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (!err && req->newptr) {
        const int want = (v != 0) ? 1 : 0;
        __atomic_store_n(&gFbPsr, want, __ATOMIC_RELEASE);
        if (want == 0) {
            if (NinpiaAMDFramebuffer *h0 = NinpiaAMDFramebuffer::head(0))
                h0->exitPsr1ForControl();
        }
    }
    return err;
}

static int psrStatSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    char buf[192];
    NinpiaAMDFramebuffer *h0 = NinpiaAMDFramebuffer::head(0);
    int n = snprintf(buf, sizeof(buf),
                     "en=%d active=%d tripped=%d enters=%u exits=%u fails=%u hw_state=%u",
                     __atomic_load_n(&gFbPsr, __ATOMIC_ACQUIRE),
                     (h0 && h0->psrActive()) ? 1 : 0,
                     (h0 && h0->psrTripped()) ? 1 : 0,
                     h0 ? h0->psrEnters() : 0u,
                     h0 ? h0->psrExits() : 0u,
                     h0 ? h0->psrFails() : 0u,
                     h0 ? h0->psrLastHwState() : 0u);
    if (n < 0) n = 0;
    return SYSCTL_OUT(req, buf, static_cast<size_t>(n) + 1);
}

static int blDarkSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    NinpiaAMDFramebuffer *h0 = NinpiaAMDFramebuffer::head(0);
    int v = (h0 && h0->isDarkPower()) ? 1 : 0;
    return sysctl_handle_int(oidp, &v, 0, req);
}

static int zcFlipsSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    NinpiaAMDFramebuffer *h0 = NinpiaAMDFramebuffer::head(0);
    uint64_t v = h0 ? h0->zcFlips() : 0ull;
    return sysctl_handle_quad(oidp, &v, 0, req);
}

static int zcFlipUsSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    NinpiaAMDFramebuffer *h0 = NinpiaAMDFramebuffer::head(0);
    int v = h0 ? static_cast<int>(h0->lastBlitUs()) : 0;
    return sysctl_handle_int(oidp, &v, 0, req);
}

static int extCfgSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1;
    const uint32_t headIdx = static_cast<uint32_t>(arg2);
    NinpiaAMDFramebuffer *fb = NinpiaAMDFramebuffer::head(headIdx);
    if (!fb) return ENODEV;
    if (!req->newptr) {
        NinpiaFbExtConfig cur{};
        fb->readExtConfig(&cur);
        return SYSCTL_OUT(req, &cur, sizeof(cur));
    }
    if (req->newlen != sizeof(NinpiaFbExtConfig))
        return EINVAL;
    NinpiaFbExtConfig incoming{};
    int err = SYSCTL_IN(req, &incoming, sizeof(incoming));
    if (err) return err;
    return fb->applyExtConfig(incoming) ? 0 : EINVAL;
}

static int extHwSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1;
    const uint32_t headIdx = static_cast<uint32_t>(arg2);
    NinpiaAMDFramebuffer *fb = NinpiaAMDFramebuffer::head(headIdx);
    int v = fb ? static_cast<int>(fb->readExtHwBits()) : -1;
    return sysctl_handle_int(oidp, &v, 0, req);
}

static int extPowerSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1;
    const uint32_t headIdx = static_cast<uint32_t>(arg2);
    NinpiaAMDFramebuffer *fb = NinpiaAMDFramebuffer::head(headIdx);
    /* Report macOS display power state independent of fOnline so ninpiahdmid.sh can light
     * newly hot-plugged offline external displays cleanly without deadlocking on pw==0. */
    int v = (fb && !fb->isDarkPower()) ? 1 : 0;
    return sysctl_handle_int(oidp, &v, 0, req);
}

static int wakeSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int v = 0;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (!err && req->newptr && v == 1) {
        if (NinpiaAMDFramebuffer *h0 = NinpiaAMDFramebuffer::head(0))
            h0->forceWakeDisplay();
    }
    return err;
}

static int holdSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int v = gFbHold;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (!err && req->newptr && v == 0) {
        gFbHold = 0;
        if (NinpiaAMDFramebuffer *h0 = NinpiaAMDFramebuffer::head(0))
            h0->releaseBootHold();
    }
    return err;
}

static int zerocopySysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int v = __atomic_load_n(&gFbZeroCopy, __ATOMIC_ACQUIRE);
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    if (v != 0 && v != 1)
        return EINVAL;
    if (v == 0) {
        __atomic_store_n(&gFbZeroCopy, 0, __ATOMIC_RELEASE);
        NinpiaAMDFramebuffer::disableZeroCopyAllHeads();
    } else {
        if (__atomic_exchange_n(&gFbZcFaults, 0, __ATOMIC_ACQ_REL) != 0) {
            if (gZcVmLock) {
                IOLockLock(gZcVmLock);
                gZcPowerDirty = true;
                gZcVmReady = false;
                gZcHeadCleanMask = 0u;
                IOLockUnlock(gZcVmLock);
            }
        }
        __atomic_store_n(&gFbZeroCopy, 1, __ATOMIC_RELEASE);
    }
    return 0;
}

static int zcFaultsSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int v = __atomic_load_n(&gFbZcFaults, __ATOMIC_ACQUIRE);
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    if (v != 0)
        return EINVAL;
    __atomic_store_n(&gFbZcFaults, 0, __ATOMIC_RELEASE);
    NinpiaAMDFramebuffer::disableZeroCopyAllHeads();
    if (gZcVmLock) {
        IOLockLock(gZcVmLock);
        gZcPowerDirty = true;
        gZcVmReady = false;
        gZcHeadCleanMask = 0u;
        IOLockUnlock(gZcVmLock);
    }
    return 0;
}

static int wakeCurtainSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int v = __atomic_load_n(&gFbWakeCurtain, __ATOMIC_ACQUIRE);
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    const int mode = ninpia::display::clampWakeCurtainMode(v);
    NinpiaAMDFramebuffer::setWakeCurtain(mode);
    return 0;
}

static int brightnessSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    NinpiaAMDFramebuffer *h0 = NinpiaAMDFramebuffer::head(0);
    int v = h0 ? static_cast<int>(h0->readHardwareBrightness()) : 0;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (!err && req->newptr && h0) {
        if (v < 0) v = 0;
        if (v > 1024) v = 1024;
        h0->setHardwareBrightness(static_cast<uint32_t>(v));
    }
    return err;
}

SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb_zerocopy, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, zerocopySysctl, "I", "1 = DCN 3.1.4 VMID15 hardware zero-copy scanout");
SYSCTL_INT(_debug, OID_AUTO, ninpia_fb_zc_10bit, CTLFLAG_RW | CTLFLAG_LOCKED, &gFbZc10Bit, 0,
           "1 = native DCN 3.1.4 10-bit 'l10r' hardware zero-copy scanout");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb_wake_curtain, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, wakeCurtainSysctl, "I", "0=off, 1=full S0i3 curtain, 2=BLON-only silent frame latch");
SYSCTL_INT(_debug, OID_AUTO, ninpia_fb_async_flip, CTLFLAG_RW | CTLFLAG_LOCKED, &gFbAsyncFlip, 0,
           "1 = VSYNC-latched async zero-copy flip");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb_zc_faults, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, zcFaultsSysctl, "I", "DCN zero-copy fault counter (write 0 to reset & re-arm)");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb_zc_flips, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, zcFlipsSysctl, "Q", "DCN zero-copy hardware flip count");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb_zc_flip_us, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, zcFlipUsSysctl, "I", "Last head 0 present/flip duration in microseconds");
SYSCTL_INT(_debug, OID_AUTO, ninpia_fb_bl_zero_guard, CTLFLAG_RD | CTLFLAG_LOCKED, &gBlZeroGuard, 0,
           "Post-wake transient zero-brightness clobbers suppressed");
SYSCTL_INT(_debug, OID_AUTO, ninpia_fb_drr, CTLFLAG_RW | CTLFLAG_LOCKED, &gFbDrr, 0,
           "1 = DCN 3.1.4 eDP hardware ProMotion DRR v2.1");
SYSCTL_INT(_debug, OID_AUTO, ninpia_fb_drr_auto, CTLFLAG_RW | CTLFLAG_LOCKED, &gFbDrrAuto, 0,
           "1 = automatic idle refresh drop to 48 Hz");
SYSCTL_INT(_debug, OID_AUTO, ninpia_fb_drr_hz, CTLFLAG_RW | CTLFLAG_LOCKED, &gFbDrrHz, 0,
           "Explicit DRR refresh override in Hz (0 = auto)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_fb_drr_idle_hz, CTLFLAG_RW | CTLFLAG_LOCKED, &gFbDrrIdleHz, 0,
           "DRR idle floor refresh in Hz (48..120)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_fb_drr_idle_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &gFbDrrIdleMs, 0,
           "DRR idle hold before drop in ms");
SYSCTL_INT(_debug, OID_AUTO, ninpia_fb_vbl_staged, CTLFLAG_RW | CTLFLAG_LOCKED, &gFbVblStaged, 0,
           "1 = staged VBL pre-wakeup (auto-bypassed in DRR idle; 0 = single wakeup)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_fb_vbl_idle_relax, CTLFLAG_RW | CTLFLAG_LOCKED, &gFbVblIdleRelax, 0,
           "1 = safe on-demand 48->20 Hz idle VBL relaxation after 2s static (default 0)");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb_hw_vbl, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, hwVblSysctl, "I", "1 = hardware DCN OTG VUPDATE_NO_LOCK VBLANK via IH v6.0");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb_gamma, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, gammaEnableSysctl, "I", "1 = DCN 3.1.4 MPCC OGAM v2 hardware Gamma LUT");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb_gamma_rgb, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, gammaRgbSysctl, "I", "Optional 0xRRGGBB white-point multiplier (0 = off)");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb_csc, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, cscPresetSysctl, "I", "DCN 3.1.4 MPC_OUT0_CSC matrix (0=bypass,1=sRGB,2=D55,3=vivid)");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb_csc_stat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, cscStatSysctl, "A", "DCN 3.1.4 MPC_OUT0_CSC hardware color matrix telemetry");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb_psr, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, psrEnableSysctl, "I", "1 = gated experimental eDP PSR1 (default 0; requires psrinit)");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb_psr_stat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, psrStatSysctl, "A", "DCN 3.1.4 gated eDP PSR1 telemetry");
SYSCTL_INT(_debug, OID_AUTO, ninpia_fb_deflash_autoresume, CTLFLAG_RW | CTLFLAG_LOCKED, &gFbDeflashAuto, 0,
           "1 = wake deflash auto-resume");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb_hold, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, holdSysctl, "I", "1 = hold display during bringup; write 0 to release");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb_drr_stat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, drrStatSysctl, "A", "DCN 3.1.4 DRR v2.1 telemetry");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb_gamma_stat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, gammaStatSysctl, "A", "DCN 3.1.4 MPCC OGAM v2 telemetry");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb_wake, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, wakeSysctl, "I", "Write 1 to trigger display wake recovery");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb_brightness, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, brightnessSysctl, "I", "Built-in eDP backlight brightness (0..1024)");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb_bl_dark, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, blDarkSysctl, "I", "1 = eDP display currently dark/sleeping");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb1_config, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 1, extCfgSysctl, "S,NinpiaFbExtConfig", "Head 1 (HDMI) online/mode/EDID config");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb2_config, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 2, extCfgSysctl, "S,NinpiaFbExtConfig", "Head 2 (USB-C DP #1) online/mode/EDID config");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb3_config, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 3, extCfgSysctl, "S,NinpiaFbExtConfig", "Head 3 (USB-C DP #2) online/mode/EDID config");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb1_hw, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 1, extHwSysctl, "I", "Head 1 live DCN HPD/OTG bitmask (zero GPU wake)");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb2_hw, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 2, extHwSysctl, "I", "Head 2 live DCN HPD/OTG bitmask (zero GPU wake)");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb3_hw, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 3, extHwSysctl, "I", "Head 3 live DCN HPD/OTG bitmask (zero GPU wake)");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb1_power, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 1, extPowerSysctl, "I", "Head 1 macOS display power state");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb2_power, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 2, extPowerSysctl, "I", "Head 2 macOS display power state");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb3_power, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 3, extPowerSysctl, "I", "Head 3 macOS display power state");

static struct sysctl_oid *const kFbOids[] = {
    &sysctl__debug_ninpia_fb_zerocopy,
    &sysctl__debug_ninpia_fb_zc_10bit,
    &sysctl__debug_ninpia_fb_wake_curtain,
    &sysctl__debug_ninpia_fb_async_flip,
    &sysctl__debug_ninpia_fb_zc_faults,
    &sysctl__debug_ninpia_fb_zc_flips,
    &sysctl__debug_ninpia_fb_zc_flip_us,
    &sysctl__debug_ninpia_fb_bl_zero_guard,
    &sysctl__debug_ninpia_fb_drr,
    &sysctl__debug_ninpia_fb_drr_auto,
    &sysctl__debug_ninpia_fb_drr_hz,
    &sysctl__debug_ninpia_fb_drr_idle_hz,
    &sysctl__debug_ninpia_fb_drr_idle_ms,
    &sysctl__debug_ninpia_fb_vbl_staged,
    &sysctl__debug_ninpia_fb_vbl_idle_relax,
    &sysctl__debug_ninpia_fb_hw_vbl,
    &sysctl__debug_ninpia_fb_gamma,
    &sysctl__debug_ninpia_fb_gamma_rgb,
    &sysctl__debug_ninpia_fb_csc,
    &sysctl__debug_ninpia_fb_csc_stat,
    &sysctl__debug_ninpia_fb_psr,
    &sysctl__debug_ninpia_fb_psr_stat,
    &sysctl__debug_ninpia_fb_deflash_autoresume,
    &sysctl__debug_ninpia_fb_hold,
    &sysctl__debug_ninpia_fb_drr_stat,
    &sysctl__debug_ninpia_fb_gamma_stat,
    &sysctl__debug_ninpia_fb_wake,
    &sysctl__debug_ninpia_fb_brightness,
    &sysctl__debug_ninpia_fb_bl_dark,
    &sysctl__debug_ninpia_fb1_config,
    &sysctl__debug_ninpia_fb2_config,
    &sysctl__debug_ninpia_fb3_config,
    &sysctl__debug_ninpia_fb1_hw,
    &sysctl__debug_ninpia_fb2_hw,
    &sysctl__debug_ninpia_fb3_hw,
    &sysctl__debug_ninpia_fb1_power,
    &sysctl__debug_ninpia_fb2_power,
    &sysctl__debug_ninpia_fb3_power,
};

} /* namespace */

NinpiaAMDFramebuffer *NinpiaAMDFramebuffer::head(uint32_t idx) {
    return (idx < kMaxHeads) ? gHeads[idx] : nullptr;
}

uint32_t NinpiaAMDFramebuffer::rreg(uint32_t dw) const {
    if (!fMmio) return 0u;
    const uint64_t byteOff = static_cast<uint64_t>(dw) * 4ull;
    if (byteOff + 4ull > fMmio->getLength()) return 0u;
    return *reinterpret_cast<volatile const uint32_t *>(fMmio->getVirtualAddress() + byteOff);
}

void NinpiaAMDFramebuffer::wreg(uint32_t dw, uint32_t val) const {
    if (!fMmio) return;
    const uint64_t byteOff = static_cast<uint64_t>(dw) * 4ull;
    if (byteOff + 4ull > fMmio->getLength()) return;
    *reinterpret_cast<volatile uint32_t *>(fMmio->getVirtualAddress() + byteOff) = val;
}

bool NinpiaAMDFramebuffer::mmioSafe() const {
    if (!fMmio) return false;
    if (!fPci) return true;
    const uint16_t cmd = fPci->configRead16(kIOPCIConfigCommand);
    const bool ok = (cmd != 0xFFFFu) && ((cmd & 0x0002u) != 0u);
    __atomic_store_n(&fCachedMmioOk, ok, __ATOMIC_RELEASE);
    return ok;
}

bool NinpiaAMDFramebuffer::gpuSleeping() const {
    if (!fPci) return false;
    OSObject *p = fPci->copyProperty("ninpia-gpu-sleeping");
    const bool sleeping = (p == kOSBooleanTrue);
    OSSafeReleaseNULL(p);
    __atomic_store_n(&fCachedGpuAsleep, sleeping, __ATOMIC_RELEASE);
    return sleeping;
}

void NinpiaAMDFramebuffer::invalidateHwCache() const {
    __atomic_store_n(&fSlowChkAbs, 0ull, __ATOMIC_RELEASE);
}

void NinpiaAMDFramebuffer::refreshSlowHwCache(bool force) const {
    uint64_t intervalAbs = 0ull;
    nanoseconds_to_absolutetime(250000000ull, &intervalAbs); /* 250 ms refresh TTL */
    const uint64_t nowAbs = mach_absolute_time();
    const uint64_t lastAbs = __atomic_load_n(&fSlowChkAbs, __ATOMIC_ACQUIRE);
    const bool curOk = __atomic_load_n(&fCachedMmioOk, __ATOMIC_ACQUIRE);
    const bool curAsleep = __atomic_load_n(&fCachedGpuAsleep, __ATOMIC_ACQUIRE);
    if (!force && !ninpia::display::shouldRefreshSlowHwCache(nowAbs, lastAbs, intervalAbs, curOk, curAsleep))
        return;
    (void)mmioSafe();
    (void)gpuSleeping();
    __atomic_store_n(&fSlowChkAbs, nowAbs, __ATOMIC_RELEASE);
}

bool NinpiaAMDFramebuffer::pipeLiveForHw() const {
    if (!fMmio) return false;
    const int curtainMode = __atomic_load_n(&gFbWakeCurtain, __ATOMIC_ACQUIRE);
    const bool curtain = (fHead == 0u) && ninpia::display::wakeCurtainBlocksScanout(curtainMode);
    if (curtain) return false;

    /* Fast path: avoid per-VBL/per-flip PCIe CF8/CFC configRead16 + IORegistry dictionary lock
     * (drops 48-480/s lock storms down to <=4/s); immediately refresh if OTG reads 0xFFFFFFFF! */
    refreshSlowHwCache(false);
    bool safe = __atomic_load_n(&fCachedMmioOk, __ATOMIC_ACQUIRE);
    bool asleep = __atomic_load_n(&fCachedGpuAsleep, __ATOMIC_ACQUIRE);
    if (!safe || asleep) return false;

    const uint32_t otgReg = (fHead == 0u)
                                ? ninpia::regs::kDcnOtg0Control
                                : (ninpia::regs::kDcnOtg0Control + fHead * ninpia::regs::kDcnOtgStride);
    const uint32_t otg = rreg(otgReg);
    if (otg == 0xFFFFFFFFu) {
        refreshSlowHwCache(true);
        return false;
    }
    if (fHead == 0u) {
        const uint32_t dpg = rreg(ninpia::regs::kDcnDpg0Control);
        return ninpia::display::isPipeLiveForScanout(safe, asleep, curtain, otg, dpg);
    }
    return (otg & 1u) != 0u;
}

bool NinpiaAMDFramebuffer::otgLockLocked() const {
    if (!fMmio) return false;
    const uint32_t lreg = ninpia::display::otgMasterUpdateLockReg(fHead);
    wreg(lreg, ninpia::display::kOtgLockEnMask);
    /* Wait up to 1000 us (200 x 5 us) so DCN VUPDATE windows (~20-60 us at VBLANK)
     * never time out and leak unlocked HUBP/CNVC/OTG writes into an active scanout! */
    for (uint32_t i = 0; i < 200u; i++) {
        const uint32_t v = rreg(lreg);
        if (v == 0xFFFFFFFFu)
            return false;
        if ((v & ninpia::display::kOtgLockStatusMask) != 0u)
            return true;
        IODelay(5);
    }
    return false;
}

uint32_t NinpiaAMDFramebuffer::readOtgFrameCount() const {
    if (!fMmio || fStopping || fDarkPower || !pipeLiveForHw())
        return 0u;
    const uint32_t fc = rreg(ninpia::regs::kDcnOtg0StatusFrameCount + fHead * ninpia::regs::kDcnOtgStride);
    return (fc == 0xFFFFFFFFu) ? 0u : fc;
}

bool NinpiaAMDFramebuffer::isHwFlipLatched(uint64_t expectedVa, uint32_t flipOtgFc) const {
    if (!fMmio || fStopping || fDarkPower || !pipeLiveForHw())
        return true;
    const uint32_t hStride = fHead * ninpia::regs::kDcnHubpStride;
    const uint32_t inuseLo = rreg(ninpia::regs::kDcnHubp0EarliestInuseLo + hStride);
    const uint32_t inuseHi = rreg(ninpia::regs::kDcnHubp0EarliestInuseHi + hStride);
    const uint32_t flipCtl = rreg(ninpia::regs::kDcnHubp0FlipCtrl + hStride);
    const uint32_t liveFc  = rreg(ninpia::regs::kDcnOtg0StatusFrameCount + fHead * ninpia::regs::kDcnOtgStride);
    if (inuseHi == 0xFFFFFFFFu || flipCtl == 0xFFFFFFFFu || liveFc == 0xFFFFFFFFu)
        return true;
    const uint64_t inuseVa = ninpia::display::decodeEarliestInuseVa(inuseLo, inuseHi);
    return ninpia::display::evalHwFlipLatched(true, expectedVa, inuseVa, flipCtl, flipOtgFc, liveFc);
}

void NinpiaAMDFramebuffer::otgUnlockLocked() const {
    if (!fMmio) return;
    const uint32_t lreg = ninpia::display::otgMasterUpdateLockReg(fHead);
    wreg(lreg, 0u);
    (void)rreg(lreg);
}

bool NinpiaAMDFramebuffer::isHubpOnVmid15Locked() const {
    if (!fMmio || !pipeLiveForHw())
        return false;
    const uint32_t stride = fHead * ninpia::regs::kDcnHubpStride;
    const uint32_t vmid = rreg(ninpia::regs::kDcnHubp0VmidSettings0 + stride);
    if (vmid != 0xFFFFFFFFu && (vmid & 0xFu) == 15u)
        return true;
    const uint32_t inuseLo = rreg(ninpia::regs::kDcnHubp0EarliestInuseLo + stride);
    const uint32_t inuseHi = rreg(ninpia::regs::kDcnHubp0EarliestInuseHi + stride);
    return ninpia::display::decodeEarliestInuseVa(inuseLo, inuseHi) != 0ull;
}

void NinpiaAMDFramebuffer::waitFlipPendingClearLocked(uint32_t maxMs) const {
    if (!fMmio || !pipeLiveForHw())
        return;
    const uint32_t flipReg = ninpia::regs::kDcnHubp0FlipCtrl + fHead * ninpia::regs::kDcnHubpStride;
    for (uint32_t i = 0; i < maxMs; i++) {
        const uint32_t fc = rreg(flipReg);
        if (fc == 0xFFFFFFFFu || (fc & ninpia::display::kHubpFlipPendingMask) == 0u)
            return;
        IOSleep(1);
    }
}

void NinpiaAMDFramebuffer::waitHwFlipSettledLocked(uint32_t preFc, uint32_t maxMs) const {
    if (!fMmio || !pipeLiveForHw())
        return;
    const uint32_t flipReg = ninpia::regs::kDcnHubp0FlipCtrl + fHead * ninpia::regs::kDcnHubpStride;
    const uint32_t otgFcReg = ninpia::regs::kDcnOtg0StatusFrameCount + fHead * ninpia::regs::kDcnOtgStride;
    for (uint32_t i = 0; i < maxMs; i++) {
        const uint32_t fl = rreg(flipReg);
        const uint32_t liveFc = rreg(otgFcReg);
        if (ninpia::display::isHubpFlipSettled(fl, preFc, liveFc))
            return;
        IOSleep(1);
    }
}

void NinpiaAMDFramebuffer::waitVmid0Locked() const {
    if (!pipeLiveForHw()) return;
    const uint32_t stride  = fHead * ninpia::regs::kDcnHubpStride;
    const uint32_t hiReg   = ninpia::regs::kDcnHubp0EarliestInuseHi + stride;
    const uint32_t flipReg = ninpia::regs::kDcnHubp0FlipCtrl + stride;
    for (uint32_t i = 0; i < 50u; i++) {
        const uint32_t hi = rreg(hiReg);
        const uint32_t fl = rreg(flipReg);
        if (hi == 0xFFFFFFFFu || fl == 0xFFFFFFFFu)
            return;
        if (((hi >> 28) & 0xFu) != 15u && (fl & ninpia::display::kHubpFlipPendingMask) == 0u)
            return;
        IOSleep(1);
    }
}

void NinpiaAMDFramebuffer::disableZeroCopyAllHeads() {
    for (int h = static_cast<int>(kMaxHeads) - 1; h >= 0; h--) {
        if (NinpiaAMDFramebuffer *fb = gHeads[h])
            fb->returnToHomeLinear();
    }
}

void NinpiaAMDFramebuffer::setWakeCurtain(int mode) {
    mode = ninpia::display::clampWakeCurtainMode(mode);
    const int prev = __atomic_load_n(&gFbWakeCurtain, __ATOMIC_ACQUIRE);
    if (mode == ninpia::display::kWakeCurtainFull) {
        __atomic_store_n(&gFbZeroCopy, 0, __ATOMIC_RELEASE);
        disableZeroCopyAllHeads();
        __atomic_store_n(&gFbWakeCurtain, mode, __ATOMIC_RELEASE);
        if (gZcVmLock) {
            IOLockLock(gZcVmLock);
            gZcPowerDirty = true;
            gZcVmReady = false;
            gZcHeadCleanMask = 0u;
            IOLockUnlock(gZcVmLock);
        }
        if (NinpiaAMDFramebuffer *h0 = gHeads[0]) {
            if (h0->fVblLock) {
                IOLockLock(h0->fVblLock);
                h0->disarmHwVblLocked();
                if (!h0->fStopping && h0->fVblRunning && h0->fVblCall) {
                    uint64_t dl = 0;
                    clock_interval_to_deadline(static_cast<uint32_t>((h0->fFrameNs ? h0->fFrameNs : 16666667ull) / 1000ull),
                                               kMicrosecondScale, &dl);
                    thread_call_enter_delayed(h0->fVblCall, dl);
                }
                IOLockUnlock(h0->fVblLock);
            }
            h0->invalidateHwCache();
            if (h0->mmioSafe() && !h0->gpuSleeping())
                h0->writeHardwareBrightnessRaw(0u);
        }
    } else if (mode == ninpia::display::kWakeCurtainBlonOnly) {
        /* Phase 2 unveil: allow WindowServer Frame #1/#2 to initialize ZC VMID15 and latch
         * onto HUBP0 silently while writeHardwareBrightnessRaw/forceWakeDisplay hold BLON=0.
         * Synchronously apply active-mode DRR (60/120 Hz), OGAM, and CSC NOW while dark so
         * edpbl reveals a 100% settled panel with zero post-BLON OTG0_V_TOTAL or OGAM jumps. */
        __atomic_store_n(&gFbWakeCurtain, mode, __ATOMIC_RELEASE);
        if (prev == ninpia::display::kWakeCurtainFull && gZcVmLock) {
            IOLockLock(gZcVmLock);
            gZcPowerDirty = true;
            gZcVmReady = false;
            gZcHeadCleanMask = 0u;
            IOLockUnlock(gZcVmLock);
        }
        if (NinpiaAMDFramebuffer *h0 = gHeads[0]) {
            h0->invalidateHwCache();
            if (h0->fVblLock) IOLockLock(h0->fVblLock);
            h0->disarmHwVblLocked();
            h0->fDrrPlanValid = false;
            __atomic_store_n(&h0->fDrrDropped, false, __ATOMIC_RELEASE);
            if (!h0->fStopping && h0->fVblRunning && h0->fVblCall) {
                uint64_t dl = 0;
                clock_interval_to_deadline(static_cast<uint32_t>((h0->fFrameNs ? h0->fFrameNs : 16666667ull) / 1000ull),
                                           kMicrosecondScale, &dl);
                thread_call_enter_delayed(h0->fVblCall, dl);
            }
            if (h0->fVblLock) IOLockUnlock(h0->fVblLock);
            if (h0->fLock) IOLockLock(h0->fLock);
            h0->fGammaBypassSynced = false;
            h0->fCscBypassSynced = false;
            if (prev == ninpia::display::kWakeCurtainFull) {
                h0->fZcPowerDirty = true;
                h0->fZcVmReady = false;
                h0->fZcHwPixFmt = 0u;
            }
            if (h0->fScaleActive) {
                h0->fScaleHwDirty = true;
                h0->ensureScaledHwLocked(true);
            }
            h0->refreshHardwareGammaLocked();
            h0->refreshHardwareCscLocked();
            if (h0->fLock) IOLockUnlock(h0->fLock);
            h0->applyHardwareDrr(false, true);
        }
    } else {
        __atomic_store_n(&gFbWakeCurtain, ninpia::display::kWakeCurtainOff, __ATOMIC_RELEASE);
        /* Stamp 3.0 s post-wake DRR settle grace AND 500 ms zero-brightness clobber grace
         * (zero MMIO!) when releasing the wake curtain so neither Battery's 400 ms DRR idle
         * drop nor a late corebrightnessd linear-brightness=0 fade can blink the newly lit panel. */
        if (prev != ninpia::display::kWakeCurtainOff) {
            if (NinpiaAMDFramebuffer *h0 = gHeads[0]) {
                uint64_t nowNs = 0ull;
                absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
                __atomic_store_n(&h0->fLastFlipNs, nowNs, __ATOMIC_RELEASE);
                __atomic_store_n(&h0->fDrrWakeGraceEndNs, nowNs + ninpia::display::kDrrWakeGraceNs, __ATOMIC_RELEASE);
                __atomic_store_n(&h0->fBlWakeZeroGraceEndNs, nowNs + ninpia::display::kBlWakeZeroGraceNs, __ATOMIC_RELEASE);
            }
        }
        /* Transitioning 2->0 after edpbl asserts BLON=1 MUST be a pure zero-MMIO flag drop:
         * ZC VMID15, active-mode DRR (60/120 Hz), OGAM, and CSC were already latched while
         * BLON=0. Only reset/reprogram HW on direct 1->0 fallback. */
        const bool resetHw = ninpia::display::shouldResetHwOnCurtainDrop(prev, mode);
        if (resetHw && gZcVmLock) {
            IOLockLock(gZcVmLock);
            gZcPowerDirty = true;
            gZcVmReady = false;
            gZcHeadCleanMask = 0u;
            IOLockUnlock(gZcVmLock);
        }
        if (resetHw) {
            if (NinpiaAMDFramebuffer *h0 = gHeads[0]) {
                h0->invalidateHwCache();
                if (h0->fVblLock) IOLockLock(h0->fVblLock);
                h0->fDrrPlanValid = false;
                __atomic_store_n(&h0->fDrrDropped, false, __ATOMIC_RELEASE);
                if (h0->fVblLock) IOLockUnlock(h0->fVblLock);
                if (h0->fLock) IOLockLock(h0->fLock);
                h0->fGammaBypassSynced = false;
                h0->fCscBypassSynced = false;
                h0->fZcPowerDirty = true;
                h0->fZcVmReady = false;
                h0->fZcHwPixFmt = 0u;
                if (h0->fScaleActive) {
                    h0->fScaleHwDirty = true;
                    h0->ensureScaledHwLocked(true);
                }
                h0->refreshHardwareGammaLocked();
                h0->refreshHardwareCscLocked();
                if (h0->fLock) IOLockUnlock(h0->fLock);
                h0->applyHardwareDrr(false, true);
            }
        }
    }
}

int NinpiaAMDFramebuffer::wakeCurtainMode() {
    return __atomic_load_n(&gFbWakeCurtain, __ATOMIC_ACQUIRE);
}

bool NinpiaAMDFramebuffer::isZcFormatEnabled(uint32_t fmt) {
    const bool allow10 = (__atomic_load_n(&gFbZc10Bit, __ATOMIC_RELAXED) != 0);
    return ninpia::display::dcnHwPixelFormatForIosurface(fmt, allow10) != 0u;
}

bool NinpiaAMDFramebuffer::anyExternalOnline() {
    for (uint32_t i = 1u; i < kMaxHeads; i++) {
        if (gHeads[i] && gHeads[i]->isOnline())
            return true;
    }
    return false;
}

void NinpiaAMDFramebuffer::updatePanelOnlineForLid() {
    if (fHead != 0u || fStopping)
        return;
    const bool extOnline = anyExternalOnline();
    const bool wantOnline = ninpia::display::computePanelOnlineForLid(fLidClosed, extOnline);
    if (wantOnline == fOnline)
        return;
    if (wantOnline && __atomic_load_n(&fWsAsleep, __ATOMIC_ACQUIRE))
        return;
    if (!wantOnline) {
        if (mmioSafe() && !gpuSleeping()) {
            writeHardwareBrightnessRaw(0u);
            returnToHomeLinear();
        }
        fOnline = false;
        stopVblTimer();
    } else {
        fOnline = true;
        if (fLock) IOLockLock(fLock);
        fZcPowerDirty = true;
        fZcHwPixFmt = 0u;
        if (fLock) IOLockUnlock(fLock);
        startVblTimer();
        const bool blAllowed = ninpia::display::shouldRestoreBacklightAfterDark(
            __atomic_load_n(&fShuttingDown, __ATOMIC_ACQUIRE),
            __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE));
        if (!fDarkPower && blAllowed && mmioSafe() && !gpuSleeping()) {
            if (fBrightness == 0u)
                fBrightness = (fLastNonZeroBrightness >= 16u) ? fLastNonZeroBrightness : 512u;
            writeHardwareBrightnessRaw(fBrightness);
            refreshHardwareGamma();
        }
    }
    publishModeProperties();
    deliverConnectInterrupt();
    IOLog("NinpiaDisplay: clamshell panel state updated (lid=%d, ext=%d, h0_online=%d)\n",
          fLidClosed ? 1 : 0, extOnline ? 1 : 0, fOnline ? 1 : 0);
}

void NinpiaAMDFramebuffer::lidChanged(bool closed) {
    if (fHead != 0u)
        return;
    fLidEvents++;
    fLidClosed = closed;
    updatePanelOnlineForLid();
}

IOReturn NinpiaAMDFramebuffer::onFbEvent(OSObject *target, void *, IOFramebuffer *,
                                         IOIndex event, void *info) {
    NinpiaAMDFramebuffer *me = OSDynamicCast(NinpiaAMDFramebuffer, target);
    if (!me || me->fStopping)
        return kIOReturnSuccess;
    /* IOGraphicsFamily delivers gIOResourcesAppleClamshellState (kOSBooleanTrue / kOSBooleanFalse).
     * Never test (info != nullptr): kOSBooleanFalse is a non-null kernel pointer! */
    if (event == kIOFBNotifyClamshellChange &&
        (info == kOSBooleanTrue || info == kOSBooleanFalse)) {
        me->lidChanged(info == kOSBooleanTrue);
    }
    return kIOReturnSuccess;
}

void NinpiaAMDFramebuffer::waitGpuAwake(uint32_t maxMs) const {
    for (uint32_t elapsed = 0u; elapsed < maxMs && gpuSleeping(); elapsed += 10u)
        IOSleep(10);
}

IOReturn NinpiaAMDFramebuffer::deliverWakeNotificationsGated(void *, void *, void *, void *) {
    deliverFramebufferNotification(kIOFBNotifyDidWake, reinterpret_cast<void *>(true));
    deliverFramebufferNotification(kIOFBNotifyDidWake, reinterpret_cast<void *>(false));
    deliverFramebufferNotification(kIOFBNotifyDidPowerOn, reinterpret_cast<void *>(false));
    pagingState = true;
    if (fWakeGate)
        fWakeGate->commandWakeup(&fServerConnect, false);
    return kIOReturnSuccess;
}

void NinpiaAMDFramebuffer::deliverWakeNotifications() {
    if (!fWakeGate) {
        deliverFramebufferNotification(kIOFBNotifyDidWake, reinterpret_cast<void *>(true));
        deliverFramebufferNotification(kIOFBNotifyDidWake, reinterpret_cast<void *>(false));
        deliverFramebufferNotification(kIOFBNotifyDidPowerOn, reinterpret_cast<void *>(false));
        pagingState = true;
        return;
    }
    fWakeGate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this,
                                              &NinpiaAMDFramebuffer::deliverWakeNotificationsGated));
}

uint64_t NinpiaAMDFramebuffer::headVramOffset() const {
    /* Non-overlapping BAR0 VRAM layout clear of SMU (0x02000000), GART/MES/VCN (0x02100000..),
     * ZC PT (0x02600000), FW staging (0x04000000), and PSP TMR (0x10000000) */
    static constexpr uint64_t kHeadOffsets[kMaxHeads] = {
        0x00000000ull, /* Head 0: eDP (32 MiB) */
        0x06000000ull, /* Head 1: HDMI 2.0 (64 MiB slice) */
        0x0A000000ull, /* Head 2: USB-C DP #1 (48 MiB slice) */
        0x0D000000ull, /* Head 3: USB-C DP #2 (48 MiB slice) */
    };
    return (fHead == 0u) ? fHead0VramOff : ((fHead < kMaxHeads) ? kHeadOffsets[fHead] : 0ull);
}

uint64_t NinpiaAMDFramebuffer::headApertureBytes() const {
    return (fHead == 0u) ? 0x02000000ull : 0x03000000ull; /* 32 MiB eDP, 48 MiB external 4K/5K */
}

bool NinpiaAMDFramebuffer::start(IOService *provider) {
    uint32_t offArg = 0;
    if (PE_parse_boot_argn("-ninpiadisplayoff", &offArg, sizeof(offArg)))
        return false;
    /* Honor NVRAM ninpiafb-boot=0 fail-safe written by ninpiaboot.sh after repeated crashes */
    if (IORegistryEntry *opt = IORegistryEntry::fromPath("/options", gIODTPlane)) {
        if (OSObject *v = opt->copyProperty("ninpiafb-boot")) {
            bool disabled = false;
            if (OSData *d = OSDynamicCast(OSData, v)) {
                if (d->getLength() >= 1 && static_cast<const char *>(d->getBytesNoCopy())[0] == '0')
                    disabled = true;
            } else if (OSString *s = OSDynamicCast(OSString, v)) {
                if (s->isEqualTo("0"))
                    disabled = true;
            }
            v->release();
            opt->release();
            if (disabled) {
                IOLog("NinpiaDisplay: NVRAM ninpiafb-boot=0 fail-safe active; yielding to firmware FB\n");
                return false;
            }
        } else {
            opt->release();
        }
    }

    fHead = __atomic_fetch_add(&gHeadAlloc, 1u, __ATOMIC_ACQ_REL);
    if (fHead >= kMaxHeads)
        return false;

    fPci = OSDynamicCast(IOPCIDevice, provider);
    if (!fPci)
        return false;
    fPci->retain();
    fPci->setMemoryEnable(true);
    fPci->setBusMasterEnable(true);

    fLock = IOLockAlloc();
    fVblLock = IOLockAlloc();
    if (fHead == 0 && !gZcVmLock)
        gZcVmLock = IOLockAlloc();
    fMmio = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress5);
    /* Create a private IODeviceMemory descriptor for BAR0 mapped with kIOMapWriteCombineCache
     * (PAT=WC) so IOFramebuffer/IOAccelVidMemory sub-maps can never downgrade our WC entry to UC! */
    if (IODeviceMemory *bar0 = fPci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0)) {
        if (IODeviceMemory *privBar0 = IODeviceMemory::withRange(bar0->getPhysicalAddress(), bar0->getLength())) {
            fFbMap = privBar0->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
            privBar0->release();
        }
    }
    if (!fFbMap)
        fFbMap = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapWriteCombineCache | kIOMapUnique);
    if (fFbMap) {
        fFbIsWc = true;
    } else {
        fFbMap = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
        fFbIsWc = false;
    }
    fScaleRowBuf = static_cast<uint32_t *>(IOMallocZero(4096u * sizeof(uint32_t)));
    if (fMmio) {
        const uint32_t fbBase = rreg(ninpia::regs::kMmMcVmFbLocBase) & 0xFFFFFFu;
        const uint32_t fbTop  = rreg(ninpia::regs::kMmMcVmFbLocTop)  & 0xFFFFFFu;
        const uint32_t fbOff  = rreg(ninpia::regs::kMmMcVmFbOffset)  & 0xFFFFFFu;
        if (fbBase != 0u && fbTop >= fbBase) {
            fFbMcBase = static_cast<uint64_t>(fbBase) << 24;
            fFbMcTop  = (static_cast<uint64_t>(fbTop + 1u) << 24) - 1ull;
        }
        if (fbOff != 0u)
            fFbPhys = static_cast<uint64_t>(fbOff) << 24;
        fHomeMc = fFbMcBase + headVramOffset();
    }
    fVblCall = thread_call_allocate(onVblTimer, this);
    fHwVblCall = thread_call_allocate(onHwVblDispatch, this);
    fHoldCall = thread_call_allocate(onHoldTimeout, this);
    fRevealCall = thread_call_allocate(onRevealTimeout, this);
    if (fHead == 0)
        fBlSaveCall = thread_call_allocate(onBlSaveTimer, this);

    /* Hold PCI provider busy on Head 0 until ninpiaboot.sh finishes bringup (120s safety cap) */
    uint32_t noHold = 0;
    if (fHead == 0 && !PE_parse_boot_argn("-ninpiaholdoff", &noHold, sizeof(noHold))) {
        fHolding = true;
        gFbHold = 1;
        fPci->adjustBusy(1);
        if (fHoldCall) {
            uint64_t deadline = 0;
            clock_interval_to_deadline(120000u, kMillisecondScale, &deadline);
            thread_call_enter_delayed(fHoldCall, deadline);
        }
    }

    /* Dynamic native built-in panel discovery (UEFI GOP console -> DCN HUBP0 viewport -> fallback)
     * + fast edge-synced OTG0 refresh measurement (~115 ms). Exposes real native hardware modes with
     * kDisplayModeValidForHiResFlag | kDisplayModeNativeFlag so both WUJIE 14 (2880x1800@120Hz) and
     * arbitrary Phoenix/Hawk Point laptops (2560x1600@165Hz, 1920x1200@60Hz, 1920x1080@144Hz, etc.)
     * keep their exact native resolution, refresh rate, physical DPI & DisplayProductID-717 HiDPI! */
    char bootFlag[8] = {};
    fHiRes = !PE_parse_boot_argn("-ninpia_hidpi_off", bootFlag, sizeof(bootFlag));
    fDualRefresh = !PE_parse_boot_argn("-ninpia_refresh_off", bootFlag, sizeof(bootFlag));
    fPanelDimsValid = !PE_parse_boot_argn("-ninpia_no_dims", bootFlag, sizeof(bootFlag));
    const uint64_t hwFbBytes = (fFbMcTop >= fFbMcBase) ? (fFbMcTop - fFbMcBase + 1ull) : 0ull;
    const bool scaleBootOff = PE_parse_boot_argn("-ninpia_scale_off", bootFlag, sizeof(bootFlag));
    fScaleEnabled = (fHead == 0u) && (fMmio != nullptr) && (fFbPhys != 0ull) &&
                    (hwFbBytes >= ninpia::regs::kVramDsclLinearOff + ninpia::regs::kVramDsclLinearBytes) &&
                    !scaleBootOff;

    if (fHead == 0) {
        PE_Video con{};
        bzero(&con, sizeof(con));
        if (IOPlatformExpert *pe = getPlatform())
            (void)pe->getConsoleInfo(&con);
        const uint32_t hubpVp    = fMmio ? rreg(ninpia::regs::kDcnHubp0PriViewportDim) : 0u;
        const uint32_t hubpPitch = fMmio ? rreg(ninpia::regs::kDcnHubp0Pitch) : 0u;
        const ninpia::display::PanelGeometry geom = ninpia::display::resolveBuiltinPanelGeometry(
            static_cast<uint32_t>(con.v_width),
            static_cast<uint32_t>(con.v_height),
            static_cast<uint32_t>(con.v_rowBytes),
            static_cast<uint32_t>(con.v_depth),
            hubpVp, hubpPitch);

        fPanelWidth    = geom.width;
        fPanelHeight   = geom.height;
        fHwPitchBytes  = geom.rowBytes;
        fPanelWidthMm  = geom.widthMm;
        fPanelHeightMm = geom.heightMm;
        fOnline = true;
        if (IODeviceMemory *bar0 = fPci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0)) {
            const uint64_t frameBytes = static_cast<uint64_t>(fPanelHeight) * fHwPitchBytes;
            fHead0VramOff = ninpia::display::resolveHead0VramOffset(
                static_cast<uint64_t>(con.v_baseAddr),
                bar0->getPhysicalAddress(), bar0->getLength(), frameBytes);
            fHomeMc = fFbMcBase + headVramOffset();
        }

        probeHardwareTiming();
        measureHardwareRefresh();

        ninpia::display::BuiltinModeSpec specs[ninpia::display::kMaxBuiltinModes]{};
        const uint32_t nModes = ninpia::display::buildBuiltinModeTable(
            fPanelWidth, fPanelHeight, fNativeMilliHz, fHiRes, fDualRefresh, specs, fScaleEnabled);
        for (uint32_t k = 0u; k < kNumModes; k++) {
            if (k < nModes) {
                fModes[k] = {
                    static_cast<IODisplayModeID>(specs[k].id),
                    specs[k].w, specs[k].h, specs[k].refreshMilliHz,
                    specs[k].hidpi, specs[k].isNative
                };
            } else {
                fModes[k] = {};
            }
        }
        fModeCount = (nModes > 0u) ? nModes : 1u;
    } else {
        fModes[0] = {1, 3840, 2160, 60000, fHiRes, true};
        for (uint32_t k = 1u; k < kNumModes; k++) fModes[k] = {};
        fModeCount = 1u;
        fPanelWidth = 3840u;
        fPanelHeight = 2160u;
        fHwPitchBytes = ((fPanelWidth + 63u) & ~63u) * 4u;
        fOnline = false;
        fNativeMilliHz = 60000u;
    }

    fCurMode = fModes[0].id;
    fWidth = fModes[0].w;
    fHeight = fModes[0].h;
    fRowBytes = fHwPitchBytes;
    fRefreshMilliHz = fModes[0].refreshMilliHz;
    fFrameNs = (1000000000000ull + fRefreshMilliHz / 2u) / fRefreshMilliHz;
    gHeads[fHead] = this;

    if (fHead == 0) {
        const uint8_t builtInByte = 0u;
        int vramOverrideMb = 0;
        (void)PE_parse_boot_argn("ninpia_vram_mb", &vramOverrideMb, sizeof(vramOverrideMb));
        fReportedVramMb = ninpia::display::computeReportedVramMb(hwFbBytes, vramOverrideMb);
        const uint64_t vramBytes64 = static_cast<uint64_t>(fReportedVramMb) << 20;
        setProperty("built-in", const_cast<uint8_t *>(&builtInByte), 1u);
        setProperty("AAPL,backlight-control", 1ull, 32u);
        setProperty("IOFBNeedsRefresh", kOSBooleanTrue);
        setProperty("NinpiaFBHiResModeFlag", fHiRes ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("NinpiaFBDualRefreshEnabled", (fModeCount > 1u) ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("NinpiaFBScaledModesEnabled", fScaleEnabled ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("NinpiaFBScaledMode", 0ull, 32u);
        setProperty("NinpiaFBNativeRefreshMilliHz", fNativeMilliHz, 32u);
        if (fPanelDimsValid)
            setProperty("NinpiaFBPanelDimsMM", (static_cast<uint64_t>(fPanelWidthMm) << 16) | fPanelHeightMm, 32u);
        fPci->setProperty("VRAM,totalMB", fReportedVramMb, 32u);
        if (fReportedVramMb < 4096u) {
            const uint32_t vramBytes32 = static_cast<uint32_t>(vramBytes64);
            fPci->setProperty("VRAM,totalsize", const_cast<uint32_t *>(&vramBytes32), sizeof(vramBytes32));
        } else {
            fPci->setProperty("VRAM,totalsize", const_cast<uint64_t *>(&vramBytes64), sizeof(vramBytes64));
        }
        (void)readHardwareBrightness();
        if (fBrightness >= 16u)
            fLastNonZeroBrightness = fBrightness;
        const uint32_t savedBl = loadSavedBrightness();
        if (savedBl >= 16u && savedBl <= 1024u) {
            fSavedBrightness = savedBl;
            fBrightness = savedBl;
            fLastNonZeroBrightness = savedBl;
            writeHardwareBrightnessRaw(savedBl);
        }

        /* Attach clean-room NinpiaBacklight IODisplayParameterHandler named "backlight"
         * before super::start() so IOGraphicsFamily IODisplay::start() binds it automatically
         * and publishes native macOS brightness & linear-brightness sliders. */
        uint32_t blOff = 0;
        if (!PE_parse_boot_argn("-ninpia_bl_off", &blOff, sizeof(blOff))) {
            fBacklight = OSTypeAlloc(NinpiaBacklight);
            if (fBacklight) {
                if (!fBacklight->init()) {
                    OSSafeReleaseNULL(fBacklight);
                } else {
                    fBacklight->setName("backlight");
                    if (!fBacklight->attach(this) || !fBacklight->start(this)) {
                        if (fBacklight->getProvider() == this)
                            fBacklight->detach(this);
                        OSSafeReleaseNULL(fBacklight);
                    } else {
                        fBacklight->registerService();
                    }
                }
            }
        }
    }

    if (fHead == 0 && !fSysctlsRegistered) {
        for (struct sysctl_oid *o : kFbOids)
            sysctl_register_oid(o);
        fSysctlsRegistered = true;
    }

    setProperty("IOFBDependentID", (0x4E504642ull << 32) | 1ull, 64); /* 'NPFB' */
    setProperty("IOFBDependentIndex", static_cast<uint64_t>(fHead), 32);

    if (!super::start(provider)) {
        stop(provider);
        return false;
    }

    if (IOWorkLoop *wl = getWorkLoop()) {
        fWakeGate = IOCommandGate::commandGate(this);
        if (fWakeGate && wl->addEventSource(fWakeGate) != kIOReturnSuccess)
            OSSafeReleaseNULL(fWakeGate);
    }

    setProperty("IOFBGammaWidth", 8ull, 32);
    setProperty("IOFBGammaCount", 256ull, 32);
    setProperty("DisplayGammaChannels", 3ull, 32);
    setProperty("DisplayGammaEntryCount", 256ull, 32);
    setProperty("DisplayGammaEntrySize", 1ull, 32);
    publishModeProperties();

    /* Register 2-state IOPowerManagement driver (0 = off, 1 = on) on ALL heads so IODisplayWrangler
     * transitions CurrentPowerState 1 -> 0 cleanly on clamshell/system sleep (eliminating the 30s
     * WindowServer IOPM sleep timeout and unpaired display_mode_will_change nests on wake!). */
    static IOPMPowerState kPowerStates[2] = {
        { 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
    };
    PMinit();
    registerPowerDriver(this, kPowerStates, 2);

    if (fHead == 0)
        fFbNotify = addFramebufferNotification(onFbEvent, this, nullptr);

    if (fOnline)
        startVblTimer();
    IOLog("NinpiaDisplay: NinpiaAMDFramebuffer head %u started (%ux%u @ %u mHz, online=%d, bar0_wc=%d, homeMc=0x%llx)\n",
          fHead, fWidth, fHeight, fRefreshMilliHz, fOnline ? 1 : 0, fFbIsWc ? 1 : 0,
          static_cast<unsigned long long>(fHomeMc));
    return true;
}

static inline void freeThreadCallSync(thread_call_t &call) {
    if (!call)
        return;
    thread_call_cancel(call);
    while (!thread_call_free(call)) {
        thread_call_cancel(call);
        IOSleep(1);
    }
    call = nullptr;
}

void NinpiaAMDFramebuffer::stop(IOService *provider) {
    __atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
    if (fFbNotify) {
        fFbNotify->remove();
        fFbNotify = nullptr;
    }
    if (fVblLock) {
        IOLockLock(fVblLock);
        disarmHwVblLocked();
        IOLockUnlock(fVblLock);
    }
    if (fHead == 0u) {
        if (NinpiaVblRegFn regFn = __atomic_load_n(&gKmdVblRegFn, __ATOMIC_ACQUIRE)) {
            (void)regFn(nullptr, 0);
            __atomic_store_n(&gKmdVblCbRegistered, false, __ATOMIC_RELEASE);
        }
        if (__atomic_load_n(&fShuttingDown, __ATOMIC_ACQUIRE) && mmioSafe() && !gpuSleeping()) {
            writeHardwareBrightnessRaw(0u);
        }
    }
    returnToHomeLinear();
    releaseBootHold();
    stopVblTimer();
    freeThreadCallSync(fHwVblCall);
    freeThreadCallSync(fVblCall);
    freeThreadCallSync(fHoldCall);
    freeThreadCallSync(fRevealCall);
    freeThreadCallSync(fBlSaveCall);
    if (fBacklight) {
        fBacklight->setDisplay(nullptr);
        fBacklight->stop(this);
        fBacklight->detach(this);
        OSSafeReleaseNULL(fBacklight);
    }
    if (fHead < kMaxHeads && gHeads[fHead] == this)
        gHeads[fHead] = nullptr;
    if (fWakeGate) {
        if (IOWorkLoop *wl = getWorkLoop())
            wl->removeEventSource(fWakeGate);
        OSSafeReleaseNULL(fWakeGate);
    }
    if (fSysctlsRegistered) {
        for (struct sysctl_oid *o : kFbOids)
            sysctl_unregister_oid(o);
        fSysctlsRegistered = false;
    }
    PMstop();
    super::stop(provider);
}

void NinpiaAMDFramebuffer::free() {
    freeThreadCallSync(fBlSaveCall);
    freeThreadCallSync(fRevealCall);
    freeThreadCallSync(fHoldCall);
    freeThreadCallSync(fVblCall);
    if (fScaleRowBuf) {
        IOFree(fScaleRowBuf, 4096u * sizeof(uint32_t));
        fScaleRowBuf = nullptr;
    }
    if (fHead == 0) {
        if (gZcVmLock) {
            IOLockLock(gZcVmLock);
            OSSafeReleaseNULL(gZcPtMap);
            gZcVmReady = false;
            IOLockUnlock(gZcVmLock);
            IOLockFree(gZcVmLock);
            gZcVmLock = nullptr;
        }
    }
    OSSafeReleaseNULL(fScaleFbMap);
    OSSafeReleaseNULL(fFbMap);
    OSSafeReleaseNULL(fMmio);
    OSSafeReleaseNULL(fPci);
    if (fVblLock) {
        IOLockFree(fVblLock);
        fVblLock = nullptr;
    }
    if (fLock) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
    super::free();
}

void NinpiaAMDFramebuffer::probeHardwareTiming() {
    if (fHead != 0 || !fMmio)
        return;
    const uint32_t ht = rreg(ninpia::regs::kDcnOtg0HTotal);
    const uint32_t vt = rreg(ninpia::regs::kDcnOtg0VTotal);
    if (ht > 500u && ht < 10000u && vt > 500u && vt < 10000u) {
        fHTotal = ht + 1u;
        fVTotal = vt + 1u;
    } else {
        fHTotal = fPanelWidth + 160u;
        fVTotal = fPanelHeight + 89u;
    }
}

void NinpiaAMDFramebuffer::measureHardwareRefresh() {
    fNativeMilliHz = 60000u;
    if (fHead != 0 || !fMmio)
        return;
    const uint32_t ctl = rreg(ninpia::regs::kDcnOtg0Control);
    if (ctl == 0xFFFFFFFFu || (ctl & 1u) == 0u) {
        IOLog("NinpiaDisplay: OTG0 inactive (ctl=0x%x); assuming 60.000 Hz\n", ctl);
        return;
    }
    /* Fast edge-synchronized OTG0 frame-counter measurement (~115 ms, <0.09% error at 120 Hz)
     * with automatic 1000 ms fallback if edge misses. */
    auto waitEdge = [&](uint32_t &outC, uint64_t &outT) -> bool {
        const uint32_t initC = rreg(ninpia::regs::kDcnOtg0StatusFrameCount) & 0xFFFFFFu;
        for (uint32_t waitedUs = 0u; waitedUs < 50000u; waitedUs += 100u) {
            IODelay(100);
            const uint32_t curC = rreg(ninpia::regs::kDcnOtg0StatusFrameCount) & 0xFFFFFFu;
            if (curC != initC) {
                outC = curC;
                outT = mach_absolute_time();
                return true;
            }
        }
        return false;
    };
    uint32_t c0 = 0u, c1 = 0u;
    uint64_t t0 = 0ull, t1 = 0ull;
    bool edgeOk = waitEdge(c0, t0);
    if (edgeOk) {
        IOSleep(100);
        edgeOk = waitEdge(c1, t1);
    }
    uint32_t frames = edgeOk ? ((c1 - c0) & 0xFFFFFFu) : 0u;
    if (!edgeOk || frames < 4u) {
        c0 = rreg(ninpia::regs::kDcnOtg0StatusFrameCount) & 0xFFFFFFu;
        t0 = mach_absolute_time();
        IOSleep(1000);
        c1 = rreg(ninpia::regs::kDcnOtg0StatusFrameCount) & 0xFFFFFFu;
        t1 = mach_absolute_time();
        frames = (c1 - c0) & 0xFFFFFFu;
    }
    uint64_t ns = 0ull;
    if (t1 > t0)
        absolutetime_to_nanoseconds(t1 - t0, &ns);
    fNativeMilliHz = ninpia::display::snapMeasuredRefreshMilliHz(frames, ns, 60000u);
    IOLog("NinpiaDisplay: OTG0 refresh measured: %ux%u totals, %u frames in %llu us -> %u.%03u Hz\n",
          fHTotal, fVTotal, frames, static_cast<unsigned long long>(ns / 1000ull),
          fNativeMilliHz / 1000u, fNativeMilliHz % 1000u);
}

void NinpiaAMDFramebuffer::publishModeProperties() {
    setProperty("NinpiaFBHead", fHead, 32);
    setProperty("NinpiaFBWidth", fWidth, 32);
    setProperty("NinpiaFBHeight", fHeight, 32);
    setProperty("NinpiaFBRefreshMilliHz", fRefreshMilliHz, 32);
    setProperty("NinpiaFBHTotal", fHTotal, 32);
    setProperty("NinpiaFBVTotal", fVTotal, 32);
    setProperty("NinpiaFBOnline", fOnline ? kOSBooleanTrue : kOSBooleanFalse);
}

void NinpiaAMDFramebuffer::applyHardwareDrr(bool fromVbl, bool force) {
    if (fHead != 0 || !fMmio || fDarkPower || !pipeLiveForHw())
        return;
    if (fVblLock) IOLockLock(fVblLock);
    applyHardwareDrrLocked(fromVbl, force);
    if (fVblLock) IOLockUnlock(fVblLock);
}

void NinpiaAMDFramebuffer::applyHardwareDrrLocked(bool fromVbl, bool force) {
    if (fHead != 0 || !fMmio || fDarkPower || !pipeLiveForHw())
        return;
    uint64_t nowNs = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
    const uint64_t lastNs = __atomic_load_n(&fLastFlipNs, __ATOMIC_ACQUIRE);
    const uint64_t elapsedNs = (nowNs > lastNs && lastNs > 0) ? (nowNs - lastNs) : 0ull;
    const uint32_t threshMs = ninpia::display::clampDrrIdleMs(gFbDrrIdleMs);

    const bool allowAutoIdle = (gFbDrrAuto != 0) &&
                               !ninpia::display::shouldSuppressDrrAutoDrop(
                                   __atomic_load_n(&gFbWakeCurtain, __ATOMIC_ACQUIRE),
                                   nowNs,
                                   __atomic_load_n(&fDrrWakeGraceEndNs, __ATOMIC_ACQUIRE));

    const ninpia::display::DrrPlan next = ninpia::display::computeDrrPlan(
        (gFbDrr != 0) || (fRefreshMilliHz < fNativeMilliHz), allowAutoIdle,
        static_cast<uint32_t>(gFbDrrHz > 0 ? gFbDrrHz : 0),
        static_cast<uint32_t>(gFbDrrIdleHz > 0 ? gFbDrrIdleHz : 48),
        fNativeMilliHz, fRefreshMilliHz, fVTotal, elapsedNs, threshMs);

    if (!force && fDrrPlanValid &&
        next.drrActive == fDrrPlan.drrActive &&
        next.vTotalMin == fDrrPlan.vTotalMin &&
        next.ctrlVal == fDrrPlan.ctrlVal) {
        return;
    }

    const bool wasDrop = fDrrPlanValid && fDrrPlan.drrActive && (fDrrPlan.targetMilliHz < fRefreshMilliHz);
    const bool nowDrop = next.drrActive && (next.targetMilliHz < fRefreshMilliHz);

    /* Atomically update OTG0 V_TOTAL_MAX -> V_TOTAL_MIN -> V_TOTAL_CONTROL under fLock +
     * OTG0_MASTER_UPDATE_LOCK (strict lock order fVblLock -> fLock; MAX before MIN prevents
     * mid-scanout MIN > MAX tearing when dropping 120 Hz -> 48 Hz ~600 ms after wake!). */
    if (fLock) IOLockLock(fLock);
    if (__atomic_load_n(&fPsrActive, __ATOMIC_ACQUIRE))
        exitPsr1SyncLocked();
    otgLockLocked();
    wreg(ninpia::regs::kDcnOtg0VTotalMax, next.vTotalMax > 0 ? next.vTotalMax - 1u : 0u);
    wreg(ninpia::regs::kDcnOtg0VTotalMin, next.vTotalMin > 0 ? next.vTotalMin - 1u : 0u);
    wreg(ninpia::regs::kDcnOtg0VTotalCtrl, next.ctrlVal);
    otgUnlockLocked();
    if (fLock) IOLockUnlock(fLock);

    fDrrPlan = next;
    fDrrPlanValid = true;
    __atomic_store_n(&fDrrDropped, nowDrop, __ATOMIC_RELEASE);
    fDrrApplies++;
    if (!wasDrop && nowDrop) fDrrDrops++;
    if (wasDrop && !nowDrop) {
        fDrrSnaps++;
        if (!fromVbl && !fStopping && fVblCall && fVblRunning) {
            const uint64_t nowAbs = mach_absolute_time();
            uint64_t frameAbs = 0ull;
            nanoseconds_to_absolutetime(next.effFrameNs ? next.effFrameNs : fFrameNs, &frameAbs);
            const uint64_t curNext = __atomic_load_n(&fVblNextAbs, __ATOMIC_ACQUIRE);
            if (ninpia::display::shouldRescheduleVblOnDrrSnap(nowAbs, curNext, frameAbs)) {
                const uint64_t newNext = nowAbs + frameAbs;
                __atomic_store_n(&fVblNextAbs, newNext, __ATOMIC_RELEASE);
                const bool useStaged = ninpia::display::shouldUseStagedVbl(
                    gFbVblStaged, true, fDrrPlan, fRefreshMilliHz);
                uint64_t leadAbs = 0ull;
                nanoseconds_to_absolutetime(1500000ull, &leadAbs);
                const uint64_t wakeAt = (useStaged && newNext > nowAbs + leadAbs)
                                            ? (newNext - leadAbs)
                                            : newNext;
                thread_call_enter_delayed(fVblCall, wakeAt);
            }
        }
    }
}

void NinpiaAMDFramebuffer::programOgamPlanLocked(const ninpia::display::OgamPlan &plan) {
    if (fHead != 0 || !fMmio || fDarkPower || !plan.valid || !pipeLiveForHw())
        return;
    using namespace ninpia::display;

    if (!gFbGamma || plan.bypass) {
        /* Deduplicate redundant bypass programming (eliminates repeated OTG0 locks/MMIO spam) */
        if (!fGammaActive && fGammaBypassSynced)
            return;
        otgLockLocked();
        wreg(ninpia::regs::kDcnMpccOgam0Ctrl, kGammaModeBypass);
        otgUnlockLocked();
        /* Power-gate OGAM RAMA+RAMB when bypassed for zero idle power */
        const uint32_t pwr = rreg(ninpia::regs::kDcnMpccOgam0MemPwrCtrl);
        wreg(ninpia::regs::kDcnMpccOgam0MemPwrCtrl, (pwr & ~kGammaPwrDisBit) | kGammaPwrGate);
        fGammaActive = false;
        fGammaBypassSynced = true;
        fGammaBypasses++;
        fGammaEndQ16[0] = fGammaEndQ16[1] = fGammaEndQ16[2] = 65535u;
        return;
    }

    /* 1. Wake OGAM SRAM: clear force-sleep bits, set MPCC_OGAM_MEM_PWR_DIS, poll PWR_STATE==0 */
    uint32_t pwr = rreg(ninpia::regs::kDcnMpccOgam0MemPwrCtrl);
    pwr = (pwr & ~kGammaPwrGate) | kGammaPwrDisBit;
    wreg(ninpia::regs::kDcnMpccOgam0MemPwrCtrl, pwr);
    bool sramReady = false;
    for (int i = 0; i < 400; i++) {
        if ((rreg(ninpia::regs::kDcnMpccOgam0MemPwrCtrl) & kGammaPwrStateMask) == 0u) {
            sramReady = true;
            break;
        }
        IODelay(5);
    }
    if (!sramReady) {
        fGammaPwrFails++;
        return;
    }

    /* 2. Select inactive RAM bank (RAMA <-> RAMB) so programming is 100% invisible until flip */
    const uint32_t liveCtrl = rreg(ninpia::regs::kDcnMpccOgam0Ctrl);
    const bool useRamB = nextOgamBankIsRamB(liveCtrl);
    const uint32_t bankBase = useRamB ? ninpia::regs::kDcnMpccOgam0RamBBase
                                      : ninpia::regs::kDcnMpccOgam0RamABase;

    /* 3. Program all 35 PWL bank corner, slope, offset & 17 exponential region registers */
    wreg(bankBase + kOgamBankStartCntlB,  plan.startXC12);
    wreg(bankBase + kOgamBankStartCntlG,  plan.startXC12);
    wreg(bankBase + kOgamBankStartCntlR,  plan.startXC12);
    wreg(bankBase + kOgamBankStartSlopeB, plan.startSlope[2]);
    wreg(bankBase + kOgamBankStartSlopeG, plan.startSlope[1]);
    wreg(bankBase + kOgamBankStartSlopeR, plan.startSlope[0]);
    wreg(bankBase + kOgamBankStartBaseB,  plan.startBase[2]);
    wreg(bankBase + kOgamBankStartBaseG,  plan.startBase[1]);
    wreg(bankBase + kOgamBankStartBaseR,  plan.startBase[0]);
    wreg(bankBase + kOgamBankEndCntl1B,   plan.endBase[2]);
    wreg(bankBase + kOgamBankEndCntl2B,   plan.endXC10);
    wreg(bankBase + kOgamBankEndCntl1G,   plan.endBase[1]);
    wreg(bankBase + kOgamBankEndCntl2G,   plan.endXC10);
    wreg(bankBase + kOgamBankEndCntl1R,   plan.endBase[0]);
    wreg(bankBase + kOgamBankEndCntl2R,   plan.endXC10);
    wreg(bankBase + kOgamBankOffsetB,     0u);
    wreg(bankBase + kOgamBankOffsetG,     0u);
    wreg(bankBase + kOgamBankOffsetR,     0u);
    for (uint32_t r = 0; r < kGammaRegionRegs; r++)
        wreg(bankBase + kOgamBankRegion0_1 + r, plan.regionRegs[r]);

    /* 4. Stream 256 LUT points (broadcast RGB when identical, or R/G/B separately) */
    const uint32_t hostSel = useRamB ? kGammaLutHostRamB : 0u;
    if (plan.rgbEqual) {
        wreg(ninpia::regs::kDcnMpccOgam0LutCtrl, hostSel | kGammaLutMaskRgb);
        wreg(ninpia::regs::kDcnMpccOgam0LutIndex, 0u);
        for (uint32_t i = 0; i < kGammaHwPoints; i++)
            wreg(ninpia::regs::kDcnMpccOgam0LutData, plan.lut[0][i]);
    } else {
        static constexpr uint32_t kMasks[3] = { kGammaLutMaskR, kGammaLutMaskG, kGammaLutMaskB };
        for (uint32_t ch = 0; ch < 3u; ch++) {
            wreg(ninpia::regs::kDcnMpccOgam0LutCtrl, hostSel | kMasks[ch]);
            wreg(ninpia::regs::kDcnMpccOgam0LutIndex, 0u);
            for (uint32_t i = 0; i < kGammaHwPoints; i++)
                wreg(ninpia::regs::kDcnMpccOgam0LutData, plan.lut[ch][i]);
        }
    }

    /* 5. Atomically swap OGAM bank on next VBLANK under fLock + OTG0_MASTER_UPDATE_LOCK */
    otgLockLocked();
    wreg(ninpia::regs::kDcnMpccOgam0Ctrl, useRamB ? kGammaModeRamB : kGammaModeRamA);
    otgUnlockLocked();

    fGammaBankB = useRamB;
    fGammaActive = true;
    fGammaBypassSynced = false;
    fGammaApplies++;
    for (uint32_t ch = 0; ch < 3u; ch++)
        fGammaEndQ16[ch] = plan.endQ16[ch];
}

void NinpiaAMDFramebuffer::refreshHardwareGammaLocked() {
    if (fHead != 0 || !fMmio || fDarkPower)
        return;
    using namespace ninpia::display;
    if (!gFbGamma) {
        fOgamPlan = {};
        fOgamPlan.valid = true;
        fOgamPlan.bypass = true;
        programOgamPlanLocked(fOgamPlan);
        return;
    }
    uint32_t ov[3] = { kGammaScaleUnity, kGammaScaleUnity, kGammaScaleUnity };
    decodeRgb24Scales(static_cast<uint32_t>(gFbGammaRgb), ov);
    const uint32_t effR = static_cast<uint32_t>((static_cast<uint64_t>(fGammaScaleR) * ov[0] + 32768ull) >> 16);
    const uint32_t effG = static_cast<uint32_t>((static_cast<uint64_t>(fGammaScaleG) * ov[1] + 32768ull) >> 16);
    const uint32_t effB = static_cast<uint32_t>((static_cast<uint64_t>(fGammaScaleB) * ov[2] + 32768ull) >> 16);
    fillComposedOgamPlan(fOgamPlan, effR, effG, effB, fGammaBaseQ16, fGammaHasBase);
    programOgamPlanLocked(fOgamPlan);
}

void NinpiaAMDFramebuffer::refreshHardwareGamma() {
    if (fHead != 0 || !fMmio || fDarkPower)
        return;
    if (fLock) IOLockLock(fLock);
    refreshHardwareGammaLocked();
    if (fLock) IOLockUnlock(fLock);
}

void NinpiaAMDFramebuffer::programCscPlanLocked(const ninpia::display::CscPlan &plan) {
    if (fHead != 0 || !fMmio || fDarkPower || !plan.valid || !pipeLiveForHw())
        return;
    using namespace ninpia::display;

    if (plan.bypass) {
        if (!fCscActive && fCscBypassSynced)
            return;
        otgLockLocked();
        wreg(ninpia::regs::kDcnMpcOut0CscMode, kCscModeBypass);
        otgUnlockLocked();
        fCscActive = false;
        fCscBypassSynced = true;
        fCscBypasses++;
        fCscDiag[0] = fCscDiag[1] = fCscDiag[2] = static_cast<uint16_t>(kCscS213Unity);
        return;
    }

    /* Ensure OPP0 CSC coefficient format bit 0 == 0 (S2.13 fixed-point) */
    const uint32_t fmt = rreg(ninpia::regs::kDcnMpcOutCscCoefFormat);
    if (fmt != 0xFFFFFFFFu && (fmt & 1u) != 0u)
        wreg(ninpia::regs::kDcnMpcOutCscCoefFormat, fmt & ~1u);

    /* Double-buffer into inactive matrix bank (A <-> B) then swap atomically under OTG0_MASTER_UPDATE_LOCK */
    const uint32_t liveMode = rreg(ninpia::regs::kDcnMpcOut0CscMode);
    const bool useB = nextCscBankIsB(liveMode);
    const uint32_t base = useB ? ninpia::regs::kDcnMpcOut0CscBBase : ninpia::regs::kDcnMpcOut0CscABase;
    for (uint32_t i = 0; i < 6u; i++)
        wreg(base + i, plan.packed[i]);

    otgLockLocked();
    wreg(ninpia::regs::kDcnMpcOut0CscMode, useB ? kCscModeCoefB : kCscModeCoefA);
    otgUnlockLocked();

    fCscBankB = useB;
    fCscActive = true;
    fCscBypassSynced = false;
    fCscApplies++;
    fCscDiag[0] = plan.coeff[0];
    fCscDiag[1] = plan.coeff[5];
    fCscDiag[2] = plan.coeff[10];
}

void NinpiaAMDFramebuffer::refreshHardwareCscLocked() {
    if (fHead != 0 || !fMmio || fDarkPower)
        return;
    const ninpia::display::CscPlan plan = ninpia::display::buildCscPlan(gFbCsc);
    programCscPlanLocked(plan);
}

void NinpiaAMDFramebuffer::refreshHardwareCsc() {
    if (fHead != 0 || !fMmio || fDarkPower)
        return;
    if (fLock) IOLockLock(fLock);
    refreshHardwareCscLocked();
    if (fLock) IOLockUnlock(fLock);
}

bool NinpiaAMDFramebuffer::dmubPsrQueryStateLocked(uint32_t *stateOut) const {
    if (fHead != 0 || !fMmio || !mmioSafe() || gpuSleeping())
        return false;
    if ((rreg(ninpia::regs::kDcnDmcubScratch0) & 3u) != 3u)
        return false;
    /* DMUB GPINT register layout: [31:28]=status (1=send), [27:16]=cmd (7=GET_PSR_STATE), [15:0]=panel_inst(0) */
    const uint32_t cmdBase = (ninpia::display::kDmubGpintGetPsrState << 16);
    wreg(ninpia::regs::kDcnDmcubGpint1, 0x10000000u | cmdBase);
    for (int i = 0; i < 400; i++) {
        if (rreg(ninpia::regs::kDcnDmcubGpint1) == cmdBase) {
            if (stateOut) *stateOut = rreg(ninpia::regs::kDcnDmcubScratch7);
            return true;
        }
        IODelay(10);
    }
    return false;
}

bool NinpiaAMDFramebuffer::dmubPsrSendCmdLocked(uint8_t subType, uint32_t *stateOut) {
    if (fHead != 0 || !fMmio || !fFbMap || !mmioSafe() || gpuSleeping())
        return false;
    if ((rreg(ninpia::regs::kDcnDmcubScratch0) & 3u) != 3u)
        return false;
    if (ninpia::regs::kVramDmubCw4Off + 0x2000ull > fFbMap->getLength())
        return false;

    const uint32_t sz = rreg(ninpia::regs::kDcnDmcubInbox1Size);
    const uint32_t wp = rreg(ninpia::regs::kDcnDmcubInbox1Wptr);
    const uint32_t rp = rreg(ninpia::regs::kDcnDmcubInbox1Rptr);
    if (!sz || sz > 0x2000u || wp >= sz || (wp & 0x3Fu) != 0u || wp != rp)
        return false;

    volatile uint32_t *slot = reinterpret_cast<volatile uint32_t *>(
        fFbMap->getVirtualAddress() + ninpia::regs::kVramDmubCw4Off + wp);
    /* dmub_rb_cmd_psr_enable: header{type=64 (DMUB_CMD__PSR), sub_type=2(EN)/3(DIS), payload=0},
     * data{cmd_version=1, panel_inst=0} */
    slot[0] = 0x40u | (static_cast<uint32_t>(subType) << 8);
    slot[1] = 0x00000001u;
    for (uint32_t i = 2u; i < 16u; i++)
        slot[i] = 0u;
    __asm__ __volatile__("sfence" ::: "memory");
    (void)slot[0];
    wreg(ninpia::regs::kNbioHdpMemCoherencyFlush, 0u);
    (void)rreg(ninpia::regs::kNbioHdpMemCoherencyFlush);

    const uint32_t nw = (wp + 0x40u) % sz;
    wreg(ninpia::regs::kDcnDmcubInbox1Wptr, nw);
    bool consumed = false;
    for (int i = 0; i < 1000; i++) {
        if (rreg(ninpia::regs::kDcnDmcubInbox1Rptr) == nw) {
            consumed = true;
            break;
        }
        IODelay(20);
    }
    if (!consumed)
        return false;

    /* Poll DMCUB PSR state until target state is reached (max 100 ms) */
    uint32_t hwSt = 0xFFFFFFFFu;
    for (int i = 0; i < 400; i++) {
        if (dmubPsrQueryStateLocked(&hwSt)) {
            fPsrLastHwState = hwSt;
            const bool done = (subType == 2u) ? (hwSt != 0u) : (hwSt == 0u);
            if (done) {
                if (stateOut) *stateOut = hwSt;
                return true;
            }
        }
        IODelay(250);
    }
    if (stateOut) *stateOut = hwSt;
    return false;
}

bool NinpiaAMDFramebuffer::enterPsr1Locked() {
    if (fHead != 0 || fPsrTripped || __atomic_load_n(&fPsrActive, __ATOMIC_ACQUIRE))
        return false;
    uint32_t st = 0u;
    if (!dmubPsrSendCmdLocked(2u, &st)) {
        fPsrFails++;
        fPsrTripped = true;
        __atomic_store_n(&gFbPsr, 0, __ATOMIC_RELEASE);
        IOLog("NinpiaDisplay: PSR1 enter failed (hw_state=0x%x) — tripped OFF safely\n", st);
        return false;
    }
    __atomic_store_n(&fPsrActive, true, __ATOMIC_RELEASE);
    fPsrEnters++;
    return true;
}

void NinpiaAMDFramebuffer::exitPsr1SyncLocked() {
    if (!__atomic_exchange_n(&fPsrActive, false, __ATOMIC_ACQ_REL))
        return;
    uint32_t st = 0u;
    if (!dmubPsrSendCmdLocked(3u, &st)) {
        fPsrFails++;
        fPsrTripped = true;
        __atomic_store_n(&gFbPsr, 0, __ATOMIC_RELEASE);
        IOLog("NinpiaDisplay: PSR1 exit timed out (hw_state=0x%x) — tripped OFF safely\n", st);
        return;
    }
    fPsrExits++;
}

void NinpiaAMDFramebuffer::exitPsr1ForControl() {
    if (fHead != 0 || !fLock)
        return;
    IOLockLock(fLock);
    exitPsr1SyncLocked();
    if (__atomic_load_n(&gFbPsr, __ATOMIC_ACQUIRE) == 0)
        fPsrTripped = false;
    IOLockUnlock(fLock);
}

void NinpiaAMDFramebuffer::startVblTimer() {
    if (!fVblCall || fStopping) return;
    if (fVblLock) IOLockLock(fVblLock);
    if (!fVblRunning && !fStopping) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(static_cast<uint32_t>(fFrameNs / 1000ull), kMicrosecondScale, &deadline);
        __atomic_store_n(&fVblNextAbs, deadline, __ATOMIC_RELEASE);
        fVblRunning = true;
        thread_call_enter_delayed(fVblCall, deadline);
    }
    if (fVblLock) IOLockUnlock(fVblLock);
}

void NinpiaAMDFramebuffer::stopVblTimer() {
    if (fVblLock) IOLockLock(fVblLock);
    fVblRunning = false;
    if (fVblCall)
        thread_call_cancel(fVblCall);
    if (fVblLock) IOLockUnlock(fVblLock);
}

void NinpiaAMDFramebuffer::deliverVblInterrupts() {
    OSAddAtomic64(1, &gVblSeq[fHead]);
    IrqSlot snap[kMaxIrqSlots]{};
    uint32_t snapCount = 0u;
    if (fLock) IOLockLock(fLock);
    for (uint32_t i = 0; i < kMaxIrqSlots; i++) {
        if (fIrqs[i].enabled && fIrqs[i].proc &&
            fIrqs[i].type == kIOFBVBLInterruptType) {
            snap[snapCount++] = fIrqs[i];
        }
    }
    if (fLock) IOLockUnlock(fLock);
    for (uint32_t i = 0; i < snapCount; i++)
        snap[i].proc(snap[i].target, snap[i].ref);
}

/* Wait-free (~1 us, zero locks, zero MMIO) KMD IH v6.0 DCN VBL callback:
 * MUST NEVER acquire fLock/fVblLock or invoke IOFBInterruptProc synchronously on KMD's fIrqWl! */
void NinpiaAMDFramebuffer::onKmdHwVbl(uint32_t headMask) {
    const uint64_t nowAbs = mach_absolute_time();
    for (uint32_t h = 0u; h < kMaxHeads; h++) {
        if ((headMask & (1u << h)) == 0u)
            continue;
        NinpiaAMDFramebuffer *fb = __atomic_load_n(&gHeads[h], __ATOMIC_ACQUIRE);
        if (!fb || __atomic_load_n(&fb->fStopping, __ATOMIC_ACQUIRE))
            continue;
        __atomic_store_n(&fb->fLastHwVblAbs, nowAbs, __ATOMIC_RELEASE);
        __atomic_fetch_add(&fb->fHwVblIrqs, 1ull, __ATOMIC_RELAXED);
        if (fb->fHwVblCall)
            thread_call_enter(fb->fHwVblCall);
    }
}

void NinpiaAMDFramebuffer::onHwVblDispatch(thread_call_param_t p0, thread_call_param_t) {
    NinpiaAMDFramebuffer *me = static_cast<NinpiaAMDFramebuffer *>(p0);
    if (!me || __atomic_load_n(&me->fStopping, __ATOMIC_ACQUIRE) || me->fDarkPower)
        return;
    me->deliverVblInterrupts();
}

bool NinpiaAMDFramebuffer::armHwVblLocked(uint64_t nowNs) {
    if (__atomic_load_n(&fHwVblArmed, __ATOMIC_ACQUIRE))
        return true;
    NinpiaVblCtlFn ctlFn = __atomic_load_n(&gKmdVblCtlFn, __ATOMIC_ACQUIRE);
    if (!ctlFn)
        return false;
    __atomic_store_n(&fLastHwVblAbs, 0ull, __ATOMIC_RELEASE);
    fHwVblArmNs = nowNs;
    if (ctlFn(fHead, 1) > 0) {
        __atomic_store_n(&fHwVblArmed, true, __ATOMIC_RELEASE);
        return true;
    }
    fHwVblArmNs = 0ull;
    return false;
}

void NinpiaAMDFramebuffer::disarmHwVblLocked() {
    const bool was = __atomic_exchange_n(&fHwVblArmed, false, __ATOMIC_ACQ_REL);
    fHwVblArmNs = 0ull;
    __atomic_store_n(&fLastHwVblAbs, 0ull, __ATOMIC_RELEASE);
    if (was) {
        if (NinpiaVblCtlFn ctlFn = __atomic_load_n(&gKmdVblCtlFn, __ATOMIC_ACQUIRE))
            (void)ctlFn(fHead, 0);
    }
}

void NinpiaAMDFramebuffer::syncHwVblSysctlChanged(bool enable) {
    if (!fVblLock) return;
    IOLockLock(fVblLock);
    if (!enable) {
        disarmHwVblLocked();
        if (!fStopping && fVblRunning && fVblCall) {
            uint64_t dl = 0;
            const uint64_t us = fDarkPower ? 60000ull : ((fFrameNs ? fFrameNs : 16666667ull) / 1000ull);
            clock_interval_to_deadline(static_cast<uint32_t>(us), kMicrosecondScale, &dl);
            __atomic_store_n(&fVblNextAbs, dl, __ATOMIC_RELEASE);
            thread_call_enter_delayed(fVblCall, dl);
        }
    } else if (!fStopping && fVblRunning && fVblCall && !fDarkPower) {
        uint64_t dl = 0;
        clock_interval_to_deadline(10000u, kMicrosecondScale, &dl);
        thread_call_enter_delayed(fVblCall, dl);
    }
    IOLockUnlock(fVblLock);
}

void NinpiaAMDFramebuffer::onVblTimer(thread_call_param_t p0, thread_call_param_t) {
    NinpiaAMDFramebuffer *me = static_cast<NinpiaAMDFramebuffer *>(p0);
    if (!me)
        return;

    const bool primary = (me->fHead == 0);
    if (__atomic_load_n(&gFbHwVbl, __ATOMIC_ACQUIRE) != 0 &&
        (!__atomic_load_n(&gKmdVblRegFn, __ATOMIC_ACQUIRE) ||
         !__atomic_load_n(&gKmdVblCtlFn, __ATOMIC_ACQUIRE))) {
        resolveKmdVblHooks(me->fPci);
    }

    bool skipSwDeliver = false;
    bool hwVblStalledThisTick = false;
    if (me->fVblLock) IOLockLock(me->fVblLock);
    if (me->fStopping || !me->fVblRunning) {
        if (me->fVblLock) IOLockUnlock(me->fVblLock);
        return;
    }

    if (__atomic_load_n(&me->fHwVblArmed, __ATOMIC_ACQUIRE)) {
        uint64_t nowNs = 0ull, lastNs = 0ull;
        absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
        const uint64_t lastAbs = __atomic_load_n(&me->fLastHwVblAbs, __ATOMIC_ACQUIRE);
        if (lastAbs != 0ull)
            absolutetime_to_nanoseconds(lastAbs, &lastNs);
        const uint64_t refNs = (lastNs > 0ull) ? lastNs : me->fHwVblArmNs;
        const bool kmdIhOk = queryKmdIhActive();
        const bool stillElig = ninpia::display::shouldArmHwVbl(
            __atomic_load_n(&gFbHwVbl, __ATOMIC_ACQUIRE) != 0, kmdIhOk,
            me->fOnline, me->pipeLiveForHw(), me->fDarkPower, me->fStopping,
            __atomic_load_n(&gFbWakeCurtain, __ATOMIC_ACQUIRE),
            __atomic_load_n(&me->fVblRelaxed, __ATOMIC_ACQUIRE),
            __atomic_load_n(&me->fVblSlotEnabledCount, __ATOMIC_ACQUIRE) > 0);
        const bool stalled = ninpia::display::isHwVblStalled(true, nowNs, refNs);
        if (stillElig && !stalled) {
            skipSwDeliver = true;
        } else {
            if (stillElig && stalled) {
                me->fHwVblFallbacks++;
                hwVblStalledThisTick = true;
            }
            me->disarmHwVblLocked();
        }
    } else {
        const bool useStaged = ninpia::display::shouldUseStagedVbl(
            gFbVblStaged, primary, me->fDrrPlan, me->fRefreshMilliHz);

        if (!me->fDarkPower && useStaged) {
            const uint64_t now = mach_absolute_time();
            uint64_t nearAbs = 0;
            nanoseconds_to_absolutetime(50000ull, &nearAbs);
            const uint64_t nextAbs = __atomic_load_n(&me->fVblNextAbs, __ATOMIC_ACQUIRE);
            if (nextAbs > now + nearAbs) {
                thread_call_enter_delayed(me->fVblCall, nextAbs);
                if (me->fVblLock) IOLockUnlock(me->fVblLock);
                return;
            }
        }
    }
    if (me->fVblLock) IOLockUnlock(me->fVblLock);

    if (!skipSwDeliver)
        me->deliverVblInterrupts();

    /* Lightweight periodic DSCL0 self-heal on Head 0 (outside fVblLock to avoid lock hold
     * across polyphase tap streaming): recovers automatically if a shallow wake or external
     * register restore resets DSCL0 while a scaled HiDPI mode is active. */
    if (primary && !me->fDarkPower && !me->isModeSwitching() && me->fScaleActive && me->fLock) {
        if (me->fScaleHwDirty || skipSwDeliver || ((++me->fScaleWatchTick & 31u) == 0u)) {
            if (me->pipeLiveForHw()) {
                const uint32_t liveScl = me->rreg(ninpia::regs::kDcnDscl0SclMode);
                const uint32_t liveVp  = me->rreg(ninpia::regs::kDcnHubp0PriViewportDim);
                if (me->fScaleHwDirty || (liveScl & 1u) == 0u || liveVp != me->fDsclPlan.viewportDim) {
                    IOLockLock(me->fLock);
                    if (!me->fDarkPower && me->fScaleActive && me->pipeLiveForHw())
                        me->ensureScaledHwLocked(!me->fZcActive);
                    IOLockUnlock(me->fLock);
                }
            }
        }
    }

    if (me->fVblLock) IOLockLock(me->fVblLock);
    if (me->fStopping || !me->fVblRunning) {
        if (me->fVblLock) IOLockUnlock(me->fVblLock);
        return;
    }
    if (primary && !me->fDarkPower && gFbDrr)
        me->applyHardwareDrrLocked(true, false);

    uint64_t periodNs = me->fDarkPower
                            ? 60000000ull
                            : ((primary && gFbDrr && me->fDrrPlanValid && me->fDrrPlan.effFrameNs)
                                   ? me->fDrrPlan.effFrameNs
                                   : me->fFrameNs);

    /* Phase 3B (Safe On-Demand Idle VBL Relaxation: 48->20 Hz after 2.0s static, NEVER stops VBL)
     * and Phase 3D (Gated Experimental eDP PSR1, default OFF). */
    bool vblRelaxedNow = false;
    if (primary && !me->fDarkPower) {
        uint64_t nowNs = 0ull;
        absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
        const uint64_t lastNs = __atomic_load_n(&me->fLastFlipNs, __ATOMIC_ACQUIRE);
        const uint64_t idleElapsedNs = (nowNs > lastNs && lastNs > 0ull) ? (nowNs - lastNs) : 0ull;
        const int curtainMode = __atomic_load_n(&gFbWakeCurtain, __ATOMIC_ACQUIRE);
        const bool drrDropped = __atomic_load_n(&me->fDrrDropped, __ATOMIC_ACQUIRE);
        const bool asyncBusy = NinpiaAccelerator::isHeadAsyncBusy(me->fHead);

        const ninpia::display::VblIdlePlan vblPlan = ninpia::display::evalIdleVblPeriodNs(
            gFbVblIdleRelax != 0, true, me->fDarkPower, me->fStopping, curtainMode,
            gFbDrr != 0, drrDropped, asyncBusy, idleElapsedNs, periodNs);
        periodNs = vblPlan.periodNs;
        vblRelaxedNow = vblPlan.relaxed;
        const bool prevRelaxed = __atomic_exchange_n(&me->fVblRelaxed, vblRelaxedNow, __ATOMIC_ACQ_REL);
        if (!prevRelaxed && vblRelaxedNow) me->fVblRelaxEnters++;
        else if (prevRelaxed && !vblRelaxedNow) me->fVblRelaxExits++;

        const int psrEn = __atomic_load_n(&gFbPsr, __ATOMIC_ACQUIRE);
        const bool psrAct = __atomic_load_n(&me->fPsrActive, __ATOMIC_ACQUIRE);
        if (psrEn != 0 || psrAct) {
            const ninpia::display::Psr1Action act = ninpia::display::evalPsr1Policy(
                psrEn != 0, psrAct, me->fPsrTripped, true, me->fDarkPower, me->fStopping,
                curtainMode, __atomic_load_n(&me->fPendingReveal, __ATOMIC_ACQUIRE),
                me->pipeLiveForHw(), drrDropped, asyncBusy, idleElapsedNs);
            if (act != ninpia::display::kPsr1Noop && me->fLock) {
                IOLockLock(me->fLock);
                if (act == ninpia::display::kPsr1Enter)
                    (void)me->enterPsr1Locked();
                else if (act == ninpia::display::kPsr1Exit)
                    me->exitPsr1SyncLocked();
                IOLockUnlock(me->fLock);
            }
        }
    } else if (primary) {
        if (__atomic_exchange_n(&me->fVblRelaxed, false, __ATOMIC_ACQ_REL))
            me->fVblRelaxExits++;
    }

    /* Wave 3: Reconcile true hardware DCN OTG VUPDATE_NO_LOCK VBLANK interrupts.
     * Automatically masks OTG IRQ on Battery 20 Hz vbl_relax / wake_curtain / darkPower,
     * and keeps fVblCall alive as an 80 ms/250 ms housekeeping & fallback watchdog. */
    const bool wantHwVbl = ninpia::display::shouldArmHwVbl(
        __atomic_load_n(&gFbHwVbl, __ATOMIC_ACQUIRE) != 0, queryKmdIhActive(),
        me->fOnline, me->pipeLiveForHw(), me->fDarkPower, me->fStopping,
        __atomic_load_n(&gFbWakeCurtain, __ATOMIC_ACQUIRE), vblRelaxedNow,
        __atomic_load_n(&me->fVblSlotEnabledCount, __ATOMIC_ACQUIRE) > 0);
    if (wantHwVbl) {
        bool armedNow = __atomic_load_n(&me->fHwVblArmed, __ATOMIC_ACQUIRE);
        if (!armedNow && !hwVblStalledThisTick) {
            uint64_t nowNs = 0ull;
            absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
            armedNow = me->armHwVblLocked(nowNs);
        }
        if (armedNow) {
            const uint64_t wdNs = ninpia::display::selectHwVblWatchdogNs(
                __atomic_load_n(&me->fLastHwVblAbs, __ATOMIC_ACQUIRE) != 0ull);
            uint64_t wdAbs = 0ull;
            nanoseconds_to_absolutetime(wdNs, &wdAbs);
            const uint64_t wakeAt = mach_absolute_time() + wdAbs;
            __atomic_store_n(&me->fVblNextAbs, wakeAt, __ATOMIC_RELEASE);
            if (!me->fStopping && me->fVblRunning)
                thread_call_enter_delayed(me->fVblCall, wakeAt);
            if (me->fVblLock) IOLockUnlock(me->fVblLock);
            return;
        }
    } else if (__atomic_load_n(&me->fHwVblArmed, __ATOMIC_ACQUIRE)) {
        me->disarmHwVblLocked();
    }

    /* Hardware DCN OTG VBLANK phase-lock (zero FPU/XMM): align software VBL ticks just after
     * real hardware VBLANK (lines 16..140, target 64) so HUBP_EARLIEST_INUSE is already latched
     * on the first software VBL tick after boot, mode switch, DRR change, or S0i3 wake. */
    bool phaseNudged = false;
    if (!me->fDarkPower && !vblRelaxedNow && me->pipeLiveForHw()) {
        const uint32_t rawPos = me->rreg(ninpia::regs::kDcnOtg0StatusPosition + me->fHead * ninpia::regs::kDcnOtgStride);
        const uint32_t effVt  = (primary && me->fDrrPlanValid && me->fDrrPlan.vTotalMin >= me->fVTotal)
                                    ? me->fDrrPlan.vTotalMin
                                    : me->fVTotal;
        const uint64_t lockedNs = ninpia::display::computeOtgPhaseLockNextPeriodNs(rawPos, effVt, periodNs);
        if (lockedNs != periodNs) {
            periodNs = lockedNs;
            phaseNudged = true;
            me->fVblPhaseLocks++;
        }
    }

    uint64_t periodAbs = 0;
    nanoseconds_to_absolutetime(periodNs, &periodAbs);
    const uint64_t now = mach_absolute_time();
    const uint64_t prevNext = __atomic_load_n(&me->fVblNextAbs, __ATOMIC_ACQUIRE);
    const uint64_t newNext = (!phaseNudged && prevNext && prevNext + periodAbs > now)
                                 ? (prevNext + periodAbs)
                                 : (now + periodAbs);
    __atomic_store_n(&me->fVblNextAbs, newNext, __ATOMIC_RELEASE);

    const bool nextStaged = !me->fDarkPower && !vblRelaxedNow &&
                            ninpia::display::shouldUseStagedVbl(gFbVblStaged, primary, me->fDrrPlan, me->fRefreshMilliHz);
    uint64_t leadAbs = 0;
    nanoseconds_to_absolutetime(1500000ull, &leadAbs);
    const uint64_t wakeAt = (nextStaged && newNext > now + leadAbs) ? (newNext - leadAbs) : newNext;
    if (!me->fStopping && me->fVblRunning)
        thread_call_enter_delayed(me->fVblCall, wakeAt);
    if (me->fVblLock) IOLockUnlock(me->fVblLock);
}

bool NinpiaAMDFramebuffer::checkZcFaultLocked() {
    if (!fMmio) return false;
    const uint32_t st = rreg(ninpia::regs::kDcnVmFaultStatus);
    if ((st & 0xFFFFu) != 0u) {
        const uint32_t hi = rreg(ninpia::regs::kDcnVmFaultAddrMsb);
        const uint32_t lo = rreg(ninpia::regs::kDcnVmFaultAddrLsb);
        wreg(ninpia::regs::kDcnVmFaultCntl, 1u); /* DCN_VM_ERROR_STATUS_CLEAR */
        wreg(ninpia::regs::kDcnVmFaultCntl, 0u);
        __atomic_add_fetch(&gFbZcFaults, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&gFbZeroCopy, 0, __ATOMIC_RELEASE);
        returnToHomeLocked();
        IOLog("NinpiaDisplay: DCN VMID15 fault (st=0x%08x addr=0x%x_%08x) — tripped to fast WC BAR0 fallback\n",
              st, hi, lo);
        return true;
    }
    return false;
}

void NinpiaAMDFramebuffer::setZcHwPixFmtLocked(uint32_t hwFmt) {
    if (fHead >= kMaxHeads || !fMmio || hwFmt == 0u || hwFmt == fZcHwPixFmt)
        return;
    const uint32_t hubpReg = ninpia::regs::kDcnHubp0SurfConfig + fHead * ninpia::regs::kDcnHubpStride;
    const uint32_t cnvcReg = ninpia::regs::kDcnCnvc0SurfPixFmt + fHead * ninpia::regs::kDcnCnvcStride;
    const uint32_t curHubp = rreg(hubpReg);
    const uint32_t curCnvc = rreg(cnvcReg);
    if (curHubp == 0xFFFFFFFFu || curCnvc == 0xFFFFFFFFu)
        return;
    if ((curHubp & 0x7Fu) != (hwFmt & 0x7Fu))
        wreg(hubpReg, (curHubp & ~0x7Fu) | (hwFmt & 0x7Fu));
    if ((curCnvc & 0x7Fu) != (hwFmt & 0x7Fu))
        wreg(cnvcReg, (curCnvc & ~0x7Fu) | (hwFmt & 0x7Fu));
    fZcHwPixFmt = hwFmt;
}

void NinpiaAMDFramebuffer::ensureVsyncFlipCtrlLocked() const {
    if (fHead >= kMaxHeads || !fMmio)
        return;
    const uint32_t flipReg = ninpia::regs::kDcnHubp0FlipCtrl + fHead * ninpia::regs::kDcnHubpStride;
    const uint32_t cur = rreg(flipReg);
    const uint32_t clean = ninpia::display::sanitizeFlipControlForVsync(cur);
    if (cur != 0xFFFFFFFFu && clean != cur)
        wreg(flipReg, clean);
}

uint64_t NinpiaAMDFramebuffer::activeLinearHomeMcLocked() const {
    return (fHead == 0u && fScaleActive && fScaleMc != 0ull) ? fScaleMc : fHomeMc;
}

uint32_t NinpiaAMDFramebuffer::activeLinearPitchPxLocked() const {
    if (fHead == 0u && fScaleActive && fDsclPlan.pitchPx > 0u)
        return fDsclPlan.pitchPx;
    if (fHwPitchBytes >= 4u)
        return fHwPitchBytes / 4u;
    return (fPanelWidth > 0u) ? fPanelWidth : 2880u;
}

void NinpiaAMDFramebuffer::saveNativeScaleRegsLocked() {
    if (fHead != 0u || !fMmio || fScaleSavedValid || !pipeLiveForHw())
        return;
    using namespace ninpia::regs;
    static constexpr uint32_t kRegs[] = {
        kDcnDscl0MemPwrCtrl, kDcnDscl0Autocal, kDcnDscl0Control,
        kDcnDscl0RecoutStart, kDcnDscl0RecoutSize, kDcnDscl0MpcSize,
        kDcnDscl0LbDataFormat, kDcnDscl0LbMemCtrl,
        kDcnDscl0HorzRatio, kDcnDscl0VertRatio, kDcnDscl0HorzRatioC, kDcnDscl0VertRatioC,
        kDcnDscl0HorzInit, kDcnDscl0HorzInitC, kDcnDscl0VertInit, kDcnDscl0VertInitC,
        kDcnDscl0SclTapCtrl, kDcnDscl0TwoTapCtrl,
        kDcnHubp0PriViewportDim, kDcnHubp0PriVpStart,
        kDcnHubp0SecVpDim, kDcnHubp0SecVpStart,
        kDcnHubp0PriVpDimC, kDcnHubp0PriVpStartC,
        kDcnHubp0SecVpDimC, kDcnHubp0SecVpStartC,
        kDcnDscl0SclMode,
    };
    fScaleSavedCount = 0u;
    for (uint32_t reg : kRegs) {
        if (fScaleSavedCount < kMaxSavedScaleRegs)
            fScaleSaved[fScaleSavedCount++] = { reg, rreg(reg) };
    }
    fScaleSavedValid = true;
}

void NinpiaAMDFramebuffer::clearScaleLinearLocked(uint32_t pitchPx, uint32_t height) {
    if (!fScaleFbMap || pitchPx == 0u || height == 0u)
        return;
    const uint64_t bytes = static_cast<uint64_t>(pitchPx) * height * 4ull;
    if (bytes > fScaleFbMap->getLength())
        return;
    uint8_t *dst = reinterpret_cast<uint8_t *>(fScaleFbMap->getVirtualAddress());
    uint64_t rem = bytes;
    static constexpr uint64_t kOpaqueBlackPair = 0xFF000000FF000000ull;
    while (rem >= 64ull) {
        __asm__ __volatile__(
            "movntiq %[z],  0(%[d])\n\t"
            "movntiq %[z],  8(%[d])\n\t"
            "movntiq %[z], 16(%[d])\n\t"
            "movntiq %[z], 24(%[d])\n\t"
            "movntiq %[z], 32(%[d])\n\t"
            "movntiq %[z], 40(%[d])\n\t"
            "movntiq %[z], 48(%[d])\n\t"
            "movntiq %[z], 56(%[d])\n\t"
            :
            : [d] "r"(dst), [z] "r"(kOpaqueBlackPair)
            : "memory");
        dst += 64u;
        rem -= 64u;
    }
    while (rem >= 8ull) {
        __asm__ __volatile__("movntiq %[z], (%[d])" :: [d] "r"(dst), [z] "r"(kOpaqueBlackPair) : "memory");
        dst += 8u;
        rem -= 8u;
    }
    __asm__ __volatile__("sfence" ::: "memory");
    if (fMmio && mmioSafe()) {
        wreg(ninpia::regs::kNbioHdpMemCoherencyFlush, 0u);
        (void)rreg(ninpia::regs::kNbioHdpMemCoherencyFlush);
    }
}

void NinpiaAMDFramebuffer::programDsclPlanLocked(const ninpia::scale::DsclPlan &plan, bool programLinearAddr) {
    if (fHead != 0u || !fMmio || !plan.valid || plan.bypass || !pipeLiveForHw())
        return;
    using namespace ninpia::regs;
    if (__atomic_load_n(&fPsrActive, __ATOMIC_ACQUIRE))
        exitPsr1SyncLocked();

    /* Wake DSCL0 SRAM and wait for power-on before streaming polyphase filter taps */
    wreg(kDcnDscl0MemPwrCtrl, 0u);
    (void)rreg(kDcnDscl0MemPwrCtrl);
    for (int i = 0; i < 200; i++) {
        const uint32_t ps = rreg(kDcnDscl0MemPwrCtrl);
        if (ps == 0xFFFFFFFFu || (ps & 0xFF00u) == 0u)
            break;
        IODelay(5);
    }
    IODelay(10);

    otgLockLocked();
    const uint32_t curBank = (rreg(kDcnDscl0SclMode) >> 12) & 1u;
    wreg(kDcnDscl0SclMode, 1u | (curBank << 8));
    wreg(kDcnDscl0Autocal, 0u);
    wreg(kDcnDscl0Control, 0u);
    wreg(kDcnDscl0RecoutStart, 0u);
    wreg(kDcnDscl0RecoutSize, plan.recoutSize);
    wreg(kDcnDscl0MpcSize, plan.recoutSize);
    wreg(kDcnDscl0LbDataFormat, 0u);
    wreg(kDcnDscl0LbMemCtrl, ninpia::scale::kDsclLbMemCtrl);
    wreg(kDcnDscl0HorzRatio, plan.hRatio);
    wreg(kDcnDscl0VertRatio, plan.vRatio);
    wreg(kDcnDscl0HorzRatioC, plan.hRatio);
    wreg(kDcnDscl0VertRatioC, plan.vRatio);
    wreg(kDcnDscl0HorzInit, plan.hInit);
    wreg(kDcnDscl0HorzInitC, plan.hInit);
    wreg(kDcnDscl0VertInit, plan.vInit);
    wreg(kDcnDscl0VertInitC, plan.vInit);
    wreg(kDcnDscl0SclTapCtrl, plan.tapCtrl);
    wreg(kDcnDscl0TwoTapCtrl, 0u);
    wreg(kDcnHubp0PriViewportDim, plan.viewportDim);
    wreg(kDcnHubp0PriVpStart, 0u);
    wreg(kDcnHubp0SecVpDim, plan.viewportDim);
    wreg(kDcnHubp0SecVpStart, 0u);
    wreg(kDcnHubp0PriVpDimC, plan.viewportDim);
    wreg(kDcnHubp0PriVpStartC, 0u);
    wreg(kDcnHubp0SecVpDimC, plan.viewportDim);
    wreg(kDcnHubp0SecVpStartC, 0u);

    /* Load 33 symmetric phases (64 phases total) into inactive H and V coefficient RAM banks */
    wreg(kDcnDscl0CoefRamTapSel, ninpia::scale::kDsclTapSelHorz);
    for (uint32_t i = 0u; i < ninpia::scale::kDsclCoefDwords; i++)
        wreg(kDcnDscl0CoefRamTapData, plan.hCoefDwords[i]);
    wreg(kDcnDscl0CoefRamTapSel, ninpia::scale::kDsclTapSelVert);
    for (uint32_t i = 0u; i < ninpia::scale::kDsclCoefDwords; i++)
        wreg(kDcnDscl0CoefRamTapData, plan.vCoefDwords[i]);

    /* Atomically swap coefficient bank + enable RGB polyphase scaling */
    wreg(kDcnDscl0SclMode, 1u | ((curBank ^ 1u) << 8));
    if (programLinearAddr && fScaleMc != 0ull) {
        setZcHwPixFmtLocked(ninpia::display::kDcnSurfPixFmtArgb8888);
        ensureVsyncFlipCtrlLocked();
        wreg(kDcnHubp0Pitch, (plan.pitchPx > 0u) ? (plan.pitchPx - 1u) : (plan.srcW - 1u));
        wreg(kDcnHubp0VmidSettings0, 0u);
        wreg(kDcnHubp0PriAddrHi, static_cast<uint32_t>((fScaleMc >> 32) & 0xFFFFu));
        wreg(kDcnHubp0PriAddrLo, static_cast<uint32_t>(fScaleMc & 0xFFFFFFFFull));
    }
    otgUnlockLocked();
    fZcLastPitch = 0u;
    fScaleHwDirty = false;
}

void NinpiaAMDFramebuffer::restoreNativeScaleRegsLocked() {
    if (fHead != 0u || !fMmio || !pipeLiveForHw())
        return;
    using namespace ninpia::regs;
    if (__atomic_load_n(&fPsrActive, __ATOMIC_ACQUIRE))
        exitPsr1SyncLocked();

    const uint32_t nativeDim = (fPanelHeight << 16) | fPanelWidth;
    const uint32_t nativePitch = (fHwPitchBytes >= 4u) ? (fHwPitchBytes / 4u - 1u) : (fPanelWidth - 1u);
    otgLockLocked();
    if (fScaleSavedValid) {
        for (uint32_t i = 0u; i < fScaleSavedCount; i++)
            wreg(fScaleSaved[i].reg, fScaleSaved[i].val);
    } else {
        wreg(kDcnDscl0SclMode, 0u);
        wreg(kDcnDscl0RecoutSize, nativeDim);
        wreg(kDcnDscl0MpcSize, nativeDim);
        wreg(kDcnHubp0PriViewportDim, nativeDim);
        wreg(kDcnHubp0PriVpStart, 0u);
        wreg(kDcnHubp0SecVpDim, nativeDim);
        wreg(kDcnHubp0SecVpStart, 0u);
        wreg(kDcnHubp0PriVpDimC, nativeDim);
        wreg(kDcnHubp0PriVpStartC, 0u);
        wreg(kDcnHubp0SecVpDimC, nativeDim);
        wreg(kDcnHubp0SecVpStartC, 0u);
    }
    setZcHwPixFmtLocked(ninpia::display::kDcnSurfPixFmtArgb8888);
    ensureVsyncFlipCtrlLocked();
    wreg(kDcnHubp0Pitch, nativePitch);
    wreg(kDcnHubp0VmidSettings0, 0u);
    wreg(kDcnHubp0PriAddrHi, static_cast<uint32_t>((fHomeMc >> 32) & 0xFFFFu));
    wreg(kDcnHubp0PriAddrLo, static_cast<uint32_t>(fHomeMc & 0xFFFFFFFFull));
    otgUnlockLocked();
    fZcLastPitch = 0u;
    fScaleHwDirty = false;
}

void NinpiaAMDFramebuffer::ensureScaledHwLocked(bool programLinearAddr) {
    if (fHead != 0u || !fScaleActive || !fDsclPlan.valid || !fMmio || !pipeLiveForHw())
        return;
    const bool checkLinear = programLinearAddr && !fZcActive && (fScaleMc != 0ull);
    const bool needProg = ninpia::display::needsDsclReprogram(
        rreg(ninpia::regs::kDcnHubp0PriViewportDim), fDsclPlan.viewportDim,
        rreg(ninpia::regs::kDcnDscl0SclMode),
        rreg(ninpia::regs::kDcnDscl0HorzRatio), fDsclPlan.hRatio,
        rreg(ninpia::regs::kDcnDscl0VertRatio), fDsclPlan.vRatio,
        rreg(ninpia::regs::kDcnDscl0SclTapCtrl), fDsclPlan.tapCtrl,
        rreg(ninpia::regs::kDcnDscl0RecoutSize), fDsclPlan.recoutSize,
        checkLinear,
        checkLinear ? rreg(ninpia::regs::kDcnHubp0PriAddrLo) : 0u,
        static_cast<uint32_t>(fScaleMc));
    if (needProg) {
        if (programLinearAddr && fScaleFbMap)
            clearScaleLinearLocked(fDsclPlan.pitchPx, fDsclPlan.srcH);
        programDsclPlanLocked(fDsclPlan, programLinearAddr);
    } else {
        fScaleHwDirty = false;
    }
}

IOReturn NinpiaAMDFramebuffer::applyHardwareScaleMode(uint32_t targetW, uint32_t targetH, uint32_t targetRowBytes) {
    if (fHead != 0u || !fLock)
        return kIOReturnUnsupported;
    const bool wantScale = (targetW != fPanelWidth || targetH != fPanelHeight);
    ninpia::scale::DsclPlan plan{};
    IOMemoryMap *newScaleMap = nullptr;

    if (wantScale) {
        if (!fScaleEnabled || fFbPhys == 0ull)
            return kIOReturnUnsupportedMode;
        plan = ninpia::scale::buildDsclPlan(targetW, targetH, fPanelWidth, fPanelHeight);
        if (!plan.valid || plan.bypass)
            return kIOReturnUnsupportedMode;
        if (!fScaleFbMap) {
            if (IODeviceMemory *dm = IODeviceMemory::withRange(
                    fFbPhys + ninpia::regs::kVramDsclLinearOff, ninpia::regs::kVramDsclLinearBytes)) {
                newScaleMap = dm->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
                dm->release();
            }
            if (!newScaleMap)
                return kIOReturnNoMemory;
        }
    }

    /* Atomically gate ZC/async flips and drain any in-flight async flip BEFORE mutating DSCL0,
     * HUBP0 viewport/pitch, or fWidth/fHeight so old-resolution surfaces cannot race mode switch! */
    __atomic_store_n(&fModeSwitching, true, __ATOMIC_RELEASE);
    __atomic_add_fetch(&fModeEpoch, 1u, __ATOMIC_ACQ_REL);
    for (uint32_t w = 0u; w < 100u && NinpiaAccelerator::isHeadAsyncBusy(fHead); w++)
        IOSleep(1);

    IOMemoryDescriptor *deferredMds[ninpia::display::kZcMaxSlots]{};
    IOLockLock(fLock);
    if (newScaleMap) {
        if (!fScaleFbMap) {
            fScaleFbMap = newScaleMap;
            newScaleMap = nullptr;
            fScaleMc = fFbMcBase + ninpia::regs::kVramDsclLinearOff;
        }
    }

    /* Exit VMID15 cleanly (waits for EARLIEST_INUSE != 15 AND SURFACE_FLIP_PENDING == 0)
     * and release old-resolution pinned ZC slots before changing viewport/pitch. */
    returnToHomeLocked();
    releaseZcSlotsLocked(gZcVmReady, deferredMds);

    const uint32_t prevW = fWidth;
    const uint32_t prevH = fHeight;
    bool latchedOnVbl = false;
    if (wantScale) {
        if (!fScaleActive && !fScaleSavedValid && pipeLiveForHw())
            saveNativeScaleRegsLocked();
        clearScaleLinearLocked(plan.pitchPx, plan.srcH);
        fDsclPlan = plan;
        fScaleActive = true;
        fWidth = targetW;
        fHeight = targetH;
        fRowBytes = targetRowBytes;
        if (pipeLiveForHw()) {
            const uint32_t preFc = readOtgFrameCount();
            programDsclPlanLocked(fDsclPlan, true);
            waitHwFlipSettledLocked(preFc, 40u);
            latchedOnVbl = true;
        } else {
            fScaleHwDirty = true;
        }
    } else {
        fScaleActive = false;
        fScaleHwDirty = false;
        fDsclPlan = {};
        fWidth = fPanelWidth;
        fHeight = fPanelHeight;
        fRowBytes = fHwPitchBytes;
        if (pipeLiveForHw()) {
            const uint32_t preFc = readOtgFrameCount();
            restoreNativeScaleRegsLocked();
            waitHwFlipSettledLocked(preFc, 40u);
            latchedOnVbl = true;
        }
    }
    if (latchedOnVbl && fMmio && pipeLiveForHw()) {
        wreg(ninpia::regs::kDcnVmFaultCntl, 1u);
        (void)rreg(ninpia::regs::kDcnVmFaultCntl);
        wreg(ninpia::regs::kDcnVmFaultCntl, 0u);
    }
    /* Issue #12: invalidate VMID15 head/global ready flags on HiDPI scale mode switches
     * (matching returnToHomeLinear) so the first post-switch zero-copy flip cleanly
     * re-initializes DCN_VM_CONTEXT15 instead of hitting a stale !needHeadInit fast path. */
    fZcPowerDirty = true;
    fZcVmReady = false;
    fZcLastPitch = 0u;
    fZcHwPixFmt = 0u;
    if (gZcVmLock) {
        IOLockLock(gZcVmLock);
        gZcHeadCleanMask &= ~(1u << fHead);
        if (fHead == 0u) {
            gZcPowerDirty = true;
            gZcVmReady = false;
            gZcHeadCleanMask = 0u;
        }
        IOLockUnlock(gZcVmLock);
    }
    IOLockUnlock(fLock);

    OSSafeReleaseNULL(newScaleMap);
    for (uint32_t i = 0u; i < ninpia::display::kZcMaxSlots; i++) {
        if (deferredMds[i]) {
            deferredMds[i]->complete(kIODirectionOut);
            deferredMds[i]->release();
        }
    }
    __atomic_store_n(&fModeSwitching, false, __ATOMIC_RELEASE);
    setProperty("NinpiaFBScaledMode", wantScale ? static_cast<uint64_t>(targetW) : 0ull, 32u);
    IOLog("NinpiaDisplay: DSCL0 mode %ux%u -> %ux%u (panel %ux%u, pitch=%u px, scaled=%d)\n",
          prevW, prevH, fWidth, fHeight, fPanelWidth, fPanelHeight,
          fRowBytes / 4u, wantScale ? 1 : 0);
    return kIOReturnSuccess;
}

void NinpiaAMDFramebuffer::zcHomeSoftLocked() {
    if (!fMmio) return;
    const uint32_t stride = fHead * ninpia::regs::kDcnHubpStride;
    const bool live = pipeLiveForHw();
    const bool hwTlbOn = live && (rreg(ninpia::regs::kDcnHubp0MxL1TlbCntl + stride) != 0u);
    if (!fZcActive && !hwTlbOn && fZcHwPixFmt == ninpia::display::kDcnSurfPixFmtArgb8888)
        return;
    if (live) {
        const uint64_t homeMc = activeLinearHomeMcLocked();
        const uint32_t homePitchPx = activeLinearPitchPxLocked();
        /* Return to VMID=0 + L1 TLB=0 + 8-bit ARGB8888 under OTG_MASTER_UPDATE_LOCK without
         * tearing down pinned VMID15 slots, so even single-frame linear fallback never leaves
         * VMID=0 scanning with 0x3B03=0x19 (Issue #12). */
        otgLockLocked();
        setZcHwPixFmtLocked(ninpia::display::kDcnSurfPixFmtArgb8888);
        ensureVsyncFlipCtrlLocked();
        wreg(ninpia::regs::kDcnHubp0MxL1TlbCntl + stride, 0u);
        wreg(ninpia::regs::kDcnHubp0Pitch + stride, (homePitchPx > 0u) ? (homePitchPx - 1u) : 2879u);
        wreg(ninpia::regs::kDcnHubp0VmidSettings0 + stride, 0u);
        wreg(ninpia::regs::kDcnHubp0PriAddrHi + stride, static_cast<uint32_t>((homeMc >> 32) & 0xFFFFu));
        wreg(ninpia::regs::kDcnHubp0PriAddrLo + stride, static_cast<uint32_t>(homeMc & 0xFFFFFFFFull));
        otgUnlockLocked();
        if (fZcActive || isHubpOnVmid15Locked())
            waitVmid0Locked();
        (void)rreg(ninpia::regs::kDcnHubp0MxL1TlbCntl + stride);
        wreg(ninpia::regs::kDcnVmFaultCntl, 1u);
        (void)rreg(ninpia::regs::kDcnVmFaultCntl);
        wreg(ninpia::regs::kDcnVmFaultCntl, 0u);
    }
    fZcActive = false;
    __atomic_store_n(&fZcLastVa, 0ull, __ATOMIC_RELEASE);
    fZcLastPitch = 0u;
}

void NinpiaAMDFramebuffer::returnToHomeLocked() {
    if (!fMmio) return;
    const uint32_t stride = fHead * ninpia::regs::kDcnHubpStride;
    const bool live = pipeLiveForHw();
    const bool hwVmid15 = live && ((rreg(ninpia::regs::kDcnHubp0VmidSettings0 + stride) & 0xFu) == 15u);
    const bool hwTlbOn = live && (rreg(ninpia::regs::kDcnHubp0MxL1TlbCntl + stride) != 0u);
    const bool needFmtRestore = (fZcHwPixFmt != ninpia::display::kDcnSurfPixFmtArgb8888);
    if (!ninpia::display::shouldReturnToHomeLinear(fZcActive, hwVmid15, hwTlbOn, needFmtRestore)) {
        __atomic_store_n(&fZcLastVa, 0ull, __ATOMIC_RELEASE);
        fZcLastPitch = 0u;
        return;
    }
    if (live) {
        const uint64_t homeMc = activeLinearHomeMcLocked();
        const uint32_t homePitchPx = activeLinearPitchPxLocked();
        /* Issue #12: atomically disable HUBP DCN VM L1 TLB (0x3B03=0) alongside VMID=0 +
         * 8-bit ARGB8888 + homeMc under OTG_MASTER_UPDATE_LOCK (matching edp_vm0 / plan_edp_plane),
         * wait for EARLIEST_INUSE to exit VMID=15, then clear DCN_VM_ERROR_STATUS so VMID=0
         * linear scanout never latches 0x08000000 faults or blocks runtime 1->0->1 re-arm. */
        otgLockLocked();
        setZcHwPixFmtLocked(ninpia::display::kDcnSurfPixFmtArgb8888);
        ensureVsyncFlipCtrlLocked();
        wreg(ninpia::regs::kDcnHubp0MxL1TlbCntl + stride, 0u);
        wreg(ninpia::regs::kDcnHubp0Pitch + stride, (homePitchPx > 0u) ? (homePitchPx - 1u) : 2879u);
        wreg(ninpia::regs::kDcnHubp0VmidSettings0 + stride, 0u);
        wreg(ninpia::regs::kDcnHubp0PriAddrHi + stride, static_cast<uint32_t>((homeMc >> 32) & 0xFFFFu));
        wreg(ninpia::regs::kDcnHubp0PriAddrLo + stride, static_cast<uint32_t>(homeMc & 0xFFFFFFFFull));
        otgUnlockLocked();
        if (fZcActive || hwVmid15 || isHubpOnVmid15Locked())
            waitVmid0Locked();
        (void)rreg(ninpia::regs::kDcnHubp0MxL1TlbCntl + stride);
        IODelay(20);
        wreg(ninpia::regs::kDcnVmFaultCntl, 1u);
        (void)rreg(ninpia::regs::kDcnVmFaultCntl);
        wreg(ninpia::regs::kDcnVmFaultCntl, 0u);
    } else {
        fZcHwPixFmt = 0u;
    }
    fZcActive = false;
    __atomic_store_n(&fZcLastVa, 0ull, __ATOMIC_RELEASE);
    fZcLastPitch = 0u;
}

bool NinpiaAMDFramebuffer::waitZcBaseReadyLocked() const {
    if (!fMmio) return false;
    for (int i = 0; i < 4000; i++) {
        const uint32_t v = rreg(ninpia::regs::kDcnVmCtx15BaseLo);
        if (v == 0xFFFFFFFFu)
            return false;
        if ((v & 1u) != 0u)
            return true;
        IODelay(5);
    }
    return false;
}

uint64_t *NinpiaAMDFramebuffer::zcPtBaseVirtLocked(bool *usingBar0Out) const {
    if (gZcPtMap) {
        if (usingBar0Out) *usingBar0Out = false;
        return reinterpret_cast<uint64_t *>(gZcPtMap->getVirtualAddress());
    }
    const uint64_t ptBytes = ninpia::display::kZcSlotPages * ninpia::display::kZcTotalSlots * sizeof(uint64_t);
    if (fFbMap && ninpia::regs::kVramDcnZcPtOff + ptBytes <= fFbMap->getLength()) {
        if (usingBar0Out) *usingBar0Out = true;
        return reinterpret_cast<uint64_t *>(fFbMap->getVirtualAddress() + ninpia::regs::kVramDcnZcPtOff);
    }
    return nullptr;
}

void NinpiaAMDFramebuffer::flushZcPteWritesLocked(bool usingBar0) const {
    __asm__ __volatile__("sfence" ::: "memory");
    if (usingBar0 && fMmio && mmioSafe()) {
        wreg(ninpia::regs::kNbioHdpMemCoherencyFlush, 0u);
        (void)rreg(ninpia::regs::kNbioHdpMemCoherencyFlush);
    }
}

void NinpiaAMDFramebuffer::releaseZcSlotsLocked(bool wipePtes, IOMemoryDescriptor **outDeferredMds) {
    if (wipePtes && fFbPhys != 0ull) {
        if (gZcVmLock) IOLockLock(gZcVmLock);
        bool usingBar0 = false;
        if (uint64_t *ptes = zcPtBaseVirtLocked(&usingBar0)) {
            const uint64_t safePte = (fFbPhys & 0x0000FFFFFFFFF000ull) | ninpia::display::kZcPteVramFlags;
            bool anyWiped = false;
            for (uint32_t s = 0; s < ninpia::display::kZcMaxSlots; s++) {
                uint64_t dirty = fZcSlots[s].dirtyPages;
                if (dirty == 0ull)
                    continue;
                if (dirty > ninpia::display::kZcSlotPages)
                    dirty = ninpia::display::kZcSlotPages;
                const uint64_t slotBase =
                    (static_cast<uint64_t>(fHead) * ninpia::display::kZcMaxSlots + s) *
                    ninpia::display::kZcSlotPages;
                for (uint64_t i = 0; i < dirty; i++)
                    __builtin_nontemporal_store(safePte, &ptes[slotBase + i]);
                anyWiped = true;
            }
            if (anyWiped) {
                flushZcPteWritesLocked(usingBar0);
                if (fMmio && gZcVmReady && pipeLiveForHw() &&
                    (rreg(ninpia::regs::kDcnVmCtx15BaseLo) & 1u) != 0u) {
                    const uint64_t ptBasePde =
                        ((fFbPhys + ninpia::regs::kVramDcnZcPtOff) & 0x0000FFFFFFFFF000ull) | 1ull;
                    wreg(ninpia::regs::kDcnVmCtx15BaseHi, static_cast<uint32_t>(ptBasePde >> 32));
                    wreg(ninpia::regs::kDcnVmCtx15BaseLo, static_cast<uint32_t>(ptBasePde & 0xFFFFFFFFull));
                    (void)waitZcBaseReadyLocked();
                }
            }
        }
        if (gZcVmLock) IOLockUnlock(gZcVmLock);
    }
    for (uint32_t i = 0; i < ninpia::display::kZcMaxSlots; i++) {
        if (fZcSlotMd[i]) {
            if (outDeferredMds) {
                outDeferredMds[i] = fZcSlotMd[i];
            } else {
                fZcSlotMd[i]->complete(kIODirectionOut);
                fZcSlotMd[i]->release();
            }
            fZcSlotMd[i] = nullptr;
        }
        fZcSlots[i] = {};
    }
    __atomic_store_n(&fZcLastVa, 0ull, __ATOMIC_RELEASE);
    fZcLastPitch = 0u;
}

void NinpiaAMDFramebuffer::returnToHomeLinear() {
    if (!fLock) return;
    IOMemoryDescriptor *deferredMds[ninpia::display::kZcMaxSlots]{};
    IOLockLock(fLock);
    returnToHomeLocked();
    releaseZcSlotsLocked(gZcVmReady, deferredMds);
    fZcPowerDirty = true;
    fZcVmReady = false;
    if (gZcVmLock) {
        IOLockLock(gZcVmLock);
        gZcHeadCleanMask &= ~(1u << fHead);
        if (fHead == 0u) {
            gZcPowerDirty = true;
            gZcVmReady = false;
            gZcHeadCleanMask = 0u;
        }
        IOLockUnlock(gZcVmLock);
    }
    IOLockUnlock(fLock);
    /* Complete & release up to 5 x ~21 MiB pinned IOSurfaces OUTSIDE fLock so concurrent
     * flips / VBL handlers never block on XNU VM unwiring (eliminates ~100 ms lock tail). */
    for (uint32_t i = 0; i < ninpia::display::kZcMaxSlots; i++) {
        if (deferredMds[i]) {
            deferredMds[i]->complete(kIODirectionOut);
            deferredMds[i]->release();
        }
    }
}

/* Pure-GPR x86_64 64-byte Write-Combining streaming copy (zero FPU/XMM registers touched).
 * Avoids XNU's `rep movsb` memcpy which serializes to 1-byte PCIe transactions on AMD Zen 4 WC BAR0. */
static inline void wcStreamCopy(void *dstPtr, const void *srcPtr, size_t bytes) {
    uint8_t *d = static_cast<uint8_t *>(dstPtr);
    const uint8_t *s = static_cast<const uint8_t *>(srcPtr);
    while (bytes >= 8u && (reinterpret_cast<uintptr_t>(d) & 7u) != 0u) {
        *d++ = *s++;
        bytes--;
    }
    while (bytes >= 64u) {
        uint64_t r0, r1, r2, r3, r4, r5, r6, r7;
        memcpy(&r0, s +  0, 8);
        memcpy(&r1, s +  8, 8);
        memcpy(&r2, s + 16, 8);
        memcpy(&r3, s + 24, 8);
        memcpy(&r4, s + 32, 8);
        memcpy(&r5, s + 40, 8);
        memcpy(&r6, s + 48, 8);
        memcpy(&r7, s + 56, 8);
        __asm__ __volatile__(
            "movntiq %[r0],  0(%[d])\n\t"
            "movntiq %[r1],  8(%[d])\n\t"
            "movntiq %[r2], 16(%[d])\n\t"
            "movntiq %[r3], 24(%[d])\n\t"
            "movntiq %[r4], 32(%[d])\n\t"
            "movntiq %[r5], 40(%[d])\n\t"
            "movntiq %[r6], 48(%[d])\n\t"
            "movntiq %[r7], 56(%[d])\n\t"
            :
            : [d] "r"(d), [r0] "r"(r0), [r1] "r"(r1), [r2] "r"(r2), [r3] "r"(r3),
              [r4] "r"(r4), [r5] "r"(r5), [r6] "r"(r6), [r7] "r"(r7)
            : "memory");
        d += 64u;
        s += 64u;
        bytes -= 64u;
    }
    while (bytes >= 8u) {
        uint64_t r0;
        memcpy(&r0, s, 8);
        __asm__ __volatile__("movntiq %[r0], (%[d])" :: [d] "r"(d), [r0] "r"(r0) : "memory");
        d += 8u;
        s += 8u;
        bytes -= 8u;
    }
    while (bytes > 0u) {
        *d++ = *s++;
        bytes--;
    }
}

/* Pure-GPR 10-bit 'l10r' (ARGB2101010) -> 8-bit XRGB8888 streaming WC copy (zero FPU/XMM) */
static inline void wcStreamCopyL10r(void *dstPtr, const void *srcPtr, size_t pixels) {
    uint8_t *d = static_cast<uint8_t *>(dstPtr);
    const uint8_t *s = static_cast<const uint8_t *>(srcPtr);
    while (pixels >= 16u && (reinterpret_cast<uintptr_t>(d) & 7u) == 0u) {
        uint64_t r0, r1, r2, r3, r4, r5, r6, r7;
        memcpy(&r0, s +  0, 8); r0 = ninpia::display::narrowL10rPair(r0);
        memcpy(&r1, s +  8, 8); r1 = ninpia::display::narrowL10rPair(r1);
        memcpy(&r2, s + 16, 8); r2 = ninpia::display::narrowL10rPair(r2);
        memcpy(&r3, s + 24, 8); r3 = ninpia::display::narrowL10rPair(r3);
        memcpy(&r4, s + 32, 8); r4 = ninpia::display::narrowL10rPair(r4);
        memcpy(&r5, s + 40, 8); r5 = ninpia::display::narrowL10rPair(r5);
        memcpy(&r6, s + 48, 8); r6 = ninpia::display::narrowL10rPair(r6);
        memcpy(&r7, s + 56, 8); r7 = ninpia::display::narrowL10rPair(r7);
        __asm__ __volatile__(
            "movntiq %[r0],  0(%[d])\n\t"
            "movntiq %[r1],  8(%[d])\n\t"
            "movntiq %[r2], 16(%[d])\n\t"
            "movntiq %[r3], 24(%[d])\n\t"
            "movntiq %[r4], 32(%[d])\n\t"
            "movntiq %[r5], 40(%[d])\n\t"
            "movntiq %[r6], 48(%[d])\n\t"
            "movntiq %[r7], 56(%[d])\n\t"
            :
            : [d] "r"(d), [r0] "r"(r0), [r1] "r"(r1), [r2] "r"(r2), [r3] "r"(r3),
              [r4] "r"(r4), [r5] "r"(r5), [r6] "r"(r6), [r7] "r"(r7)
            : "memory");
        d += 64u;
        s += 64u;
        pixels -= 16u;
    }
    while (pixels >= 2u && (reinterpret_cast<uintptr_t>(d) & 7u) == 0u) {
        uint64_t r0;
        memcpy(&r0, s, 8);
        r0 = ninpia::display::narrowL10rPair(r0);
        __asm__ __volatile__("movntiq %[r0], (%[d])" :: [d] "r"(d), [r0] "r"(r0) : "memory");
        d += 8u;
        s += 8u;
        pixels -= 2u;
    }
    while (pixels > 0u) {
        uint32_t v;
        memcpy(&v, s, 4);
        const uint32_t px = ninpia::display::narrowL10rPixel(v);
        memcpy(d, &px, 4);
        d += 4u;
        s += 4u;
        pixels--;
    }
}

bool NinpiaAMDFramebuffer::ensureZcVmReadyLocked() {
    if (fHead >= kMaxHeads || !fMmio || fFbPhys == 0ull || !pipeLiveForHw()) return false;
    const uint64_t totalPages = ninpia::display::kZcSlotPages * ninpia::display::kZcTotalSlots;
    const uint64_t ptBytes = totalPages * sizeof(uint64_t);
    const uint32_t stride = fHead * ninpia::regs::kDcnHubpStride;

    if (gZcVmLock) IOLockLock(gZcVmLock);
    /* Map shared 20-slot (1600 KiB) flat 4 KiB page table directly in UMA DRAM with WC cache */
    if (!gZcPtMap) {
        if (IODeviceMemory *dm = IODeviceMemory::withRange(fFbPhys + ninpia::regs::kVramDcnZcPtOff, ptBytes)) {
            gZcPtMap = dm->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
            dm->release();
        }
    }
    bool usingBar0 = false;
    uint64_t *ptes = zcPtBaseVirtLocked(&usingBar0);
    if (!ptes) {
        if (gZcVmLock) IOLockUnlock(gZcVmLock);
        return false;
    }

    const uint64_t ptBasePde = ((fFbPhys + ninpia::regs::kVramDcnZcPtOff) & 0x0000FFFFFFFFF000ull) | 1ull;
    const uint64_t startPage = ninpia::display::kZcVaBase >> 12;
    const uint64_t endPage   = (ninpia::display::kZcVaBase + ninpia::display::kZcVaSpanBytes - 4096ull) >> 12;
    const uint32_t expBaseLo  = static_cast<uint32_t>(ptBasePde & 0xFFFFFFFFull);
    const uint32_t expStartLo = static_cast<uint32_t>(startPage & 0xFFFFFFFFull);
    const uint32_t expEndLo   = static_cast<uint32_t>(endPage & 0xFFFFFFFFull);

    const bool needGlobalReinit = ninpia::display::needsZcCtx15Reinit(
        gZcVmReady, gZcPowerDirty,
        rreg(ninpia::regs::kDcnVmCtx15BaseLo), expBaseLo,
        rreg(ninpia::regs::kDcnVmCtx15StartLo), expStartLo,
        rreg(ninpia::regs::kDcnVmCtx15EndLo), expEndLo,
        rreg(ninpia::regs::kDcnVmCtx15Cntl));
    const bool needHeadInit = needGlobalReinit ||
        ninpia::display::needsHeadZcInit(fHead, gZcHeadCleanMask, fZcGen, gZcVmGen, fZcPowerDirty);

    if (!needHeadInit) {
        if (fHead > 0u) {
            if (rreg(ninpia::regs::kDcnHubp0VmSysApLowLo + stride) == 0u) {
                wreg(ninpia::regs::kDcnHubp0VmSysApLowLo + stride, rreg(ninpia::regs::kDcnHubp0VmSysApLowLo));
                wreg(ninpia::regs::kDcnHubp0VmSysApHighLo + stride, rreg(ninpia::regs::kDcnHubp0VmSysApHighLo));
            }
        }
        /* Keep L1 TLB (0x3B03) off while still on VMID=0 (e.g. during md->prepare());
         * tryPresentSurfaceZeroCopy() arms 0x3B03=0x19 atomically under OTG lock with VMID=15. */
        if (fZcActive && rreg(ninpia::regs::kDcnHubp0MxL1TlbCntl + stride) != 0x19u)
            wreg(ninpia::regs::kDcnHubp0MxL1TlbCntl + stride, 0x19u);
        fZcPowerDirty = false;
        fZcVmReady = true;
        if (gZcVmLock) IOLockUnlock(gZcVmLock);
        return true;
    }

    /* CRITICAL: NEVER wipe live VMID15 PTEs or unwire pinned IOSurface pages while this head's
     * HUBP is actively scanning VMID=15! Release gZcVmLock (preserving fLock), cleanly latch HUBP
     * onto VMID=0 home linear VRAM first (waits for EARLIEST_INUSE != 15), then re-acquire. */
    if (fZcActive || isHubpOnVmid15Locked()) {
        if (gZcVmLock) IOLockUnlock(gZcVmLock);
        returnToHomeLocked();
        if (!pipeLiveForHw())
            return false;
        if (gZcVmLock) IOLockLock(gZcVmLock);
        ptes = zcPtBaseVirtLocked(&usingBar0);
        if (!ptes) {
            if (gZcVmLock) IOLockUnlock(gZcVmLock);
            return false;
        }
    }

    /* Detach stale slot descriptors (complete/release AFTER gZcVmLock unlock to avoid stalling
     * sibling external heads on XNU VM unwiring) before filling this head's 5-slot PT slice. */
    IOMemoryDescriptor *deferredMds[ninpia::display::kZcMaxSlots]{};
    for (uint32_t i = 0; i < ninpia::display::kZcMaxSlots; i++) {
        deferredMds[i] = fZcSlotMd[i];
        fZcSlotMd[i] = nullptr;
        fZcSlots[i] = {};
    }

    /* Pre-fill ONLY this head's 5x40 MiB slice (51,200 PTEs = 400 KiB, ~4x faster than wiping all 20 slots!) */
    const uint64_t headBase = static_cast<uint64_t>(fHead) * ninpia::display::kZcMaxSlots * ninpia::display::kZcSlotPages;
    const uint64_t headPages = ninpia::display::kZcMaxSlots * ninpia::display::kZcSlotPages;
    const uint64_t safePte = (fFbPhys & 0x0000FFFFFFFFF000ull) | ninpia::display::kZcPteVramFlags;
    for (uint64_t i = 0; i < headPages; i++)
        __builtin_nontemporal_store(safePte, &ptes[headBase + i]);
    flushZcPteWritesLocked(usingBar0);

    const bool doGlobalReinit = ninpia::display::needsZcCtx15Reinit(
        gZcVmReady, gZcPowerDirty,
        rreg(ninpia::regs::kDcnVmCtx15BaseLo), expBaseLo,
        rreg(ninpia::regs::kDcnVmCtx15StartLo), expStartLo,
        rreg(ninpia::regs::kDcnVmCtx15EndLo), expEndLo,
        rreg(ninpia::regs::kDcnVmCtx15Cntl));
    if (doGlobalReinit) {
        gZcVmGen++;
        gZcHeadCleanMask = 0u;
        /* Program DCN_VM_CONTEXT15 flat 1-level 4 KiB page table (MIT dcn20_vmid_setup order) */
        wreg(ninpia::regs::kDcnVmFaultCntl, 1u);
        wreg(ninpia::regs::kDcnVmFaultCntl, 0u);
        wreg(ninpia::regs::kDcnVmCtx15StartHi, static_cast<uint32_t>((startPage >> 32) & 0xFu));
        wreg(ninpia::regs::kDcnVmCtx15StartLo, expStartLo);
        wreg(ninpia::regs::kDcnVmCtx15EndHi,   static_cast<uint32_t>((endPage >> 32) & 0xFu));
        wreg(ninpia::regs::kDcnVmCtx15EndLo,   expEndLo);
        wreg(ninpia::regs::kDcnVmCtx15Cntl,    0u); /* DEPTH=0 (1-level flat 4K), BLOCK_SIZE=0 */
        wreg(ninpia::regs::kDcnVmCtx15BaseHi,  static_cast<uint32_t>(ptBasePde >> 32));
        wreg(ninpia::regs::kDcnVmCtx15BaseLo,  expBaseLo);
    } else {
        /* Per-head slice refresh: invalidate DCN VMID15 TLB so stale sibling/pre-sleep entries are purged */
        wreg(ninpia::regs::kDcnVmCtx15BaseHi,  static_cast<uint32_t>(ptBasePde >> 32));
        wreg(ninpia::regs::kDcnVmCtx15BaseLo,  expBaseLo);
    }

    if (!waitZcBaseReadyLocked()) {
        if (doGlobalReinit) {
            wreg(ninpia::regs::kDcnVmCtx15BaseHi, 0u);
            wreg(ninpia::regs::kDcnVmCtx15BaseLo, 0u);
            gZcVmReady = false;
        }
        fZcVmReady = false;
        if (gZcVmLock) IOLockUnlock(gZcVmLock);
        for (uint32_t i = 0; i < ninpia::display::kZcMaxSlots; i++) {
            if (deferredMds[i]) {
                deferredMds[i]->complete(kIODirectionOut);
                deferredMds[i]->release();
            }
        }
        IOLog("NinpiaDisplay: DCN VMID15 setup timed out waiting for BASE_LO bit 0\n");
        return false;
    }

    if (fHead > 0u && rreg(ninpia::regs::kDcnHubp0VmSysApLowLo + stride) == 0u) {
        wreg(ninpia::regs::kDcnHubp0VmSysApLowLo + stride, rreg(ninpia::regs::kDcnHubp0VmSysApLowLo));
        wreg(ninpia::regs::kDcnHubp0VmSysApHighLo + stride, rreg(ninpia::regs::kDcnHubp0VmSysApHighLo));
    }
    /* Do NOT arm 0x3B03=0x19 here while HUBP is still scanning VMID=0 (md->prepare() may
     * run next); tryPresentSurfaceZeroCopy() arms 0x3B03=0x19 atomically with VMID=15. */

    gZcPowerDirty = false;
    gZcVmReady = true;
    gZcHeadCleanMask |= (1u << fHead);
    fZcGen = gZcVmGen;
    fZcPowerDirty = false;
    fZcVmReady = true;
    fZcLastPitch = 0u;
    fZcHwPixFmt = 0u;
    if (gZcVmLock) IOLockUnlock(gZcVmLock);
    for (uint32_t i = 0; i < ninpia::display::kZcMaxSlots; i++) {
        if (deferredMds[i]) {
            deferredMds[i]->complete(kIODirectionOut);
            deferredMds[i]->release();
        }
    }
    IOLog("NinpiaDisplay: DCN VMID15 head %u armed (gen=%u pt=0x%llx, direct_uma=%d, va=0x%llx)\n",
          fHead, fZcGen, static_cast<unsigned long long>(fFbPhys + ninpia::regs::kVramDcnZcPtOff),
          usingBar0 ? 0 : 1, static_cast<unsigned long long>(ninpia::display::zcHeadSlotVa(fHead, 0u)));
    return true;
}

bool NinpiaAMDFramebuffer::isSurfaceZcEligible(IOMemoryDescriptor *md, uint32_t srcW, uint32_t srcH,
                                               uint32_t srcStrideBytes) const {
    if (fHead >= kMaxHeads || !__atomic_load_n(&gFbZeroCopy, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gFbZcFaults, __ATOMIC_ACQUIRE) != 0 || !md || !fMmio || !fLock)
        return false;
    if (fStopping || fDarkPower || !fOnline || isModeSwitching() || !pipeLiveForHw())
        return false;
    return ninpia::display::isZcSurfaceEligible(srcW, srcH, srcStrideBytes, md->getLength(),
                                                fWidth, fHeight);
}

uint64_t NinpiaAMDFramebuffer::frameAbsTicks() const {
    uint64_t abs = 0;
    const uint64_t ns = (fHead == 0 && gFbDrr && fDrrPlanValid && fDrrPlan.effFrameNs)
                            ? fDrrPlan.effFrameNs
                            : fFrameNs;
    nanoseconds_to_absolutetime(ns ? ns : 16666667ull, &abs);
    return abs;
}

uint64_t NinpiaAMDFramebuffer::vblSeqForHead(uint32_t idx) {
    if (idx >= kMaxHeads) return 0ull;
    return static_cast<uint64_t>(__atomic_load_n(&gVblSeq[idx], __ATOMIC_ACQUIRE));
}

bool NinpiaAMDFramebuffer::isAsyncFlipEnabled() {
    return __atomic_load_n(&gFbAsyncFlip, __ATOMIC_RELAXED) != 0;
}

bool NinpiaAMDFramebuffer::isZeroCopyEnabled() {
    return __atomic_load_n(&gFbZeroCopy, __ATOMIC_RELAXED) != 0 &&
           __atomic_load_n(&gFbZcFaults, __ATOMIC_RELAXED) == 0;
}

bool NinpiaAMDFramebuffer::isWakeCurtainActive() {
    return ninpia::display::wakeCurtainBlocksScanout(__atomic_load_n(&gFbWakeCurtain, __ATOMIC_ACQUIRE));
}

bool NinpiaAMDFramebuffer::tryPresentSurfaceZeroCopy(IOMemoryDescriptor *md, uint32_t surfaceId,
                                                     uint32_t srcW, uint32_t srcH,
                                                     uint32_t srcStrideBytes, uint32_t pixelFormat) {
    if (fHead >= kMaxHeads || !__atomic_load_n(&gFbZeroCopy, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gFbZcFaults, __ATOMIC_ACQUIRE) != 0 || !md || !fMmio || !fLock)
        return false;
    if (fStopping || fDarkPower || !fOnline || isModeSwitching() || !pipeLiveForHw())
        return false;
    const bool allow10 = (__atomic_load_n(&gFbZc10Bit, __ATOMIC_RELAXED) != 0);
    const uint32_t hwPixFmt = ninpia::display::dcnHwPixelFormatForIosurface(pixelFormat, allow10);
    if (hwPixFmt == 0u)
        return false;
    const uint32_t capturedEpoch = __atomic_load_n(&fModeEpoch, __ATOMIC_ACQUIRE);
    const uint64_t allocBytes = md->getLength();
    if (!ninpia::display::isZcSurfaceEligible(srcW, srcH, srcStrideBytes, allocBytes,
                                              fWidth, fHeight)) {
        return false;
    }
    const uint64_t needBytes = (static_cast<uint64_t>(srcH) * srcStrideBytes + 4095ull) & ~4095ull;
    const uint64_t numPages = needBytes >> 12;
    if (numPages == 0ull || numPages > ninpia::display::kZcSlotPages)
        return false;

    const uint64_t t0 = mach_absolute_time();
    IOLockLock(fLock);
    if (!__atomic_load_n(&gFbZeroCopy, __ATOMIC_ACQUIRE) ||
        !ninpia::display::canCommitZcAfterPrepare(
            isModeSwitching(), capturedEpoch, __atomic_load_n(&fModeEpoch, __ATOMIC_ACQUIRE),
            srcW, srcH, srcStrideBytes, allocBytes, fWidth, fHeight) ||
        !pipeLiveForHw() || !ensureZcVmReadyLocked() || checkZcFaultLocked()) {
        IOLockUnlock(fLock);
        return false;
    }

    const uint32_t stride = fHead * ninpia::regs::kDcnHubpStride;
    const uint32_t globalSlotBase = fHead * ninpia::display::kZcMaxSlots;
    uint32_t inuseLo = rreg(ninpia::regs::kDcnHubp0EarliestInuseLo + stride);
    uint32_t inuseHi = rreg(ninpia::regs::kDcnHubp0EarliestInuseHi + stride);
    uint64_t inuseVa = ninpia::display::decodeEarliestInuseVa(inuseLo, inuseHi);

    auto pick = ninpia::display::pickZcSlot(
        fZcSlots, ninpia::display::kZcMaxSlots,
        reinterpret_cast<uintptr_t>(md), surfaceId,
        srcW, srcH, srcStrideBytes, numPages, inuseVa, fZcLastVa, globalSlotBase);
    if (pick.slot < 0) {
        IOLockUnlock(fLock);
        return false;
    }

    uint32_t slotIdx = static_cast<uint32_t>(pick.slot);
    uint32_t globalSlot = globalSlotBase + slotIdx;
    if (pick.hit) {
        fZcHits++;
    } else {
        /* Prepare (wire) the IOSurface pages OUTSIDE fLock so 120 Hz VBL delivery is never stalled */
        IOLockUnlock(fLock);
        md->retain();
        if (md->prepare(kIODirectionOut) != kIOReturnSuccess) {
            md->release();
            return false;
        }
        IOLockLock(fLock);
        if (fStopping || fDarkPower || !fOnline ||
            !__atomic_load_n(&gFbZeroCopy, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&gFbZcFaults, __ATOMIC_ACQUIRE) != 0 ||
            !ninpia::display::canCommitZcAfterPrepare(
                isModeSwitching(), capturedEpoch, __atomic_load_n(&fModeEpoch, __ATOMIC_ACQUIRE),
                srcW, srcH, srcStrideBytes, allocBytes, fWidth, fHeight) ||
            !pipeLiveForHw() || !ensureZcVmReadyLocked() || checkZcFaultLocked()) {
            IOLockUnlock(fLock);
            md->complete(kIODirectionOut);
            md->release();
            return false;
        }
        inuseLo = rreg(ninpia::regs::kDcnHubp0EarliestInuseLo + stride);
        inuseHi = rreg(ninpia::regs::kDcnHubp0EarliestInuseHi + stride);
        inuseVa = ninpia::display::decodeEarliestInuseVa(inuseLo, inuseHi);
        pick = ninpia::display::pickZcSlot(
            fZcSlots, ninpia::display::kZcMaxSlots,
            reinterpret_cast<uintptr_t>(md), surfaceId,
            srcW, srcH, srcStrideBytes, numPages, inuseVa, fZcLastVa, globalSlotBase);
        if (pick.slot < 0) {
            IOLockUnlock(fLock);
            md->complete(kIODirectionOut);
            md->release();
            return false;
        }
        slotIdx = static_cast<uint32_t>(pick.slot);
        globalSlot = globalSlotBase + slotIdx;
        if (pick.hit) {
            fZcHits++;
            /* Another thread installed this descriptor while unlocked; drop our extra prepare/retain */
            md->complete(kIODirectionOut);
            md->release();
        } else {
            if (gZcVmLock) IOLockLock(gZcVmLock);
            bool usingBar0 = false;
            uint64_t *ptBaseAll = zcPtBaseVirtLocked(&usingBar0);
            if (!ptBaseAll) {
                if (gZcVmLock) IOLockUnlock(gZcVmLock);
                IOLockUnlock(fLock);
                md->complete(kIODirectionOut);
                md->release();
                return false;
            }

            uint64_t *ptes = ptBaseAll + static_cast<uint64_t>(globalSlot) * ninpia::display::kZcSlotPages;
            const uint64_t safePte = (fFbPhys & 0x0000FFFFFFFFF000ull) | ninpia::display::kZcPteVramFlags;
            const uint64_t ptBasePde =
                ((fFbPhys + ninpia::regs::kVramDcnZcPtOff) & 0x0000FFFFFFFFF000ull) | 1ull;

            IOByteCount off = 0;
            uint64_t pageIdx = 0ull;
            bool walkOk = true;
            while (pageIdx < numPages) {
                IOByteCount segLen = 0;
                const addr64_t pa = md->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
                if (pa == 0ull || (pa & 0xFFFull) != 0ull || segLen < 4096u ||
                    (segLen & 0xFFFull) != 0u || pa >= (1ull << 48)) {
                    walkOk = false;
                    break;
                }
                const uint64_t segPages = static_cast<uint64_t>(segLen) >> 12;
                for (uint64_t k = 0; k < segPages && pageIdx < numPages; k++, pageIdx++) {
                    const uint64_t pte = ((pa + (k << 12)) & 0x0000FFFFFFFFF000ull) | ninpia::display::kZcPteSysFlags;
                    __builtin_nontemporal_store(pte, &ptes[pageIdx]);
                }
                off += segLen;
            }

            auto rollbackSlot = [&](uint64_t writtenPages, bool waitLatch) {
                uint64_t wipeEnd = writtenPages;
                if (fZcSlots[slotIdx].dirtyPages > wipeEnd) wipeEnd = fZcSlots[slotIdx].dirtyPages;
                if (wipeEnd > ninpia::display::kZcSlotPages) wipeEnd = ninpia::display::kZcSlotPages;
                for (uint64_t wi = 0; wi < wipeEnd; wi++)
                    __builtin_nontemporal_store(safePte, &ptes[wi]);
                flushZcPteWritesLocked(usingBar0);
                if (pipeLiveForHw()) {
                    wreg(ninpia::regs::kDcnVmCtx15BaseHi, static_cast<uint32_t>(ptBasePde >> 32));
                    wreg(ninpia::regs::kDcnVmCtx15BaseLo, static_cast<uint32_t>(ptBasePde & 0xFFFFFFFFull));
                    if (waitLatch) (void)waitZcBaseReadyLocked();
                }
                if (fZcSlotMd[slotIdx]) {
                    fZcSlotMd[slotIdx]->complete(kIODirectionOut);
                    fZcSlotMd[slotIdx]->release();
                    fZcSlotMd[slotIdx] = nullptr;
                }
                fZcSlots[slotIdx] = {};
            };

            if (!walkOk) {
                rollbackSlot(pageIdx, true);
                if (gZcVmLock) IOLockUnlock(gZcVmLock);
                IOLockUnlock(fLock);
                md->complete(kIODirectionOut);
                md->release();
                return false;
            }

            const uint64_t clearEnd = (fZcSlots[slotIdx].dirtyPages < ninpia::display::kZcSlotPages)
                                          ? fZcSlots[slotIdx].dirtyPages
                                          : ninpia::display::kZcSlotPages;
            for (; pageIdx < clearEnd; pageIdx++)
                __builtin_nontemporal_store(safePte, &ptes[pageIdx]);
            flushZcPteWritesLocked(usingBar0);

            /* UNCONDITIONALLY invalidate DCN VMID15 TLB on EVERY miss */
            wreg(ninpia::regs::kDcnVmCtx15BaseHi, static_cast<uint32_t>(ptBasePde >> 32));
            wreg(ninpia::regs::kDcnVmCtx15BaseLo, static_cast<uint32_t>(ptBasePde & 0xFFFFFFFFull));
            if (!waitZcBaseReadyLocked()) {
                rollbackSlot(numPages, false);
                if (gZcVmLock) IOLockUnlock(gZcVmLock);
                IOLockUnlock(fLock);
                md->complete(kIODirectionOut);
                md->release();
                return false;
            }
            if (gZcVmLock) IOLockUnlock(gZcVmLock);

            if (fZcSlotMd[slotIdx]) {
                fZcSlotMd[slotIdx]->complete(kIODirectionOut);
                fZcSlotMd[slotIdx]->release();
            }
            fZcSlotMd[slotIdx] = md;
            fZcSlots[slotIdx] = {
                reinterpret_cast<uintptr_t>(md), surfaceId, srcW, srcH, srcStrideBytes,
                numPages, numPages, 0ull, true
            };
            fZcMisses++;
        }
    }

    fZcSlots[slotIdx].lastUseTick = ++fZcTick;
    const uint64_t scanVa = ninpia::display::zcSlotVa(globalSlot);
    const uint32_t pitchReg = (srcStrideBytes / 4u) - 1u;
    const uint32_t preFlipFc = rreg(ninpia::regs::kDcnOtg0StatusFrameCount + fHead * ninpia::regs::kDcnOtgStride);
    /* Mandatory synchronous PSR1 exit BEFORE touching HUBP/OTG0 for a new scanout flip */
    if (fHead == 0u && __atomic_load_n(&fPsrActive, __ATOMIC_ACQUIRE))
        exitPsr1SyncLocked();
    if (fHead == 0u && fScaleActive && fScaleHwDirty)
        ensureScaledHwLocked(false);
    /* On a VMID 0 -> 15 crossing (boot, post-mode-switch, post-wake, or after linear fallback),
     * wait for any in-flight VMID=0 linear flip (SURFACE_FLIP_PENDING) to finish latching so
     * hardware never pairs VMID=15 with a pending VRAM_MC (0x80_0000_0000 -> FAULT 0x0_08000000)! */
    if (!fZcActive)
        waitFlipPendingClearLocked(25u);
    /* Atomically latch pixel format + VMID=15 + scanVa under verified OTG_MASTER_UPDATE_LOCK.
     * If OTG lock acquisition fails, abort and fall back to WC linear rather than tearing VMID! */
    if (!otgLockLocked()) {
        otgUnlockLocked();
        IOLockUnlock(fLock);
        return false;
    }
    setZcHwPixFmtLocked(hwPixFmt);
    ensureVsyncFlipCtrlLocked();
    if (pitchReg != fZcLastPitch) {
        wreg(ninpia::regs::kDcnHubp0Pitch + stride, pitchReg);
        fZcLastPitch = pitchReg;
    }
    if (!fZcActive || rreg(ninpia::regs::kDcnHubp0MxL1TlbCntl + stride) != 0x19u)
        wreg(ninpia::regs::kDcnHubp0MxL1TlbCntl + stride, 0x19u);
    wreg(ninpia::regs::kDcnHubp0VmidSettings0 + stride, 15u);
    wreg(ninpia::regs::kDcnHubp0PriAddrHi + stride, static_cast<uint32_t>((scanVa >> 32) & 0xFFFFu));
    wreg(ninpia::regs::kDcnHubp0PriAddrLo + stride, static_cast<uint32_t>(scanVa & 0xFFFFFFFFull));
    otgUnlockLocked();
    fZcActive = true;
    __atomic_store_n(&fZcLastVa, scanVa, __ATOMIC_RELEASE);
    fZcFlips++;
    if (hwPixFmt == ninpia::display::kDcnSurfPixFmtArgb2101010)
        fZc10BitFlips++;
    const bool faulted = checkZcFaultLocked();
    IOLockUnlock(fLock);

    if (faulted)
        return false;

    uint64_t dtNs = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &dtNs);
    const uint32_t us = static_cast<uint32_t>(dtNs / 1000ull);
    fLastBlitUs = us;
    if (us > fMaxBlitUs) fMaxBlitUs = us;
    if (fHead == 0 && __atomic_load_n(&fPendingReveal, __ATOMIC_ACQUIRE)) {
        /* Wait for hardware VBLANK to actually latch scanVa into EARLIEST_INUSE before
         * asserting BLON=1 on non-S0i3 display wakes (bounded to 25 ms off-VBL). */
        for (int w = 0; w < 25 && !isHwFlipLatched(scanVa, preFlipFc); w++)
            IOSleep(1);
        completeWakeReveal(false);
    }
    notifyFlipActivity();
    return true;
}

bool NinpiaAMDFramebuffer::presentBacking(const void *srcPixels, uint32_t srcW, uint32_t srcH,
                                       uint32_t srcStrideBytes, uint64_t gpuScanoutAddr, bool isL10r) {
    if (fStopping || fDarkPower || !fOnline || isModeSwitching())
        return false;
    /* Block CPU blits during Full curtain (1); allow BLON-only curtain (2) so even non-ZC mode
     * renders Frame #1/#2 silently onto VRAM+0x0 before edpbl asserts BLON=1! */
    if (fHead == 0u && ninpia::display::wakeCurtainBlocksScanout(__atomic_load_n(&gFbWakeCurtain, __ATOMIC_ACQUIRE)))
        return false;
    if (fHead == 0u && __atomic_load_n(&fPsrActive, __ATOMIC_ACQUIRE) && fLock) {
        IOLockLock(fLock);
        exitPsr1SyncLocked();
        IOLockUnlock(fLock);
    }
    notifyFlipActivity();

    /* Path 1: Explicit GPU scanout address flip (if caller already mapped VMID15 VA) */
    if (!isL10r && __atomic_load_n(&gFbZeroCopy, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&gFbZcFaults, __ATOMIC_ACQUIRE) == 0 &&
        gpuScanoutAddr != 0 && pipeLiveForHw() && fLock) {
        const uint32_t stride = fHead * ninpia::regs::kDcnHubpStride;
        IOLockLock(fLock);
        if (pipeLiveForHw()) {
            otgLockLocked();
            wreg(ninpia::regs::kDcnHubp0PriAddrHi + stride, static_cast<uint32_t>((gpuScanoutAddr >> 32) & 0xFFFFu));
            wreg(ninpia::regs::kDcnHubp0PriAddrLo + stride, static_cast<uint32_t>(gpuScanoutAddr & 0xFFFFFFFFull));
            otgUnlockLocked();
            fZcFlips++;
        }
        IOLockUnlock(fLock);
        if (fHead == 0 && __atomic_load_n(&fPendingReveal, __ATOMIC_ACQUIRE))
            completeWakeReveal(false);
        return true;
    }

    /* Path 2: Write-Combined linear BAR0 / DSCL0 scaled UMA framebuffer blit (~0.8 ms on WC).
     * Always honor active DSCL0 scaled geometry on Head 0 and 64-pixel aligned hardware pitch! */
    if (!srcPixels || srcW == 0 || srcH == 0)
        return false;
    const bool useScaledLinear = (fHead == 0u && fScaleActive && fScaleFbMap != nullptr);
    IOMemoryMap *targetMap = useScaledLinear ? fScaleFbMap : fFbMap;
    if (!targetMap)
        return false;
    const uint64_t vramOff = useScaledLinear ? 0ull : headVramOffset();
    const uint32_t dstW = useScaledLinear ? fWidth : fPanelWidth;
    const uint32_t dstH = useScaledLinear ? fHeight : fPanelHeight;
    const uint32_t copyRowBytes = dstW * 4u;
    const uint32_t dstStride = useScaledLinear
                                   ? ((fRowBytes >= copyRowBytes) ? fRowBytes : copyRowBytes)
                                   : ((fHwPitchBytes >= copyRowBytes) ? fHwPitchBytes : copyRowBytes);
    if (vramOff + static_cast<uint64_t>(dstH) * dstStride > targetMap->getLength())
        return false;

    const uint64_t t0 = mach_absolute_time();
    uint8_t *dst = reinterpret_cast<uint8_t *>(targetMap->getVirtualAddress() + vramOff);
    const uint8_t *src = static_cast<const uint8_t *>(srcPixels);
    if (srcW == dstW && srcH == dstH) {
        if (isL10r) {
            if (srcStrideBytes == dstStride && dstStride == copyRowBytes) {
                wcStreamCopyL10r(dst, src, static_cast<size_t>(dstH) * dstW);
            } else {
                for (uint32_t y = 0; y < dstH; y++)
                    wcStreamCopyL10r(dst + static_cast<size_t>(y) * dstStride,
                                     src + static_cast<size_t>(y) * srcStrideBytes, dstW);
            }
        } else if (srcStrideBytes == dstStride && dstStride == copyRowBytes) {
            wcStreamCopy(dst, src, static_cast<size_t>(dstH) * dstStride);
        } else {
            for (uint32_t y = 0; y < dstH; y++)
                wcStreamCopy(dst + static_cast<size_t>(y) * dstStride,
                             src + static_cast<size_t>(y) * srcStrideBytes, copyRowBytes);
        }
    } else if (fScaleRowBuf && dstW <= 4096u && fLock) {
        /* Smooth pure-GPR 8-bit fixed-point bilinear scaler in cached RAM (zero FPU/XMM),
         * serialized on fLock to protect shared fScaleRowBuf and flushed via 64B movntiq bursts. */
        IOLockLock(fLock);
        const uint64_t stepX = (srcW > 1u && dstW > 1u)
                                   ? ((static_cast<uint64_t>(srcW - 1u) << 16) / (dstW - 1u))
                                   : 0ull;
        const uint64_t stepY = (srcH > 1u && dstH > 1u)
                                   ? ((static_cast<uint64_t>(srcH - 1u) << 16) / (dstH - 1u))
                                   : 0ull;
        uint64_t accY = 0ull;
        for (uint32_t y = 0; y < dstH; y++) {
            uint32_t sy0 = static_cast<uint32_t>(accY >> 16);
            uint32_t sy1 = (sy0 + 1u < srcH) ? (sy0 + 1u) : (srcH - 1u);
            if (sy0 >= srcH) sy0 = srcH - 1u;
            const uint32_t fy = static_cast<uint32_t>((accY >> 8) & 0xFFu);
            const uint32_t iy = 256u - fy;
            const uint32_t *r0 = reinterpret_cast<const uint32_t *>(src + static_cast<size_t>(sy0) * srcStrideBytes);
            const uint32_t *r1 = reinterpret_cast<const uint32_t *>(src + static_cast<size_t>(sy1) * srcStrideBytes);
            uint64_t accX = 0ull;
            for (uint32_t x = 0; x < dstW; x++) {
                uint32_t sx0 = static_cast<uint32_t>(accX >> 16);
                uint32_t sx1 = (sx0 + 1u < srcW) ? (sx0 + 1u) : (srcW - 1u);
                if (sx0 >= srcW) sx0 = srcW - 1u;
                const uint32_t fx = static_cast<uint32_t>((accX >> 8) & 0xFFu);
                const uint32_t ix = 256u - fx;
                const uint32_t p00 = isL10r ? ninpia::display::narrowL10rPixel(r0[sx0]) : r0[sx0];
                const uint32_t p01 = isL10r ? ninpia::display::narrowL10rPixel(r0[sx1]) : r0[sx1];
                const uint32_t p10 = isL10r ? ninpia::display::narrowL10rPixel(r1[sx0]) : r1[sx0];
                const uint32_t p11 = isL10r ? ninpia::display::narrowL10rPixel(r1[sx1]) : r1[sx1];
                const uint32_t t0rb = (((p00 & 0x00FF00FFu) * ix + (p01 & 0x00FF00FFu) * fx) >> 8) & 0x00FF00FFu;
                const uint32_t t0g  = (((p00 & 0x0000FF00u) * ix + (p01 & 0x0000FF00u) * fx) >> 8) & 0x0000FF00u;
                const uint32_t t1rb = (((p10 & 0x00FF00FFu) * ix + (p11 & 0x00FF00FFu) * fx) >> 8) & 0x00FF00FFu;
                const uint32_t t1g  = (((p10 & 0x0000FF00u) * ix + (p11 & 0x0000FF00u) * fx) >> 8) & 0x0000FF00u;
                const uint32_t rb   = ((t0rb * iy + t1rb * fy) >> 8) & 0x00FF00FFu;
                const uint32_t g    = ((t0g  * iy + t1g  * fy) >> 8) & 0x0000FF00u;
                fScaleRowBuf[x] = 0xFF000000u | rb | g;
                accX += stepX;
            }
            wcStreamCopy(dst + static_cast<size_t>(y) * dstStride, fScaleRowBuf, copyRowBytes);
            accY += stepY;
        }
        IOLockUnlock(fLock);
    } else {
        for (uint32_t y = 0; y < dstH; y++) {
            const uint32_t sy = static_cast<uint32_t>((static_cast<uint64_t>(y) * srcH) / dstH);
            const uint32_t *srow = reinterpret_cast<const uint32_t *>(src + static_cast<size_t>(sy) * srcStrideBytes);
            uint32_t *drow = reinterpret_cast<uint32_t *>(dst + static_cast<size_t>(y) * dstStride);
            for (uint32_t x = 0; x < dstW; x++) {
                const uint32_t sx = static_cast<uint32_t>((static_cast<uint64_t>(x) * srcW) / dstW);
                drow[x] = isL10r ? ninpia::display::narrowL10rPixel(srow[sx]) : srow[sx];
            }
        }
    }
    __asm__ __volatile__("sfence" ::: "memory");
    if (mmioSafe()) {
        wreg(ninpia::regs::kNbioHdpMemCoherencyFlush, 0u);
        (void)rreg(ninpia::regs::kNbioHdpMemCoherencyFlush);
    }
    if (fLock) {
        IOLockLock(fLock);
        if (fHead == 0u && fScaleActive && fScaleHwDirty)
            ensureScaledHwLocked(true);
        if (fZcActive || fZcHwPixFmt != ninpia::display::kDcnSurfPixFmtArgb8888)
            zcHomeSoftLocked();
        IOLockUnlock(fLock);
    }
    uint64_t dtNs = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &dtNs);
    const uint32_t us = static_cast<uint32_t>(dtNs / 1000ull);
    fLastBlitUs = us;
    if (us > fMaxBlitUs) fMaxBlitUs = us;
    fSseBlits++;
    if (isL10r) fL10rBlits++;
    if (fHead == 0 && __atomic_load_n(&fPendingReveal, __ATOMIC_ACQUIRE))
        completeWakeReveal(false);
    return true;
}

uint32_t NinpiaAMDFramebuffer::loadSavedBrightness() {
    uint32_t v = 0u;
    IORegistryEntry *opts = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (!opts)
        return 0u;
    OSObject *prop = opts->copyProperty("ninpia-backlight");
    if (OSData *data = OSDynamicCast(OSData, prop)) {
        if (data->getLength() == sizeof(v))
            memcpy(&v, data->getBytesNoCopy(), sizeof(v));
    }
    OSSafeReleaseNULL(prop);
    opts->release();
    return (v >= 16u && v <= 1024u) ? v : 0u;
}

void NinpiaAMDFramebuffer::onBlSaveTimer(thread_call_param_t p0, thread_call_param_t) {
    NinpiaAMDFramebuffer *fb = static_cast<NinpiaAMDFramebuffer *>(p0);
    if (!fb || fb->fStopping)
        return;
    const uint32_t v = fb->fSavedBrightness;
    if (v < 16u || v > 1024u)
        return;
    IORegistryEntry *opts = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (!opts)
        return;
    if (OSData *data = OSData::withBytes(&v, sizeof(v))) {
        opts->setProperty("ninpia-backlight", data);
        data->release();
    }
    opts->release();
}

void NinpiaAMDFramebuffer::scheduleBrightnessSave(uint32_t level) {
    if (level < 16u || level > 1024u || level == fSavedBrightness || fStopping)
        return;
    fSavedBrightness = level;
    if (fBlSaveCall) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(5u, kSecondScale, &deadline);
        thread_call_enter_delayed(fBlSaveCall, deadline);
    }
}

uint32_t NinpiaAMDFramebuffer::readHardwareBrightness() {
    if (fHead != 0 || !fMmio || !mmioSafe() || gpuSleeping())
        return fBrightness;
    const uint32_t seqOffs[2] = { 0u, ninpia::regs::kDcnPwrseqStride };
    for (uint32_t q : seqOffs) {
        const uint32_t cntl   = rreg(ninpia::regs::kDcnPwrseq0BlPwmCntl + q);
        const uint32_t period = rreg(ninpia::regs::kDcnPwrseq0BlPwmPeriod + q);
        if (cntl != 0xFFFFFFFFu && period != 0xFFFFFFFFu && (cntl >> 31) != 0u) {
            fBrightness = ninpia::display::decodeBlPwmLevel(cntl, period);
            break;
        }
    }
    return fBrightness;
}

void NinpiaAMDFramebuffer::writeHardwareBrightnessRaw(uint32_t level) {
    if (fHead != 0 || !fMmio || !mmioSafe() || gpuSleeping())
        return;
    if (__atomic_load_n(&fPsrActive, __ATOMIC_ACQUIRE))
        exitPsr1ForControl();
    if (level > 1024u)
        level = 1024u;

    /* Program BOTH DCN 3.1.4 backlight PWM generators (PWRSEQ0 and PWRSEQ1 at +0x6C):
     * firmware drives both generators and PWRSEQ0 alone leaves the eDP panel brightness fixed. */
    const uint32_t seqOffs[2] = { 0u, ninpia::regs::kDcnPwrseqStride };
    for (uint32_t q : seqOffs) {
        const uint32_t period = rreg(ninpia::regs::kDcnPwrseq0BlPwmPeriod + q);
        const uint32_t cntl   = rreg(ninpia::regs::kDcnPwrseq0BlPwmCntl + q);
        if (period == 0xFFFFFFFFu || cntl == 0xFFFFFFFFu)
            continue;
        if ((period & 0xFFFFu) == 0u || ((period >> 16) & 0xFu) == 0u || (cntl >> 31) == 0u)
            continue;
        const uint32_t duty    = ninpia::display::computeBlPwmDuty(level, period);
        const uint32_t lockReg = rreg(ninpia::regs::kDcnPwrseq0BlPwmLock + q);
        if (lockReg != 0xFFFFFFFFu)
            wreg(ninpia::regs::kDcnPwrseq0BlPwmLock + q, lockReg | 0x80000001u);
        wreg(ninpia::regs::kDcnPwrseq0BlPwmCntl + q, (cntl & ~0xFFFFu) | (duty & 0xFFFFu));
        if (lockReg != 0xFFFFFFFFu) {
            wreg(ninpia::regs::kDcnPwrseq0BlPwmLock + q, (lockReg | 0x80000000u) & ~1u);
            for (int i = 0; i < 100 && (rreg(ninpia::regs::kDcnPwrseq0BlPwmLock + q) & 0x100u); i++)
                IODelay(10);
        }
    }

    /* 4-register DCN 3.1.4 PANEL_BLON hardware safety gate:
     * cut BLON immediately at level == 0; assert BLON at level > 0 ONLY when DIGON=1, OTG0=1,
     * DP0 VID=1, DPG0 black curtain is OFF (DPG_EN == 0), and wake curtain is OFF (mode == 0). */
    const uint32_t pwrseq = rreg(ninpia::regs::kDcnPwrseq0Cntl);
    if (level == 0u) {
        if (pwrseq != 0xFFFFFFFFu) {
            wreg(ninpia::regs::kDcnPwrseq0Cntl, pwrseq & ~1u);
            (void)rreg(ninpia::regs::kDcnPwrseq0Cntl);
        }
    } else {
        const bool curtain = ninpia::display::wakeCurtainBlocksBlon(__atomic_load_n(&gFbWakeCurtain, __ATOMIC_ACQUIRE));
        const uint32_t otg = rreg(ninpia::regs::kDcnOtg0Control);
        const uint32_t vid = rreg(ninpia::regs::kDcnDp0VidStreamCntl);
        const uint32_t dpg = rreg(ninpia::regs::kDcnDpg0Control);
        if (ninpia::display::canEnablePanelBlon(pwrseq, otg, vid, dpg, curtain))
            wreg(ninpia::regs::kDcnPwrseq0Cntl, pwrseq | 1u);
    }
}

uint32_t NinpiaAMDFramebuffer::setHardwareBrightness(uint32_t level, bool isExplicitBrightnessKey) {
    if (level > 1024u) level = 1024u;
    uint64_t nowNs = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
    const bool pendingReveal = __atomic_load_n(&fPendingReveal, __ATOMIC_ACQUIRE);
    const uint64_t zeroGraceEndNs = __atomic_load_n(&fBlWakeZeroGraceEndNs, __ATOMIC_ACQUIRE);
    if (ninpia::display::shouldSuppressZeroBrightness(
            isExplicitBrightnessKey, level, fDarkPower, pendingReveal, nowNs, zeroGraceEndNs)) {
        __atomic_fetch_add(&gBlZeroGuard, 1, __ATOMIC_RELAXED);
        return fBrightness;
    }
    fBrightness = level;
    if (level > 0u)
        fLastNonZeroBrightness = level;
    if (fHead == 0 && level >= 16u)
        scheduleBrightnessSave(level);
    if (fHead != 0 || !mmioSafe() || fDarkPower || pendingReveal)
        return fBrightness;
    writeHardwareBrightnessRaw(level);
    return fBrightness;
}

void NinpiaAMDFramebuffer::blankHomeLinearLocked() {
    if (fHead != 0 || !fFbMap || !mmioSafe() || gpuSleeping())
        return;
    const uint64_t vramOff = headVramOffset();
    const uint64_t apLimit = headApertureBytes();
    if (vramOff >= apLimit)
        return;
    uint64_t bytes = static_cast<uint64_t>(fPanelHeight) * fHwPitchBytes;
    const uint64_t maxSafe = apLimit - vramOff;
    if (bytes > maxSafe)
        bytes = maxSafe;
    if (bytes == 0ull || vramOff + bytes > fFbMap->getLength())
        return;
    uint8_t *dst = reinterpret_cast<uint8_t *>(fFbMap->getVirtualAddress() + vramOff);
    uint64_t rem = bytes;
    while (rem >= 64ull) {
        __asm__ __volatile__(
            "movntiq %[z],  0(%[d])\n\t"
            "movntiq %[z],  8(%[d])\n\t"
            "movntiq %[z], 16(%[d])\n\t"
            "movntiq %[z], 24(%[d])\n\t"
            "movntiq %[z], 32(%[d])\n\t"
            "movntiq %[z], 40(%[d])\n\t"
            "movntiq %[z], 48(%[d])\n\t"
            "movntiq %[z], 56(%[d])\n\t"
            :
            : [d] "r"(dst), [z] "r"(0ull)
            : "memory");
        dst += 64u;
        rem -= 64u;
    }
    __asm__ __volatile__("sfence" ::: "memory");
    if (fScaleActive && fScaleFbMap)
        clearScaleLinearLocked(fDsclPlan.pitchPx ? fDsclPlan.pitchPx : (fRowBytes / 4u), fHeight);
    if (fMmio && mmioSafe()) {
        wreg(ninpia::regs::kNbioHdpMemCoherencyFlush, 0u);
        (void)rreg(ninpia::regs::kNbioHdpMemCoherencyFlush);
    }
}

void NinpiaAMDFramebuffer::completeWakeReveal(bool timedOut) {
    if (!__atomic_exchange_n(&fPendingReveal, false, __ATOMIC_ACQ_REL))
        return;
    if (fRevealCall && !timedOut)
        thread_call_cancel(fRevealCall);
    const bool curtained = ninpia::display::wakeCurtainBlocksBlon(
        __atomic_load_n(&gFbWakeCurtain, __ATOMIC_ACQUIRE));
    if (timedOut) {
        fDeflashTimeouts++;
        if (gFbDeflashAuto != 0 && !fDarkPower && !curtained)
            NinpiaAccelerator::resumeDisplayPipes();
    } else {
        fDeflashOk++;
    }
    const bool blAllowed = ninpia::display::shouldRestoreBacklightAfterDark(
        __atomic_load_n(&fShuttingDown, __ATOMIC_ACQUIRE),
        __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE));
    if (!fDarkPower && !curtained && blAllowed && fHead == 0 && fOnline && mmioSafe() && !gpuSleeping()) {
        if (fLock) IOLockLock(fLock);
        fGammaBypassSynced = false;
        fCscBypassSynced = false;
        if (fLock) IOLockUnlock(fLock);
        if (fBrightness == 0u)
            fBrightness = (fLastNonZeroBrightness >= 16u) ? fLastNonZeroBrightness : 512u;
        writeHardwareBrightnessRaw(fBrightness);
        refreshHardwareGamma();
        refreshHardwareCsc();
    }
}

void NinpiaAMDFramebuffer::onRevealTimeout(thread_call_param_t p0, thread_call_param_t) {
    if (NinpiaAMDFramebuffer *me = static_cast<NinpiaAMDFramebuffer *>(p0))
        me->completeWakeReveal(true);
}

void NinpiaAMDFramebuffer::setDarkPower(bool dark) {
    invalidateHwCache();
    if (dark) {
        const bool wasDark = fDarkPower;
        fDarkPower = true;
        __atomic_store_n(&fPendingReveal, false, __ATOMIC_RELEASE);
        if (fRevealCall)
            thread_call_cancel(fRevealCall);
        /* CRITICAL: NEVER call stopVblTimer() here!
         * setPowerState(0) calls setDarkPower(true) right before handleEvent(kIOFBNotifyWillPowerOff),
         * which invokes IOAccelDisplayPipe::display_change_handler(event=0x90). Apple's DisplayPipe
         * blocks waiting for a VBL interrupt to drain its in-flight transaction; stopping VBL here
         * deadlocks IOPMrootDomain sleep entry permanently! Mask hardware OTG VBL IRQ while MMIO
         * is live and reschedule fVblCall to the zero-MMIO 60 ms dark heartbeat. */
        if (fVblLock) {
            IOLockLock(fVblLock);
            const bool wasHwArmed = __atomic_load_n(&fHwVblArmed, __ATOMIC_ACQUIRE);
            disarmHwVblLocked();
            if (wasHwArmed && !fStopping && fVblRunning && fVblCall) {
                uint64_t darkDl = 0;
                clock_interval_to_deadline(60000u, kMicrosecondScale, &darkDl);
                __atomic_store_n(&fVblNextAbs, darkDl, __ATOMIC_RELEASE);
                thread_call_enter_delayed(fVblCall, darkDl);
            }
            IOLockUnlock(fVblLock);
        }
        const bool safe = mmioSafe();
        if (fHead == 0 && __atomic_load_n(&fPsrActive, __ATOMIC_ACQUIRE))
            exitPsr1ForControl();
        if (fHead == 0 && !wasDark && safe) {
            writeHardwareBrightnessRaw(0u);
        }
        if (safe)
            returnToHomeLinear();
        if (fHead == 0 && !wasDark && safe && fLock) {
            IOLockLock(fLock);
            blankHomeLinearLocked();
            IOLockUnlock(fLock);
        }
    } else {
        const bool wasDark = fDarkPower;
        fDarkPower = false;
        if (fLock) IOLockLock(fLock);
        const bool dirtyZc = ninpia::display::shouldDirtyZcOnWake(wasDark, fZcActive, fZcVmReady);
        if (dirtyZc) {
            fZcPowerDirty = true;
            fZcHwPixFmt = 0u;
            fGammaBypassSynced = false;
            fCscBypassSynced = false;
            if (fHead == 0u && fScaleActive) {
                fScaleHwDirty = true;
                if (pipeLiveForHw())
                    ensureScaledHwLocked(!fZcActive);
            }
        }
        if (fLock) IOLockUnlock(fLock);
        if (dirtyZc) {
            if (fVblLock) IOLockLock(fVblLock);
            fDrrPlanValid = false;
            __atomic_store_n(&fDrrDropped, false, __ATOMIC_RELEASE);
            __atomic_store_n(&fVblRelaxed, false, __ATOMIC_RELEASE);
            if (fVblLock) IOLockUnlock(fVblLock);
        }
        if (fOnline && !fVblRunning)
            startVblTimer();
        const bool blAllowed = ninpia::display::shouldRestoreBacklightAfterDark(
            __atomic_load_n(&fShuttingDown, __ATOMIC_ACQUIRE),
            __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE));
        if (fHead == 0 && wasDark && blAllowed) {
            uint64_t nowNs = 0;
            absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
            __atomic_store_n(&fBlWakeZeroGraceEndNs, nowNs + ninpia::display::kBlWakeZeroGraceNs, __ATOMIC_RELEASE);
            __atomic_store_n(&fDrrWakeGraceEndNs, nowNs + ninpia::display::kDrrWakeGraceNs, __ATOMIC_RELEASE);
            if (fBrightness == 0u)
                fBrightness = (fLastNonZeroBrightness >= 16u) ? fLastNonZeroBrightness : 512u;
            /* Zero-flash wake deflash: on non-S0i3 wakes hold backlight dark until first post-wake
             * frame lands (or 250 ms timeout). When S0i3 wake_curtain is active, ninpia_edp_on.sh
             * owns the unveil timeline — never fire a premature 250 ms timeout mid-link-train! */
            if (ninpia::display::shouldArmDeflashReveal(__atomic_load_n(&gFbWakeCurtain, __ATOMIC_ACQUIRE))) {
                __atomic_store_n(&fPendingReveal, true, __ATOMIC_RELEASE);
                if (!fStopping && fRevealCall) {
                    uint64_t dl = 0;
                    clock_interval_to_deadline(250u, kMillisecondScale, &dl);
                    thread_call_enter_delayed(fRevealCall, dl);
                } else {
                    completeWakeReveal(false);
                }
            }
        }
    }
}

void NinpiaAMDFramebuffer::applyGammaScales(uint32_t scaleR, uint32_t scaleG, uint32_t scaleB) {
    if (fLock) IOLockLock(fLock);
    fGammaScaleR = (scaleR > 65536u) ? 65536u : scaleR;
    fGammaScaleG = (scaleG > 65536u) ? 65536u : scaleG;
    fGammaScaleB = (scaleB > 65536u) ? 65536u : scaleB;
    refreshHardwareGammaLocked();
    if (fLock) IOLockUnlock(fLock);
}

void NinpiaAMDFramebuffer::notifyFlipActivity() {
    if (fHead != 0) return;
    OSAddAtomic64(1, &gHead0Flips);
    uint64_t nowNs = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
    __atomic_store_n(&fLastFlipNs, nowNs, __ATOMIC_RELEASE);
    const bool wasRelaxed = __atomic_exchange_n(&fVblRelaxed, false, __ATOMIC_ACQ_REL);
    if (wasRelaxed)
        fVblRelaxExits++;
    if (gFbDrr && __atomic_load_n(&fDrrDropped, __ATOMIC_ACQUIRE))
        applyHardwareDrr(false, true);
    if (wasRelaxed && !fStopping && fVblCall && fVblRunning && fVblLock) {
        IOLockLock(fVblLock);
        if (!fStopping && fVblRunning) {
            bool rearmedHw = false;
            if (ninpia::display::shouldArmHwVbl(
                    __atomic_load_n(&gFbHwVbl, __ATOMIC_ACQUIRE) != 0, queryKmdIhActive(),
                    fOnline, pipeLiveForHw(), fDarkPower, fStopping,
                    __atomic_load_n(&gFbWakeCurtain, __ATOMIC_ACQUIRE), false,
                    __atomic_load_n(&fVblSlotEnabledCount, __ATOMIC_ACQUIRE) > 0)) {
                rearmedHw = armHwVblLocked(nowNs);
            }
            const uint64_t nowAbs = mach_absolute_time();
            if (rearmedHw) {
                uint64_t wdAbs = 0ull;
                nanoseconds_to_absolutetime(ninpia::display::kHwVblFirstProofNs, &wdAbs);
                const uint64_t newNext = nowAbs + wdAbs;
                __atomic_store_n(&fVblNextAbs, newNext, __ATOMIC_RELEASE);
                thread_call_enter_delayed(fVblCall, newNext);
            } else {
                uint64_t frameAbs = 0ull;
                nanoseconds_to_absolutetime(fFrameNs ? fFrameNs : 8333333ull, &frameAbs);
                const uint64_t curNext = __atomic_load_n(&fVblNextAbs, __ATOMIC_ACQUIRE);
                if (ninpia::display::shouldRescheduleVblOnDrrSnap(nowAbs, curNext, frameAbs)) {
                    const uint64_t newNext = nowAbs + frameAbs;
                    __atomic_store_n(&fVblNextAbs, newNext, __ATOMIC_RELEASE);
                    thread_call_enter_delayed(fVblCall, newNext);
                }
            }
        }
        IOLockUnlock(fVblLock);
    }
}

void NinpiaAMDFramebuffer::forceWakeDisplay() {
    invalidateHwCache();
    /* Shallow-wake ZC safety (Issue #8): if setDarkPower(true) was bypassed or skipped because
     * MMIO wasn't safe, cleanly return HUBP to VMID=0 & release stale ZC slots before waking. */
    if (fZcActive || fZcSlotMd[0] != nullptr)
        returnToHomeLinear();
    fDarkPower = false;
    fSysSlept = false;
    __atomic_store_n(&fWsAsleep, false, __ATOMIC_RELEASE);
    __atomic_store_n(&fPendingReveal, false, __ATOMIC_RELEASE);
    if (fRevealCall)
        thread_call_cancel(fRevealCall);
    if (fVblLock) IOLockLock(fVblLock);
    disarmHwVblLocked();
    fDrrPlanValid = false;
    __atomic_store_n(&fDrrDropped, false, __ATOMIC_RELEASE);
    __atomic_store_n(&fVblRelaxed, false, __ATOMIC_RELEASE);
    if (fVblLock) IOLockUnlock(fVblLock);
    if (fLock) IOLockLock(fLock);
    fZcPowerDirty = true;
    fZcHwPixFmt = 0u;
    fGammaBypassSynced = false;
    fCscBypassSynced = false;
    if (fHead == 0u && fScaleActive)
        fScaleHwDirty = true;
    __atomic_store_n(&fPsrActive, false, __ATOMIC_RELEASE);
    if (fHead == 0u && gZcVmLock) {
        IOLockLock(gZcVmLock);
        gZcPowerDirty = true;
        IOLockUnlock(gZcVmLock);
    }
    if (fLock) IOLockUnlock(fLock);
    if (fHead == 0) {
        uint64_t nowNs = 0ull;
        absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
        __atomic_store_n(&fDrrWakeGraceEndNs, nowNs + ninpia::display::kDrrWakeGraceNs, __ATOMIC_RELEASE);
    }
    notifyFlipActivity();
    if (fOnline && !fVblRunning)
        startVblTimer();
    deliverWakeNotifications();
    const int curtainMode = __atomic_load_n(&gFbWakeCurtain, __ATOMIC_ACQUIRE);
    const bool blonCurtained = ninpia::display::wakeCurtainBlocksBlon(curtainMode);
    if (fHead == 0 && fOnline && mmioSafe() && !gpuSleeping()) {
        if (!ninpia::display::wakeCurtainBlocksScanout(curtainMode)) {
            if (fScaleActive && fLock) {
                IOLockLock(fLock);
                ensureScaledHwLocked(true);
                IOLockUnlock(fLock);
            }
            applyHardwareDrr(false, true);
            refreshHardwareGamma();
            refreshHardwareCsc();
        }
        const bool blAllowed = ninpia::display::shouldRestoreBacklightAfterDark(
            __atomic_load_n(&fShuttingDown, __ATOMIC_ACQUIRE),
            __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE));
        if (!blonCurtained && blAllowed) {
            if (fBrightness == 0u)
                fBrightness = (fLastNonZeroBrightness >= 16u) ? fLastNonZeroBrightness : 512u;
            writeHardwareBrightnessRaw(fBrightness);
        }
    }
}

void NinpiaAMDFramebuffer::deliverConnectInterrupt() {
    if (!fLock) return;
    IOLockLock(fLock);
    for (uint32_t i = 0; i < kMaxIrqSlots; i++) {
        if (fIrqs[i].enabled && fIrqs[i].proc &&
            fIrqs[i].type == kIOFBConnectInterruptType) {
            IOFBInterruptProc fn = fIrqs[i].proc;
            OSObject *tgt = fIrqs[i].target;
            void *ref = fIrqs[i].ref;
            IOLockUnlock(fLock);
            fn(tgt, ref);
            return;
        }
    }
    IOLockUnlock(fLock);
}

int32_t NinpiaAMDFramebuffer::readExtHwBits() const {
    if (!fMmio || !mmioSafe() || gpuSleeping())
        return -1;
    uint32_t bits = 0u;
    /* DC_HPDx_INT_STATUS bit 4 (0x10) is DC_HPD_SENSE (physical cable attached) */
    const uint32_t h1 = rreg(ninpia::regs::kDcnHpd1IntStatus);
    const uint32_t h2 = rreg(ninpia::regs::kDcnHpd2IntStatus);
    const uint32_t h3 = rreg(ninpia::regs::kDcnHpd3IntStatus);
    if (h1 == 0xFFFFFFFFu && h2 == 0xFFFFFFFFu && h3 == 0xFFFFFFFFu)
        return -1;
    if (h1 != 0xFFFFFFFFu && (h1 & 0x10u)) bits |= NINPIA_FB_HW_HPD_HDMI;
    if (h2 != 0xFFFFFFFFu && (h2 & 0x10u)) bits |= NINPIA_FB_HW_HPD_DP1;
    if (h3 != 0xFFFFFFFFu && (h3 & 0x10u)) bits |= NINPIA_FB_HW_HPD_DP2;
    const uint32_t o1 = rreg(ninpia::regs::kDcnOtg0Control + 1u * ninpia::regs::kDcnOtgStride);
    const uint32_t o2 = rreg(ninpia::regs::kDcnOtg0Control + 2u * ninpia::regs::kDcnOtgStride);
    const uint32_t o3 = rreg(ninpia::regs::kDcnOtg0Control + 3u * ninpia::regs::kDcnOtgStride);
    if (o1 != 0xFFFFFFFFu && (o1 & 1u)) bits |= NINPIA_FB_HW_OTG1_ON;
    if (o2 != 0xFFFFFFFFu && (o2 & 1u)) bits |= NINPIA_FB_HW_OTG2_ON;
    if (o3 != 0xFFFFFFFFu && (o3 & 1u)) bits |= NINPIA_FB_HW_OTG3_ON;
    if (fOnline) bits |= NINPIA_FB_HW_ONLINE;
    if (gHeads[2]) bits |= NINPIA_FB_HW_HAS_H2;
    if (gHeads[3]) bits |= NINPIA_FB_HW_HAS_H3;
    return static_cast<int32_t>(bits);
}

void NinpiaAMDFramebuffer::readExtConfig(NinpiaFbExtConfig *out) const {
    if (!out) return;
    if (fLock) IOLockLock(fLock);
    memcpy(out, &fExtCfg, sizeof(*out));
    out->online = fOnline ? 1u : 0u;
    if (fLock) IOLockUnlock(fLock);
}

bool NinpiaAMDFramebuffer::applyExtConfig(const NinpiaFbExtConfig &cfg) {
    if (fHead == 0 || cfg.version != NINPIA_EXT_FB_CFG_VER)
        return false;
    if (cfg.online && (cfg.width < 320u || cfg.width > 5120u || cfg.height < 200u || cfg.height > 2880u))
        return false;

    if (fLock) IOLockLock(fLock);
    if (!cfg.online) {
        returnToHomeLocked();
        fOnline = false;
        fDarkPower = false;
        bzero(&fExtCfg, sizeof(fExtCfg));
        fExtCfg.version = NINPIA_EXT_FB_CFG_VER;
        if (fLock) IOLockUnlock(fLock);
        stopVblTimer();
        publishModeProperties();
        deliverConnectInterrupt();
        if (NinpiaAMDFramebuffer *h0 = head(0u))
            h0->updatePanelOnlineForLid();
        IOLog("NinpiaDisplay: head %u offline\n", fHead);
        return true;
    }

    memcpy(&fExtCfg, &cfg, sizeof(fExtCfg));
    if (fExtCfg.edidLen > NINPIA_EXT_FB_MAX_EDID)
        fExtCfg.edidLen = NINPIA_EXT_FB_MAX_EDID;
    const uint32_t hz = (cfg.refreshMilliHz >= 24000u && cfg.refreshMilliHz <= 240000u) ? cfg.refreshMilliHz : 60000u;
    const uint32_t pitch = (cfg.pitchPixels >= cfg.width) ? cfg.pitchPixels : ((cfg.width + 63u) & ~63u);

    fPanelWidth = cfg.width;
    fPanelHeight = cfg.height;
    fHwPitchBytes = pitch * 4u;
    fWidth = cfg.width;
    fHeight = cfg.height;
    fRowBytes = fHwPitchBytes;
    fRefreshMilliHz = hz;
    fNativeMilliHz = hz;
    fHTotal = (cfg.hTotal > cfg.width) ? cfg.hTotal : (cfg.width + 160u);
    fVTotal = (cfg.vTotal > cfg.height) ? cfg.vTotal : (cfg.height + 45u);
    fFrameNs = (1000000000000ull + hz / 2u) / hz;

    /* Advertise the exact configured hardware timing mode with HiRes flag for >=2K panels so
     * macOS composites all external HiDPI scaled modes on Metal 3 GPU into a native surface
     * -> 100% 4-head DCN VMID15 zero-copy scanout without CPU software scaling! */
    const bool extHiRes = fHiRes && (cfg.width >= 2048u && cfg.height >= 1152u);
    fModes[0] = {1, cfg.width, cfg.height, hz, extHiRes, true};
    for (uint32_t k = 1u; k < kNumModes; k++)
        fModes[k] = {};
    fModeCount = 1u;
    fCurMode = 1;
    fDarkPower = false;
    fOnline = true;
    fZcPowerDirty = true;
    invalidateHwCache();
    if (fLock) IOLockUnlock(fLock);

    publishModeProperties();
    startVblTimer();
    deliverConnectInterrupt();
    if (NinpiaAMDFramebuffer *h0 = head(0u))
        h0->updatePanelOnlineForLid();
    IOLog("NinpiaDisplay: head %u online (%ux%u pitch=%u @ %u.%03u Hz, EDID=%u B)\n",
          fHead, fWidth, fHeight, pitch, hz / 1000u, hz % 1000u, fExtCfg.edidLen);
    return true;
}

void NinpiaAMDFramebuffer::releaseBootHold() {
    if (__atomic_exchange_n(&fHolding, false, __ATOMIC_ACQ_REL)) {
        gFbHold = 0;
        if (fHoldCall)
            thread_call_cancel(fHoldCall);
        if (fPci)
            fPci->adjustBusy(-1);
        IOLog("NinpiaDisplay: head %u boot busy-hold released\n", fHead);
    }
}

void NinpiaAMDFramebuffer::onHoldTimeout(thread_call_param_t p0, thread_call_param_t) {
    if (NinpiaAMDFramebuffer *me = static_cast<NinpiaAMDFramebuffer *>(p0))
        me->releaseBootHold();
}

IOReturn NinpiaAMDFramebuffer::enableController() {
    return kIOReturnSuccess;
}

IODeviceMemory *NinpiaAMDFramebuffer::getApertureRange(IOPixelAperture aperture) {
    if (aperture != kIOFBSystemAperture || !fPci)
        return nullptr;
    if (fHead == 0u && fScaleActive && fFbPhys != 0ull)
        return IODeviceMemory::withRange(fFbPhys + ninpia::regs::kVramDsclLinearOff,
                                         ninpia::regs::kVramDsclLinearBytes);
    IODeviceMemory *bar0 = fPci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (!bar0) return nullptr;
    const uint64_t off = headVramOffset();
    const uint64_t len = headApertureBytes();
    if (off + len > bar0->getLength())
        return nullptr;
    return IODeviceMemory::withSubRange(bar0, off, len);
}

IODeviceMemory *NinpiaAMDFramebuffer::getVRAMRange() {
    if (!fPci)
        return nullptr;
    IODeviceMemory *bar0 = fPci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (!bar0)
        return nullptr;
    bar0->retain();
    return bar0;
}

const char *NinpiaAMDFramebuffer::getPixelFormats() {
    static const char kFormats[] = IO32BitDirectPixels "\0\0";
    return kFormats;
}

IOItemCount NinpiaAMDFramebuffer::getDisplayModeCount() {
    return fModeCount;
}

IOReturn NinpiaAMDFramebuffer::getDisplayModes(IODisplayModeID *allDisplayModes) {
    if (!allDisplayModes) return kIOReturnBadArgument;
    for (uint32_t i = 0; i < fModeCount; i++)
        allDisplayModes[i] = fModes[i].id;
    return kIOReturnSuccess;
}

IOReturn NinpiaAMDFramebuffer::getInformationForDisplayMode(IODisplayModeID displayMode,
                                                         IODisplayModeInformation *info) {
    if (!info) return kIOReturnBadArgument;
    const ModeDesc *m = nullptr;
    for (uint32_t i = 0; i < fModeCount; i++) {
        if (fModes[i].id == displayMode) { m = &fModes[i]; break; }
    }
    if (!m) return kIOReturnBadArgument;
    bzero(info, sizeof(*info));
    info->nominalWidth = m->w;
    info->nominalHeight = m->h;
    info->refreshRate = static_cast<UInt32>((static_cast<uint64_t>(m->refreshMilliHz) << 16) / 1000u);
    info->maxDepthIndex = 0;
    info->flags = kDisplayModeSafeFlag | kDisplayModeValidFlag |
                  kDisplayModeAcceleratorBackedFlag | kFramebufferSupportsGammaCorrection;
    if (m->hidpi)
        info->flags |= kDisplayModeValidForHiResFlag;
    if (m->isNative)
        info->flags |= kDisplayModeNativeFlag;
    if (m->id == 1)
        info->flags |= kDisplayModeDefaultFlag;
    if (fHead == 0) {
        info->flags |= kDisplayModeBuiltInFlag;
        if (fPanelDimsValid) {
            info->imageWidth  = static_cast<UInt16>(fPanelWidthMm);
            info->imageHeight = static_cast<UInt16>(fPanelHeightMm);
        }
    }
    return kIOReturnSuccess;
}

UInt64 NinpiaAMDFramebuffer::getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) {
    return 0ull;
}

IOReturn NinpiaAMDFramebuffer::getPixelInformation(IODisplayModeID displayMode, IOIndex depth,
                                                IOPixelAperture aperture, IOPixelInformation *pixelInfo) {
    if (!pixelInfo || aperture != kIOFBSystemAperture || depth != 0)
        return kIOReturnUnsupported;
    const ModeDesc *m = nullptr;
    for (uint32_t i = 0; i < fModeCount; i++) {
        if (fModes[i].id == displayMode) { m = &fModes[i]; break; }
    }
    if (!m) return kIOReturnUnsupportedMode;
    bzero(pixelInfo, sizeof(*pixelInfo));
    pixelInfo->bytesPerRow = (m->w == fPanelWidth && m->h == fPanelHeight && fHwPitchBytes >= m->w * 4u)
                                 ? fHwPitchBytes
                                 : (((m->w + 63u) & ~63u) * 4u);
    pixelInfo->bytesPerPlane = 0;
    pixelInfo->bitsPerPixel = 32;
    pixelInfo->pixelType = kIORGBDirectPixels;
    pixelInfo->componentCount = 3;
    pixelInfo->bitsPerComponent = 8;
    pixelInfo->componentMasks[0] = 0x00FF0000u;
    pixelInfo->componentMasks[1] = 0x0000FF00u;
    pixelInfo->componentMasks[2] = 0x000000FFu;
    strlcpy(pixelInfo->pixelFormat, IO32BitDirectPixels, sizeof(pixelInfo->pixelFormat));
    pixelInfo->activeWidth = m->w;
    pixelInfo->activeHeight = m->h;
    return kIOReturnSuccess;
}

IOReturn NinpiaAMDFramebuffer::getCurrentDisplayMode(IODisplayModeID *displayMode, IOIndex *depth) {
    if (displayMode) *displayMode = fCurMode;
    if (depth) *depth = 0;
    return kIOReturnSuccess;
}

IOReturn NinpiaAMDFramebuffer::setDisplayMode(IODisplayModeID displayMode, IOIndex depth) {
    if (depth != 0) return kIOReturnUnsupported;
    for (uint32_t i = 0; i < fModeCount; i++) {
        if (fModes[i].id == displayMode) {
            const uint32_t newW = fModes[i].w;
            const uint32_t newH = fModes[i].h;
            const uint32_t newRowBytes =
                (newW == fPanelWidth && newH == fPanelHeight && fHwPitchBytes >= newW * 4u)
                    ? fHwPitchBytes
                    : (((newW + 63u) & ~63u) * 4u);
            if (fHead == 0u && (newW != fWidth || newH != fHeight)) {
                const IOReturn sr = applyHardwareScaleMode(newW, newH, newRowBytes);
                if (sr != kIOReturnSuccess)
                    return sr;
            } else {
                fWidth = newW;
                fHeight = newH;
                fRowBytes = newRowBytes;
            }
            fCurMode = fModes[i].id;
            fRefreshMilliHz = fModes[i].refreshMilliHz;
            fFrameNs = (1000000000000ull + fRefreshMilliHz / 2u) / fRefreshMilliHz;
            publishModeProperties();
            if (fHead == 0)
                applyHardwareDrr(false, true);
            return kIOReturnSuccess;
        }
    }
    return kIOReturnBadArgument;
}

IOReturn NinpiaAMDFramebuffer::getStartupDisplayMode(IODisplayModeID *displayMode, IOIndex *depth) {
    return getCurrentDisplayMode(displayMode, depth);
}

IOReturn NinpiaAMDFramebuffer::getTimingInfoForDisplayMode(IODisplayModeID displayMode,
                                                        IOTimingInformation *info) {
    if (!info) return kIOReturnBadArgument;
    const ModeDesc *m = nullptr;
    for (uint32_t i = 0; i < fModeCount; i++) {
        if (fModes[i].id == displayMode) { m = &fModes[i]; break; }
    }
    if (!m) return kIOReturnUnsupportedMode;
    bzero(info, sizeof(*info));
    info->appleTimingID = kIOTimingIDInvalid;
    if (fHead == 0u) {
        return kIOReturnSuccess;
    }
    info->flags = kIODetailedTimingValid;
    auto &d = info->detailedInfo.v2;
    if (fExtCfg.online && fExtCfg.pixelClockKHz > 0u) {
        d.pixelClock = d.minPixelClock = d.maxPixelClock =
            static_cast<UInt64>(fExtCfg.pixelClockKHz) * 1000ull;
        d.horizontalActive = fExtCfg.width;
        d.horizontalBlanking = (fExtCfg.hTotal > fExtCfg.width) ? (fExtCfg.hTotal - fExtCfg.width) : 160u;
        d.horizontalSyncOffset = (fExtCfg.hSyncStart > fExtCfg.width) ? (fExtCfg.hSyncStart - fExtCfg.width) : 48u;
        d.horizontalSyncPulseWidth = (fExtCfg.hSyncEnd > fExtCfg.hSyncStart) ? (fExtCfg.hSyncEnd - fExtCfg.hSyncStart) : 32u;
        d.verticalActive = fExtCfg.height;
        d.verticalBlanking = (fExtCfg.vTotal > fExtCfg.height) ? (fExtCfg.vTotal - fExtCfg.height) : 45u;
        d.verticalSyncOffset = (fExtCfg.vSyncStart > fExtCfg.height) ? (fExtCfg.vSyncStart - fExtCfg.height) : 3u;
        d.verticalSyncPulseWidth = (fExtCfg.vSyncEnd > fExtCfg.vSyncStart) ? (fExtCfg.vSyncEnd - fExtCfg.vSyncStart) : 5u;
        d.horizontalSyncConfig = (fExtCfg.syncFlags & 1u) ? kIOSyncPositivePolarity : 0u;
        d.verticalSyncConfig   = (fExtCfg.syncFlags & 2u) ? kIOSyncPositivePolarity : 0u;
        d.numLinks = 1u;
        return kIOReturnSuccess;
    }
    d.horizontalActive = m->w;
    d.verticalActive = m->h;
    d.horizontalBlanking = (fHead == 0 && fHTotal > m->w) ? (fHTotal - m->w) : 160u;
    d.verticalBlanking = (fHead == 0 && fVTotal > m->h) ? (fVTotal - m->h) : 89u;
    d.pixelClock = static_cast<uint64_t>(d.horizontalActive + d.horizontalBlanking) *
                   static_cast<uint64_t>(d.verticalActive + d.verticalBlanking) *
                   static_cast<uint64_t>(m->refreshMilliHz) / 1000ull;
    d.horizontalScaled = 0u;
    d.verticalScaled = 0u;
    return kIOReturnSuccess;
}

IOReturn NinpiaAMDFramebuffer::setCLUTWithEntries(IOColorEntry *, UInt32, UInt32, IOOptionBits) {
    return kIOReturnSuccess;
}

IOReturn NinpiaAMDFramebuffer::setGammaTable(UInt32 channelCount, UInt32 dataCount,
                                          UInt32 dataWidth, void *data) {
    if (!data || dataCount < 2u || dataCount > 1024u)
        return kIOReturnBadArgument;
    if (fHead != 0)
        return kIOReturnSuccess;
    if (fLock) IOLockLock(fLock);
    if (ninpia::display::extractBaseGammaQ16(channelCount, dataCount, dataWidth, data, fGammaBaseQ16)) {
        fGammaHasBase = true;
        refreshHardwareGammaLocked();
    }
    if (fLock) IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

IOReturn NinpiaAMDFramebuffer::setGammaTable(UInt32 channelCount, UInt32 dataCount,
                                          UInt32 dataWidth, void *data, bool) {
    return setGammaTable(channelCount, dataCount, dataWidth, data);
}

IOReturn NinpiaAMDFramebuffer::setAttribute(IOSelect attribute, uintptr_t value) {
    if (attribute == kIOWindowServerActiveAttribute) {
        if (ninpia::display::isWsaaSleepValue(value)) {
            __atomic_store_n(&fWsAsleep, true, __ATOMIC_RELEASE);
            if (fHead > 0u)
                setDarkPower(true);
        } else if (ninpia::display::isWsaaActiveValue(value)) {
            const bool wasAsleep = __atomic_exchange_n(&fWsAsleep, false, __ATOMIC_ACQ_REL);
            if (fHead > 0u)
                setDarkPower(false);
            else if (wasAsleep)
                updatePanelOnlineForLid();
        }
        return kIOReturnSuccess;
    }
    if (attribute == kIOPowerAttribute) {
        if (value == 0) {
            setDarkPower(true);
            fSysSlept = true;
            handleEvent(kIOFBNotifyWillPowerOff);
        } else {
            if (fSysSlept || gpuSleeping())
                waitGpuAwake(500u);
            setDarkPower(false);
            if (!pagingState && fSysSlept) {
                fSysSlept = false;
                deliverWakeNotifications();
            } else {
                handleEvent(kIOFBNotifyDidPowerOn);
            }
        }
        return kIOReturnSuccess;
    }
    return super::setAttribute(attribute, value);
}

IOReturn NinpiaAMDFramebuffer::getAttribute(IOSelect attribute, uintptr_t *value) {
    if (!value) return kIOReturnBadArgument;
    if (attribute == kIOHardwareCursorAttribute) {
        *value = 0;
        return kIOReturnSuccess;
    }
    if (attribute == kIOWindowServerActiveAttribute) {
        *value = 1;
        return kIOReturnSuccess;
    }
    return super::getAttribute(attribute, value);
}

IOReturn NinpiaAMDFramebuffer::setAttributeForConnection(IOIndex connectIndex, IOSelect attribute,
                                                      uintptr_t value) {
    if (attribute == kConnectionPower) {
        setDarkPower(value == 0);
        return kIOReturnSuccess;
    }
    if (attribute == 'brgt' && fHead == 0) {
        (void)setHardwareBrightness(static_cast<uint32_t>(value), true);
        return kIOReturnSuccess;
    }
    if (fHead == 0 &&
        (attribute == kConnectionRedGammaScale ||
         attribute == kConnectionGreenGammaScale ||
         attribute == kConnectionBlueGammaScale)) {
        const uint32_t sc = (value > 65536u) ? 65536u : static_cast<uint32_t>(value);
        if (fLock) IOLockLock(fLock);
        bool changed = false;
        if (attribute == kConnectionRedGammaScale && fGammaScaleR != sc)        { fGammaScaleR = sc; changed = true; }
        else if (attribute == kConnectionGreenGammaScale && fGammaScaleG != sc) { fGammaScaleG = sc; changed = true; }
        else if (attribute == kConnectionBlueGammaScale && fGammaScaleB != sc)  { fGammaScaleB = sc; changed = true; }
        if (changed)
            refreshHardwareGammaLocked();
        if (fLock) IOLockUnlock(fLock);
        return kIOReturnSuccess;
    }
    if (attribute == kConnectionSyncEnable) {
        if (fHead > 0u)
            setDarkPower(ninpia::display::isConnectionSyncOff(value));
        return kIOReturnSuccess;
    }
    if (attribute == kConnectionFlushParameters ||
        attribute == kConnectionColorMode ||
        attribute == kConnectionControllerColorDepth) {
        return kIOReturnSuccess;
    }
    return super::setAttributeForConnection(connectIndex, attribute, value);
}

IOReturn NinpiaAMDFramebuffer::getAttributeForConnection(IOIndex connectIndex, IOSelect attribute,
                                                      uintptr_t *value) {
    /* IOGraphicsFamily calls capability sense probes with value == nullptr!
     * Return kIOReturnUnsupported for kConnectionSupportsAppleSense ('asns') so Tahoe
     * IODisplay::start() assigns kDisplayVendorIDUnknown (0x756e6b6e) + kDisplayProductIDGeneric
     * (0x717 / 1815) instead of DisplayProductID=0, enabling DisplayProductID-717 HiDPI scales.
     * AppleBacklightDisplay::probe() invokes getAppleSense() directly without checking 'asns',
     * so built-in backlight slider, Fn keys, and Night Shift continue to bind identically. */
    if (attribute == kConnectionSupportsAppleSense) {
        return kIOReturnUnsupported;
    }
    if (attribute == kConnectionSupportsHLDDCSense) {
        if (fHead > 0u && connectIndex == 0) {
            if (value) *value = 1;
            return kIOReturnSuccess;
        }
        return kIOReturnUnsupported;
    }
    if (attribute == kConnectionSupportsLLDDCSense) {
        return kIOReturnUnsupported;
    }
    if (attribute == kConnectionCheckEnable) {
        if (value) *value = fOnline ? 1 : 0;
        return kIOReturnSuccess;
    }
    if (!value) return kIOReturnBadArgument;
    if (attribute == 'brgt' && fHead == 0) {
        *value = fBrightness;
        return kIOReturnSuccess;
    }
    if (attribute == kConnectionEnable) {
        *value = fOnline ? 1 : 0;
        return kIOReturnSuccess;
    }
    if (attribute == kConnectionFlags) {
        *value = (fHead == 0) ? kIOConnectionBuiltIn : 0;
        return kIOReturnSuccess;
    }
    if (attribute == kConnectionColorModesSupported || attribute == kConnectionColorMode) {
        *value = 0x00000001u; /* kIODisplayColorModeRGB */
        return kIOReturnSuccess;
    }
    if (attribute == kConnectionColorDepthsSupported ||
        attribute == kConnectionControllerDepthsSupported ||
        attribute == kConnectionControllerColorDepth) {
        *value = kIODisplayRGBColorComponentBits8;
        return kIOReturnSuccess;
    }
    if (attribute == kConnectionSyncEnable && fHead > 0u) {
        *value = fOnline ? 0xFF : 0;
        return kIOReturnSuccess;
    }
    if (fHead == 0) {
        if (attribute == kConnectionRedGammaScale)   { *value = fGammaScaleR; return kIOReturnSuccess; }
        if (attribute == kConnectionGreenGammaScale) { *value = fGammaScaleG; return kIOReturnSuccess; }
        if (attribute == kConnectionBlueGammaScale)  { *value = fGammaScaleB; return kIOReturnSuccess; }
    }
    return super::getAttributeForConnection(connectIndex, attribute, value);
}

IOReturn NinpiaAMDFramebuffer::getAppleSense(IOIndex connectIndex, UInt32 *senseType,
                                             UInt32 *primary, UInt32 *extended,
                                             UInt32 *displayType) {
    /* Report built-in TFT panel (kPanelTFTConnect = 2) on Head 0 so IODisplayConnect
     * matches native AppleBacklightDisplay (enabling Control Center, System Settings,
     * CoreBrightness, Night Shift/True Tone gamma, and BrightnessKeys Fn keys!). */
    if (fHead != 0 || connectIndex != 0 || !fBacklight)
        return kIOReturnUnsupported;
    if (senseType)   *senseType   = 0u;
    if (primary)     *primary     = 0u;
    if (extended)    *extended    = 0u;
    if (displayType) *displayType = ninpia::display::kPanelTftConnect;
    return kIOReturnSuccess;
}

IOReturn NinpiaAMDFramebuffer::connectFlags(IOIndex connectIndex, IODisplayModeID displayMode,
                                            IOOptionBits *flags) {
    if (connectIndex != 0 || !flags)
        return kIOReturnBadArgument;
    const ModeDesc *m = nullptr;
    for (uint32_t i = 0; i < fModeCount; i++) {
        if (fModes[i].id == displayMode) { m = &fModes[i]; break; }
    }
    if (!m) {
        *flags = 0u;
        return kIOReturnSuccess;
    }
    IOOptionBits f = kDisplayModeValidFlag | kDisplayModeSafeFlag;
    if (m->id == 1)
        f |= kDisplayModeDefaultFlag;
    if (m->hidpi)
        f |= kDisplayModeValidForHiResFlag;
    if (m->isNative)
        f |= kDisplayModeNativeFlag;
    if (fHead == 0)
        f |= kDisplayModeBuiltInFlag;
    *flags = f;
    return kIOReturnSuccess;
}

bool NinpiaAMDFramebuffer::hasDDCConnect(IOIndex connectIndex) {
    return (fHead > 0u && connectIndex == 0 && fOnline && fExtCfg.edidLen >= 128u);
}

IOReturn NinpiaAMDFramebuffer::getDDCBlock(IOIndex connectIndex, UInt32 blockNumber,
                                           IOSelect blockType, IOOptionBits,
                                           UInt8 *data, IOByteCount *length) {
    if (fHead == 0u || connectIndex != 0 || !fOnline ||
        blockType != kIODDCBlockTypeEDID || blockNumber < 1u || !data || !length) {
        return kIOReturnUnsupported;
    }
    const uint32_t off = (blockNumber - 1u) * 128u;
    if (off + 128u > fExtCfg.edidLen)
        return kIOReturnNoDevice;
    const IOByteCount copyLen = (*length < 128u) ? *length : 128u;
    memcpy(data, fExtCfg.edid + off, copyLen);
    *length = copyLen;
    return kIOReturnSuccess;
}

IOReturn NinpiaAMDFramebuffer::registerForInterruptType(IOSelect interruptType, IOFBInterruptProc proc,
                                                     OSObject *target, void *ref, void **interruptRef) {
    if (!proc || !interruptRef) return kIOReturnBadArgument;
    if (fLock) IOLockLock(fLock);
    for (uint32_t i = 0; i < kMaxIrqSlots; i++) {
        if (!fIrqs[i].proc) {
            fIrqs[i] = {interruptType, proc, target, ref, true};
            if (interruptType == kIOFBVBLInterruptType)
                __atomic_fetch_add(&fVblSlotEnabledCount, 1, __ATOMIC_RELAXED);
            *interruptRef = &fIrqs[i];
            if (fLock) IOLockUnlock(fLock);
            return kIOReturnSuccess;
        }
    }
    if (fLock) IOLockUnlock(fLock);
    return kIOReturnNoResources;
}

IOReturn NinpiaAMDFramebuffer::unregisterInterrupt(void *interruptRef) {
    if (fLock) IOLockLock(fLock);
    for (uint32_t i = 0; i < kMaxIrqSlots; i++) {
        if (&fIrqs[i] == interruptRef) {
            if (fIrqs[i].type == kIOFBVBLInterruptType && fIrqs[i].enabled)
                __atomic_fetch_sub(&fVblSlotEnabledCount, 1, __ATOMIC_RELAXED);
            fIrqs[i] = {};
            break;
        }
    }
    if (fLock) IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

IOReturn NinpiaAMDFramebuffer::setInterruptState(void *interruptRef, UInt32 state) {
    if (fLock) IOLockLock(fLock);
    for (uint32_t i = 0; i < kMaxIrqSlots; i++) {
        if (&fIrqs[i] == interruptRef) {
            const bool want = (state != 0);
            if (fIrqs[i].type == kIOFBVBLInterruptType && fIrqs[i].enabled != want) {
                if (want) __atomic_fetch_add(&fVblSlotEnabledCount, 1, __ATOMIC_RELAXED);
                else      __atomic_fetch_sub(&fVblSlotEnabledCount, 1, __ATOMIC_RELAXED);
            }
            fIrqs[i].enabled = want;
            break;
        }
    }
    if (fLock) IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

IOReturn NinpiaAMDFramebuffer::setPowerState(unsigned long powerStateOrdinal, IOService *) {
    /* Acknowledge immediately with kIOPMAckImplied (never queue on IOFramebuffer's controller
     * thread, eliminating 30s WindowServer sleep timeouts), and explicitly deliver DidWake +
     * pagingState=true + commandWakeup(&fServerConnect) on resume. */
    if (powerStateOrdinal == 0) {
        setDarkPower(true);
        fSysSlept = true;
        handleEvent(kIOFBNotifyWillPowerOff);
    } else {
        waitGpuAwake(500u);
        setDarkPower(false);
        if (!pagingState && fSysSlept) {
            fSysSlept = false;
            deliverWakeNotifications();
        } else {
            handleEvent(kIOFBNotifyDidPowerOn);
        }
    }
    return kIOPMAckImplied;
}

void NinpiaAMDFramebuffer::systemWillShutdown(IOOptionBits specifier) {
    /* Issue #8 + #15 (shutdown/restart white-screen & late-unblank fix):
     * latch fShuttingDown so late IOKit setDarkPower(false) unblank events never re-light
     * a frozen frame, atomically disable zero-copy, drain async flips & VMID15 (0x3B03=0),
     * restore native Head 0 scanout (fHomeMc + DSCL0 bypass), and blank home linear to clean
     * black so -v verbose console text draws cleanly without a stale desktop frame. */
    if (ninpia::display::isShutdownPowerSpecifier(static_cast<uint32_t>(specifier))) {
        __atomic_store_n(&fShuttingDown, true, __ATOMIC_RELEASE);
        __atomic_store_n(&fPendingReveal, false, __ATOMIC_RELEASE);
        if (fRevealCall)
            thread_call_cancel(fRevealCall);
        __atomic_store_n(&gFbZeroCopy, 0, __ATOMIC_RELEASE);
        for (uint32_t w = 0u; w < 50u && NinpiaAccelerator::isHeadAsyncBusy(fHead); w++)
            IOSleep(1);
        returnToHomeLinear();
        if (fHead == 0u && fLock) {
            IOLockLock(fLock);
            if (fScaleActive) {
                fScaleActive = false;
                fScaleHwDirty = false;
                fDsclPlan = {};
                if (pipeLiveForHw())
                    restoreNativeScaleRegsLocked();
            }
            if (mmioSafe() && !gpuSleeping())
                blankHomeLinearLocked();
            IOLockUnlock(fLock);
        }
    }
    super::systemWillShutdown(specifier);
}

IOReturn NinpiaAMDFramebuffer::doI2CRequest(UInt32, IOI2CBusTiming *, IOI2CRequest *req) {
    if (!req) return kIOReturnBadArgument;
    if (fHead == 0 || !fOnline || fExtCfg.edidLen < 128u) {
        req->result = kIOReturnUnsupported;
        return kIOReturnUnsupported;
    }
    /* Serve cached external monitor EDID over standard DDC2B (0xA0/0xA1) & E-DDC segment (0x60) */
    const uint8_t sAddr = static_cast<uint8_t>(req->sendAddress & 0xFEu);
    const uint8_t rAddr = static_cast<uint8_t>(req->replyAddress & 0xFEu);
    if (sAddr == 0x60u && req->sendBytes >= 1u && req->sendBuffer) {
        fEdidSegment = *reinterpret_cast<const uint8_t *>(req->sendBuffer);
        req->result = kIOReturnSuccess;
        return kIOReturnSuccess;
    }
    if (rAddr == 0xA0u && req->replyBytes > 0u && req->replyBuffer) {
        uint32_t off = static_cast<uint32_t>(fEdidSegment) * 256u;
        if (sAddr == 0xA0u && req->sendBytes >= 1u && req->sendBuffer)
            off += *reinterpret_cast<const uint8_t *>(req->sendBuffer);
        fEdidSegment = 0u;
        if (off >= fExtCfg.edidLen) {
            req->result = kIOReturnNotResponding;
            return kIOReturnNotResponding;
        }
        uint32_t avail = fExtCfg.edidLen - off;
        uint32_t n = (req->replyBytes < avail) ? req->replyBytes : avail;
        memcpy(reinterpret_cast<void *>(req->replyBuffer), fExtCfg.edid + off, n);
        if (n < req->replyBytes)
            bzero(reinterpret_cast<uint8_t *>(req->replyBuffer) + n, req->replyBytes - n);
        req->result = kIOReturnSuccess;
        return kIOReturnSuccess;
    }
    req->result = kIOReturnUnsupported;
    return kIOReturnUnsupported;
}
