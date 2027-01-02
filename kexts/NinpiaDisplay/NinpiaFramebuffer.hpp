/*
 * NinpiaFramebuffer.hpp — Clean-room 4-head AMD DCN 3.1.4 IOFramebuffer for macOS Tahoe.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#ifndef NINPIA_FRAMEBUFFER_HPP
#define NINPIA_FRAMEBUFFER_HPP

#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOLocks.h>
#include <kern/thread_call.h>
#include "ninpia/NinpiaAmdRegs.h"
#include "ninpia/NinpiaDisplayLink.h"
#include "ninpia/NinpiaExtFbAbi.h"
#include "NinpiaDisplayPolicies.hpp"
#include "NinpiaScaleTables.hpp"

class NinpiaBacklight;

/* Class name contains "AMD" so CoreDisplay's GetGPUVendorForFramebufferService
 * classifies this AMD DCN 3.1.4 display controller as vendor AMD (0x4), enabling
 * IOPresentment (IOAccelDisplayPipeUserClient2) and WSAA on macOS Tahoe. */
class NinpiaAMDFramebuffer : public IOFramebuffer {
    OSDeclareDefaultStructors(NinpiaAMDFramebuffer);

public:
    static constexpr uint32_t kMaxHeads = 4u;

    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    IOReturn enableController() override;
    bool isConsoleDevice() override { return fHead == 0u; }
    IODeviceMemory *getApertureRange(IOPixelAperture aperture) override;
    IODeviceMemory *getVRAMRange() override;
    const char *getPixelFormats() override;
    IOItemCount getDisplayModeCount() override;
    IOItemCount getConnectionCount() override { return 1u; }
    IOReturn getDisplayModes(IODisplayModeID *allDisplayModes) override;
    IOReturn getInformationForDisplayMode(IODisplayModeID displayMode,
                                          IODisplayModeInformation *info) override;
    UInt64 getPixelFormatsForDisplayMode(IODisplayModeID displayMode, IOIndex depth) override;
    IOReturn getPixelInformation(IODisplayModeID displayMode, IOIndex depth,
                                 IOPixelAperture aperture, IOPixelInformation *pixelInfo) override;
    IOReturn getCurrentDisplayMode(IODisplayModeID *displayMode, IOIndex *depth) override;
    IOReturn setDisplayMode(IODisplayModeID displayMode, IOIndex depth) override;
    IOReturn getStartupDisplayMode(IODisplayModeID *displayMode, IOIndex *depth) override;
    IOReturn setStartupDisplayMode(IODisplayModeID, IOIndex) override { return kIOReturnSuccess; }
    IOReturn setApertureEnable(IOPixelAperture, IOOptionBits) override { return kIOReturnSuccess; }
    IOReturn getTimingInfoForDisplayMode(IODisplayModeID displayMode,
                                         IOTimingInformation *info) override;
    IOReturn setCLUTWithEntries(IOColorEntry *colors, UInt32 index, UInt32 numEntries,
                                IOOptionBits options) override;
    IOReturn setGammaTable(UInt32 channelCount, UInt32 dataCount, UInt32 dataWidth,
                           void *data) override;
    IOReturn setGammaTable(UInt32 channelCount, UInt32 dataCount, UInt32 dataWidth,
                           void *data, bool syncToVBL) override;
    IOReturn setAttribute(IOSelect attribute, uintptr_t value) override;
    IOReturn getAttribute(IOSelect attribute, uintptr_t *value) override;
    IOReturn setAttributeForConnection(IOIndex connectIndex, IOSelect attribute,
                                       uintptr_t value) override;
    IOReturn getAttributeForConnection(IOIndex connectIndex, IOSelect attribute,
                                       uintptr_t *value) override;
    IOReturn getAppleSense(IOIndex connectIndex, UInt32 *senseType, UInt32 *primary,
                           UInt32 *extended, UInt32 *displayType) override;
    IOReturn connectFlags(IOIndex connectIndex, IODisplayModeID displayMode,
                          IOOptionBits *flags) override;
    bool     hasDDCConnect(IOIndex connectIndex) override;
    IOReturn getDDCBlock(IOIndex connectIndex, UInt32 blockNumber, IOSelect blockType,
                         IOOptionBits options, UInt8 *data, IOByteCount *length) override;
    IOReturn registerForInterruptType(IOSelect interruptType, IOFBInterruptProc proc,
                                      OSObject *target, void *ref, void **interruptRef) override;
    IOReturn unregisterInterrupt(void *interruptRef) override;
    IOReturn setInterruptState(void *interruptRef, UInt32 state) override;
    IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;
    void     systemWillShutdown(IOOptionBits specifier) override;
    IOReturn doI2CRequest(UInt32 bus, IOI2CBusTiming *timing, IOI2CRequest *request) override;

