/*
 * NinpiaKmdService.hpp — Clean-room top-level AMD Phoenix KMD IOService & IOUserClient.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#ifndef NINPIA_KMD_SERVICE_HPP
#define NINPIA_KMD_SERVICE_HPP

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/thread_call.h>
#include "ninpia/NinpiaKmdAbi.h"
#include "ninpia/NinpiaAmdRegs.h"
#include "ninpia/NinpiaDisplayLink.h"
#include "NinpiaKmdPolicies.hpp"

static constexpr uint32_t kNinpiaKmdBuild = 114u;

namespace ninpia::kmd {
class GpuVmManager;
class SmuPmEngine;
class RingScheduler;
class FwBootEngine;
}

class NinpiaKMD : public IOService {
    OSDeclareDefaultStructors(NinpiaKMD);

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;
    IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;

    /* Hardware register & aperture primitives */
    uint32_t rreg(uint32_t dwordReg) const;
    void     wreg(uint32_t dwordReg, uint32_t val) const;
    void     hdpFlush() const;
    void     hdpInvalidate() const;
    bool     hasMmio() const { return fMmio != nullptr; }
    bool     hasBar0() const { return fFbAper != nullptr; }
    bool     hasDoorbell() const { return fDoorbell != nullptr; }
    uint64_t mmioLength() const { return fMmio ? fMmio->getLength() : 0ull; }
    uint64_t bar0Length() const { return fFbAper ? fFbAper->getLength() : 0ull; }
    uintptr_t bar0Virt() const { return fFbAper ? fFbAper->getVirtualAddress() : 0u; }
    uintptr_t doorbellVirt() const { return fDoorbell ? fDoorbell->getVirtualAddress() : 0u; }

    uint64_t fbMcBase() const { return fFbMcBase; }
    uint64_t fbPhysBase() const { return fFbPhys; }
    uint64_t fbSizeBytes() const { return fFbSize; }
    uint16_t pciDeviceId() const { return fPciDevId; }
    uint8_t  pciRevId() const { return fPciRevId; }
    IOPCIDevice *pciDevice() const { return fPci; }

    ninpia::kmd::GpuVmManager  *vm()    const { return fVm; }
    ninpia::kmd::SmuPmEngine   *pm()    const { return fPm; }
    ninpia::kmd::RingScheduler *rings() const { return fRings; }
    ninpia::kmd::FwBootEngine  *fw()    const { return fFw; }

    void publishGpuReady(bool ready);
    int  notifySurfaceMark(uint32_t surfaceId, uint32_t pending);
    uint32_t cachedGbAddrConfig();
    const ninpia::kmd::GpuCuTopology &gpuTopology() const { return fGpuTopo; }
    bool isSleeping() const { return __atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE); }
    bool isSuspended() const { return __atomic_load_n(&fSuspended, __ATOMIC_ACQUIRE); }
    void setSuspended(bool s) { __atomic_store_n(&fSuspended, s, __ATOMIC_RELEASE); }

    static NinpiaKMD *instance();
    static int openProxyUserClient(void *owningTask, void **outUserClient);
    static int registerHwVblCallback(NinpiaHwVblFn cb, int queryOnly);
    static int controlHwVblIrq(uint32_t head, int enable);