    /* Clean-room scanout & display control hooks used by NinpiaAccelerator & NinpiaBacklight */
    bool isSurfaceZcEligible(IOMemoryDescriptor *md, uint32_t srcW, uint32_t srcH,
                             uint32_t srcStrideBytes) const;
    bool tryPresentSurfaceZeroCopy(IOMemoryDescriptor *md, uint32_t surfaceId,
                                   uint32_t srcW, uint32_t srcH, uint32_t srcStrideBytes,
                                   uint32_t pixelFormat = ninpia::display::kPixelFormatBGRA);
    bool presentBacking(const void *srcPixels, uint32_t srcW, uint32_t srcH,
                        uint32_t srcStrideBytes, uint64_t gpuScanoutAddr, bool isL10r = false);
    void returnToHomeLinear();
    static void disableZeroCopyAllHeads();
    static void setWakeCurtain(int mode);
    static int  wakeCurtainMode();
    static bool isZcFormatEnabled(uint32_t fmt);
    void notifyFlipActivity();
    void forceWakeDisplay();
    void releaseBootHold();
    uint32_t readHardwareBrightness();
    uint32_t setHardwareBrightness(uint32_t level, bool isExplicitBrightnessKey = true);
    void     applyGammaScales(uint32_t scaleR, uint32_t scaleG, uint32_t scaleB);
    void     refreshHardwareGamma();
    void     refreshHardwareCsc();
    void     exitPsr1ForControl();
    void     setDarkPower(bool dark);
    uint32_t headIndex() const { return fHead; }
    uint32_t width() const { return fWidth; }
    uint32_t height() const { return fHeight; }
    uint32_t hTotal() const { return fHTotal; }
    uint32_t vTotal() const { return fVTotal; }
    uint32_t refreshMilliHz() const { return fRefreshMilliHz; }
    uint64_t frameAbsTicks() const;
    bool isOnline() const { return fOnline; }
    bool isDarkPower() const { return fDarkPower; }
    bool isModeSwitching() const { return __atomic_load_n(&fModeSwitching, __ATOMIC_ACQUIRE); }
    uint32_t modeEpoch() const { return __atomic_load_n(&fModeEpoch, __ATOMIC_ACQUIRE); }
    bool hasLiveScanout() const { return !fDarkPower && fOnline && fZcActive; }
    uint64_t lastZcVa() const { return __atomic_load_n(&fZcLastVa, __ATOMIC_ACQUIRE); }
    uint32_t readOtgFrameCount() const;
    bool     isHwFlipLatched(uint64_t expectedVa, uint32_t flipOtgFc) const;
    uint32_t vblPhaseLocks() const { return fVblPhaseLocks; }
    static uint64_t vblSeqForHead(uint32_t idx);
    static bool isAsyncFlipEnabled();
    static bool isZeroCopyEnabled();
    static bool isWakeCurtainActive();
    bool isFbWriteCombined() const { return fFbIsWc; }
    uint64_t sseBlits() const { return fSseBlits; }
    uint64_t l10rBlits() const { return fL10rBlits; }
    uint64_t zcFlips() const { return fZcFlips; }
    uint64_t zc10BitFlips() const { return fZc10BitFlips; }
    uint64_t zcHits() const { return fZcHits; }
    uint64_t zcMisses() const { return fZcMisses; }
    uint32_t lastBlitUs() const { return fLastBlitUs; }
    uint32_t maxBlitUs() const { return fMaxBlitUs; }
    bool     scaleActive() const { return fScaleActive; }
    uint32_t drrEffMilliHz() const { return (fDrrPlanValid && fDrrPlan.targetMilliHz) ? fDrrPlan.targetMilliHz : fRefreshMilliHz; }
    uint32_t drrVmin() const { return fDrrPlanValid ? fDrrPlan.vTotalMin : fVTotal; }
    uint32_t drrDrops() const { return fDrrDrops; }
    uint32_t drrSnaps() const { return fDrrSnaps; }
    bool     vblRelaxed() const { return __atomic_load_n(&fVblRelaxed, __ATOMIC_ACQUIRE); }
    uint32_t vblRelaxEnters() const { return fVblRelaxEnters; }
    uint32_t vblRelaxExits() const { return fVblRelaxExits; }
    bool     hwVblArmed() const { return __atomic_load_n(&fHwVblArmed, __ATOMIC_ACQUIRE); }
    uint64_t hwVblIrqs() const { return __atomic_load_n(&fHwVblIrqs, __ATOMIC_RELAXED); }
    uint32_t hwVblFallbacks() const { return fHwVblFallbacks; }
    IOPCIDevice *pciDevice() const { return fPci; }
    void     syncHwVblSysctlChanged(bool enable);
    static void onKmdHwVbl(uint32_t headMask);
    bool     cscActive() const { return fCscActive; }
    bool     cscBankB() const { return fCscBankB; }
    uint32_t cscApplies() const { return fCscApplies; }
    uint32_t cscBypasses() const { return fCscBypasses; }
    uint16_t cscDiag(uint32_t idx) const { return (idx < 3u) ? fCscDiag[idx] : 0u; }
    uint32_t readCscMode() const { return (fMmio && mmioSafe() && !gpuSleeping()) ? rreg(ninpia::regs::kDcnMpcOut0CscMode) : 0u; }
    uint32_t readCscFmt() const { return (fMmio && mmioSafe() && !gpuSleeping()) ? rreg(ninpia::regs::kDcnMpcOutCscCoefFormat) : 0u; }
    bool     psrActive() const { return __atomic_load_n(&fPsrActive, __ATOMIC_ACQUIRE); }
    bool     psrTripped() const { return fPsrTripped; }
    uint32_t psrEnters() const { return fPsrEnters; }
    uint32_t psrExits() const { return fPsrExits; }
    uint32_t psrFails() const { return fPsrFails; }
    uint32_t psrLastHwState() const { return fPsrLastHwState; }
    bool     gammaActive() const { return fGammaActive; }
    uint32_t gammaApplies() const { return fGammaApplies; }
    uint32_t gammaBypasses() const { return fGammaBypasses; }
    uint32_t gammaPwrFails() const { return fGammaPwrFails; }
    uint32_t gammaScaleR() const { return fGammaScaleR; }
    uint32_t gammaScaleG() const { return fGammaScaleG; }
    uint32_t gammaScaleB() const { return fGammaScaleB; }
    uint16_t gammaEndQ16(uint32_t ch) const { return (ch < 3u) ? fGammaEndQ16[ch] : 65535u; }
    uint32_t readOgamCtrl() const { return (fMmio && mmioSafe() && !gpuSleeping()) ? rreg(ninpia::regs::kDcnMpccOgam0Ctrl) : 0u; }
    uint32_t readOgamPwr() const { return (fMmio && mmioSafe() && !gpuSleeping()) ? rreg(ninpia::regs::kDcnMpccOgam0MemPwrCtrl) : 0u; }
    uint32_t deflashOk() const { return fDeflashOk; }
    uint32_t deflashTimeouts() const { return fDeflashTimeouts; }

    /* External display hotplug & hardware status (heads 1..3) */
    bool     applyExtConfig(const NinpiaFbExtConfig &cfg);
    void     readExtConfig(NinpiaFbExtConfig *out) const;
    int32_t  readExtHwBits() const;
    void     deliverConnectInterrupt();

    static NinpiaAMDFramebuffer *head(uint32_t idx);

private:
    struct ModeDesc {
        IODisplayModeID id;
        uint32_t w;
        uint32_t h;
        uint32_t refreshMilliHz;
        bool     hidpi;
        bool     isNative;
    };

    struct IrqSlot {
        IOSelect          type;
        IOFBInterruptProc proc;
        OSObject         *target;
        void             *ref;
        bool              enabled;
    };

    uint32_t rreg(uint32_t dw) const;
    void     wreg(uint32_t dw, uint32_t val) const;
    bool     mmioSafe() const;
    bool     gpuSleeping() const;
    void     refreshSlowHwCache(bool force) const;
    void     invalidateHwCache() const;
    bool     pipeLiveForHw() const;
    bool     otgLockLocked() const;
    void     otgUnlockLocked() const;
    bool     isHubpOnVmid15Locked() const;
    void     waitVmid0Locked() const;
    void     waitHwFlipSettledLocked(uint32_t preFc, uint32_t maxMs = 40u) const;
    void     waitFlipPendingClearLocked(uint32_t maxMs = 25u) const;
    void     waitGpuAwake(uint32_t maxMs) const;
    void     deliverWakeNotifications();
    IOReturn deliverWakeNotificationsGated(void *, void *, void *, void *);
    void     probeHardwareTiming();
    void     measureHardwareRefresh();
    void     applyHardwareDrr(bool fromVbl, bool force);
    void     applyHardwareDrrLocked(bool fromVbl, bool force);
    void     programOgamPlanLocked(const ninpia::display::OgamPlan &plan);
    void     refreshHardwareGammaLocked();
    void     programCscPlanLocked(const ninpia::display::CscPlan &plan);
    void     refreshHardwareCscLocked();
    bool     dmubPsrSendCmdLocked(uint8_t subType, uint32_t *stateOut);
    bool     dmubPsrQueryStateLocked(uint32_t *stateOut) const;
    bool     enterPsr1Locked();
    void     exitPsr1SyncLocked();
    void     writeHardwareBrightnessRaw(uint32_t level);
    void     blankHomeLinearLocked();
    void     completeWakeReveal(bool timedOut);
    void     startVblTimer();
    void     stopVblTimer();
    void     deliverVblInterrupts();
    bool     armHwVblLocked(uint64_t nowNs);
    void     disarmHwVblLocked();
    static void onHwVblDispatch(thread_call_param_t p0, thread_call_param_t p1);
    static void onVblTimer(thread_call_param_t p0, thread_call_param_t p1);
    static void onHoldTimeout(thread_call_param_t p0, thread_call_param_t p1);
    static void onRevealTimeout(thread_call_param_t p0, thread_call_param_t p1);
    static void onBlSaveTimer(thread_call_param_t p0, thread_call_param_t p1);
    static uint32_t loadSavedBrightness();
    void     scheduleBrightnessSave(uint32_t level);
    void     publishModeProperties();
    uint64_t headVramOffset() const;
    uint64_t headApertureBytes() const;
    bool     ensureZcVmReadyLocked();
    bool     waitZcBaseReadyLocked() const;
    uint64_t *zcPtBaseVirtLocked(bool *usingBar0Out) const;
    void     flushZcPteWritesLocked(bool usingBar0) const;
    void     releaseZcSlotsLocked(bool wipePtes, IOMemoryDescriptor **outDeferredMds = nullptr);
    void     setZcHwPixFmtLocked(uint32_t hwFmt);
    void     ensureVsyncFlipCtrlLocked() const;
    void     zcHomeSoftLocked();
    void     returnToHomeLocked();
    bool     checkZcFaultLocked();
    uint64_t activeLinearHomeMcLocked() const;
    uint32_t activeLinearPitchPxLocked() const;
    void     saveNativeScaleRegsLocked();
    void     programDsclPlanLocked(const ninpia::scale::DsclPlan &plan, bool programLinearAddr);
    void     restoreNativeScaleRegsLocked();
    void     clearScaleLinearLocked(uint32_t pitchPx, uint32_t height);
    void     ensureScaledHwLocked(bool programLinearAddr);
    IOReturn applyHardwareScaleMode(uint32_t targetW, uint32_t targetH, uint32_t targetRowBytes);
    static IOReturn onFbEvent(OSObject *target, void *ref, IOFramebuffer *fb, IOIndex event, void *info);
    void     lidChanged(bool closed);
    void     updatePanelOnlineForLid();
    static bool anyExternalOnline();