private:
    void readFbLayout();
    void probeGpuTopology();
    void registerSysctls();
    void unregisterSysctls();

    IOPCIDevice *fPci{nullptr};
    IOMemoryMap *fMmio{nullptr};
    IOMemoryMap *fFbAper{nullptr};
    IOMemoryMap *fDoorbell{nullptr};

    uint64_t fFbMcBase{0};
    uint64_t fFbPhys{0};
    uint64_t fFbSize{0};
    uint64_t fFbAperPhys{0};
    uint64_t fFbAperLen{0};
    uint32_t fHdpFlushDword{0};
    uint32_t fGbAddrConfigCache{0};
    ninpia::kmd::GpuCuTopology fGpuTopo{1u, 2u, 6u, 4u, 0xFu, 12u, {0x3Fu, 0x3Fu}, false};
    volatile NinpiaSurfMarkFn fSurfMarkFn{nullptr};
    uint16_t fPciDevId{0};
    uint8_t  fPciRevId{0};

    volatile bool fSleeping{false};
    volatile bool fSuspended{false};
    bool          fSysctlsRegistered{false};

    /* True S0i3 PCI config & sleep-state tracking */
    bool     fDeepIdleSleep{false};
    bool     fVcnPoweredDown{false};
    bool     fHadIrqBeforeSleep{false};
    bool     fPciSnapValid{false};
    uint8_t  fSavedGpuPmCap{0}, fSavedParentPmCap{0}, fSavedGpuMsiCap{0};
    uint16_t fSavedGpuCmd{0}, fSavedParentCmd{0};
    uint32_t fSavedGpuHdr[16]{}, fSavedParentHdr[16]{}, fSavedGpuMsi[6]{};

    ninpia::kmd::GpuVmManager  *fVm{nullptr};
    ninpia::kmd::SmuPmEngine   *fPm{nullptr};
    ninpia::kmd::RingScheduler *fRings{nullptr};
    ninpia::kmd::FwBootEngine  *fFw{nullptr};
};

class NinpiaKmdUserClient : public IOUserClient {
    OSDeclareDefaultStructors(NinpiaKmdUserClient);

public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
                      OSDictionary *properties) override;
    bool initForProxy(task_t userTask);
    bool start(IOService *provider) override;
    IOReturn clientClose() override;
    void stop(IOService *provider) override;
    void free() override;

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target,
                            void *reference) override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
                                 IOMemoryDescriptor **memory) override;

private:
    bool isRootClient() const;
    IOReturn handleHandshake(IOExternalMethodArguments *a);
    IOReturn handleDeviceInfo(IOExternalMethodArguments *a);
    IOReturn handleReadRegs(IOExternalMethodArguments *a);
    IOReturn handleBoAlloc(IOExternalMethodArguments *a);
    IOReturn handleBoFree(IOExternalMethodArguments *a);
    IOReturn handleVmMap(IOExternalMethodArguments *a);
    IOReturn handleVmMapBatch(IOExternalMethodArguments *a);
    IOReturn handleCtxCtl(IOExternalMethodArguments *a);
    IOReturn handleSubmit(IOExternalMethodArguments *a);
    IOReturn handleWaitSeq(IOExternalMethodArguments *a);
    IOReturn handleBoImportHost(IOExternalMethodArguments *a);
    IOReturn handleSurfMark(IOExternalMethodArguments *a);
    IOReturn handleTopology(IOExternalMethodArguments *a);
    IOReturn handlePrivWriteReg(IOExternalMethodArguments *a);
    IOReturn handlePrivSmuMsg(IOExternalMethodArguments *a);
    IOReturn handlePrivVramRw(IOExternalMethodArguments *a);
    IOReturn handlePrivDoorbell(IOExternalMethodArguments *a);
    IOReturn handlePrivPspCtl(IOExternalMethodArguments *a);
    IOReturn handlePrivFwStage(IOExternalMethodArguments *a);
    IOReturn handlePrivAdoptRing(IOExternalMethodArguments *a);
    IOReturn handlePrivClaimGpu(IOExternalMethodArguments *a);
    IOReturn handlePrivSysmem(IOExternalMethodArguments *a);
    IOReturn handlePrivAdoptVcn(IOExternalMethodArguments *a);

    NinpiaKMD *fKmd{nullptr};
    task_t     fTask{nullptr};
    uint32_t   fClientId{0};
    uint32_t   fNextCtxId{0};
    bool       fFromProxy{false};
    bool       fTaskRefHeld{false};
    IOLock    *fLock{nullptr};
    IOBufferMemoryDescriptor *fDebugSysBuf{nullptr};
};

#endif /* NINPIA_KMD_SERVICE_HPP */