    IOPCIDevice     *fPci{nullptr};
    IOMemoryMap     *fMmio{nullptr};
    IOMemoryMap     *fFbMap{nullptr};
    IOLock          *fLock{nullptr};
    IOLock          *fVblLock{nullptr};
    IOCommandGate   *fWakeGate{nullptr};
    NinpiaBacklight *fBacklight{nullptr};
    IONotifier      *fFbNotify{nullptr};
    thread_call_t    fVblCall{nullptr};
    thread_call_t    fHwVblCall{nullptr};
    thread_call_t    fHoldCall{nullptr};
    thread_call_t    fRevealCall{nullptr};
    thread_call_t    fBlSaveCall{nullptr};
    uint32_t         fSavedBrightness{0u};

    uint32_t fHead{0};
    bool     fOnline{true};
    bool     fLidClosed{false};
    uint32_t fLidEvents{0};
    volatile bool fWsAsleep{false};
    volatile bool fShuttingDown{false};
    bool     fStopping{false};
    bool     fVblRunning{false};
    bool     fDarkPower{false};
    bool     fSysSlept{false};
    volatile bool fPendingReveal{false};
    bool     fSysctlsRegistered{false};
    volatile bool fHolding{false};
    uint32_t fBrightness{512u};
    uint32_t fLastNonZeroBrightness{512u};
    volatile uint64_t fBlWakeZeroGraceEndNs{0ull};
    uint32_t fDeflashOk{0};
    uint32_t fDeflashTimeouts{0};

    uint32_t fPanelWidth{2880};
    uint32_t fPanelHeight{1800};
    uint32_t fHwPitchBytes{2880 * 4};
    uint32_t fPanelWidthMm{300};
    uint32_t fPanelHeightMm{190};
    uint32_t fReportedVramMb{2048};
    bool     fHiRes{true};
    bool     fDualRefresh{true};
    bool     fPanelDimsValid{true};
    bool     fScaleEnabled{false};
    bool     fScaleActive{false};
    bool     fScaleHwDirty{false};
    bool     fScaleSavedValid{false};
    volatile bool     fModeSwitching{false};
    volatile uint32_t fModeEpoch{0u};
    uint32_t fScaleWatchTick{0u};
    uint64_t fHead0VramOff{0ull};
    struct SavedReg { uint32_t reg; uint32_t val; };
    static constexpr uint32_t kMaxSavedScaleRegs = 32u;
    SavedReg fScaleSaved[kMaxSavedScaleRegs]{};
    uint32_t fScaleSavedCount{0u};
    IOMemoryMap *fScaleFbMap{nullptr};
    uint64_t fScaleMc{0ull};
    ninpia::scale::DsclPlan fDsclPlan{};
    uint32_t fWidth{2880};
    uint32_t fHeight{1800};
    uint32_t fRowBytes{2880 * 4};
    uint32_t fNativeMilliHz{120000};
    uint32_t fRefreshMilliHz{120000};
    uint32_t fHTotal{3040};
    uint32_t fVTotal{1889};
    uint64_t fFrameNs{8333333ull};
    uint64_t fVblNextAbs{0};
    IODisplayModeID fCurMode{1};

    /* Cached PCIe/sleep state for hot-path pipeLiveForHw() (refreshed every 250ms or on power transitions) */
    mutable volatile uint64_t fSlowChkAbs{0};
    mutable volatile bool     fCachedMmioOk{true};
    mutable volatile bool     fCachedGpuAsleep{false};

    /* DRR v2.1 & On-Demand Idle VBL Relaxation state */
    uint64_t fLastFlipNs{0};
    volatile uint64_t fDrrWakeGraceEndNs{0ull};
    ninpia::display::DrrPlan fDrrPlan{};
    bool     fDrrPlanValid{false};
    volatile bool fDrrDropped{false};
    volatile bool fVblRelaxed{false};
    uint32_t fDrrApplies{0}, fDrrDrops{0}, fDrrSnaps{0};
    uint32_t fVblRelaxEnters{0}, fVblRelaxExits{0};
    uint32_t fVblPhaseLocks{0};
    volatile bool     fHwVblArmed{false};
    uint64_t          fHwVblArmNs{0};
    volatile uint64_t fLastHwVblAbs{0};
    volatile uint64_t fHwVblIrqs{0};
    uint32_t          fHwVblFallbacks{0};
    volatile int32_t  fVblSlotEnabledCount{0};

    /* MPC_OUT0_CSC zero-FPU hardware 3x4 color matrix state */
    bool     fCscBankB{false};
    bool     fCscActive{false};
    bool     fCscBypassSynced{false};
    uint32_t fCscApplies{0}, fCscBypasses{0};
    uint16_t fCscDiag[3]{8192u, 8192u, 8192u};

    /* Gated Experimental eDP PSR1 state (default OFF; mandatory sync exit before flip/DRR/BL/S0i3) */
    volatile bool fPsrActive{false};
    bool     fPsrTripped{false};
    uint32_t fPsrEnters{0}, fPsrExits{0}, fPsrFails{0}, fPsrLastHwState{0};

    /* MPCC OGAM v2 state (composed setGammaTable base + rgsc/ggsc/bgsc + rgb override) */
    bool     fGammaBankB{false};
    bool     fGammaActive{false};
    bool     fGammaBypassSynced{false};
    bool     fGammaHasBase{false};
    uint32_t fGammaApplies{0}, fGammaBypasses{0}, fGammaPwrFails{0};
    uint32_t fGammaScaleR{65536u}, fGammaScaleG{65536u}, fGammaScaleB{65536u};
    uint16_t fGammaEndQ16[3]{65535u, 65535u, 65535u};
    uint32_t fGammaBaseQ16[3][ninpia::display::kGammaHwPoints + 1u]{};
    ninpia::display::OgamPlan fOgamPlan{};

    /* Zero-copy VMID15 & scanout performance state */
    bool     fFbIsWc{false};
    bool     fZcPowerDirty{true};
    bool     fZcVmReady{false};
    bool     fZcActive{false};
    uint64_t fFbMcBase{0x8000000000ull};
    uint64_t fFbMcTop{0x801FFFFFFFull};
    uint64_t fFbPhys{0x400000000ull};
    uint64_t fHomeMc{0x8000000000ull};
    uint32_t *fScaleRowBuf{nullptr};
    uint32_t fZcGen{0};
    uint64_t fZcTick{0};
    uint64_t fZcFlips{0};
    uint64_t fZc10BitFlips{0};
    uint64_t fZcHits{0};
    uint64_t fZcMisses{0};
    uint64_t fZcLastVa{0};
    uint32_t fZcLastPitch{0};
    uint32_t fZcHwPixFmt{ninpia::display::kDcnSurfPixFmtArgb8888};
    uint64_t fSseBlits{0};
    uint64_t fL10rBlits{0};
    uint32_t fLastBlitUs{0};
    uint32_t fMaxBlitUs{0};
    ninpia::display::ZcSlotMeta fZcSlots[ninpia::display::kZcMaxSlots]{};
    IOMemoryDescriptor *fZcSlotMd[ninpia::display::kZcMaxSlots]{};

    static constexpr uint32_t kMaxIrqSlots = 8u;
    IrqSlot  fIrqs[kMaxIrqSlots]{};

    static constexpr uint32_t kNumModes = 8u;
    ModeDesc fModes[kNumModes]{};
    uint32_t fModeCount{kNumModes};

    /* External display EDID & timing snapshot (heads 1..3) */
    NinpiaFbExtConfig fExtCfg{};
    uint8_t  fEdidSegment{0};
};

#endif /* NINPIA_FRAMEBUFFER_HPP */
