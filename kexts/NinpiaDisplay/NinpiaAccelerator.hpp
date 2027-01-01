/*
 * NinpiaAccelerator.hpp — Clean-room macOS Tahoe IOGraphicsAccelerator2 & AGDC stack.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 *
 * Subclasses ONLY Apple's Tahoe KPI ABI classes extracted by gen_tahoe_abi.py,
 * tailored cleanly for NinpiaMTLDriver (Metal 3) and NinpiaVADriver (VCN 4.0.2).
 */
#ifndef NINPIA_ACCELERATOR_HPP
#define NINPIA_ACCELERATOR_HPP

#include "abi/NinpiaTahoeIOAccelAbi.hpp"
#include "abi/NinpiaTahoeAgdcAbi.hpp"
#include "ninpia/NinpiaDisplayLink.h"
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <kern/thread_call.h>

class NinpiaAccelerator;

class NinpiaEventMachine : public IOAccelEventMachineFast2 {
    OSDeclareDefaultStructors(NinpiaEventMachine);
public:
    IOReturn writeStamp(int, vendevtCommandRec*, unsigned int) override;
    IOReturn prepareBarrier(vendevtBarrierRec*) override;
    IOReturn completeBarrier(vendevtBarrierRec*) override;
    IOReturn writeBarrierElement(vendevtBarrierRec*, int, unsigned int) override;
    void setLocalStampBase(volatile unsigned int *base, uint32_t count) {
        fStampBase = base;
        fStampCount = count;
    }
private:
    volatile unsigned int *fStampBase{nullptr};
    uint32_t fStampCount{0};
};

class NinpiaDisplayPipe : public IOAccelDisplayPipe {
    OSDeclareDefaultStructors(NinpiaDisplayPipe);
public:
    bool init(IOGraphicsAccelerator2*, IOAccelDisplayMachine*, IOFramebuffer*, unsigned int) override;
    void free() override;
    IOReturn framebufferTerminated() override;
    IOAccelMemory *initFramebufferResource(unsigned int, IOAccelResource2*) override;
    IOReturn validateTransaction(IOAccelDisplayPipeTransaction2*) override;
    IOReturn performTransaction(IOAccelDisplayPipeTransaction2*) override;
    bool isTransactionComplete(IOAccelDisplayPipeTransaction2*) override;
private:
    void runAsyncFlip();
    void stopAsyncFlip();
    void scheduleLatchRecheck();
    static void asyncFlipThunk(thread_call_param_t p0, thread_call_param_t p1);
    static void latchRecheckThunk(thread_call_param_t p0, thread_call_param_t p1);

    IOGraphicsAccelerator2 *fAccel{nullptr};
    IOFramebuffer          *fFb{nullptr};
    uint32_t                fHeadIndex{0};
    IOLock                 *fAsyncLock{nullptr};
    thread_call_t           fAsyncCall{nullptr};
    thread_call_t           fLatchCall{nullptr};
    IOSurface              *fAsyncSurf{nullptr};
    volatile bool           fAsyncBusy{false};
    volatile bool           fLatchArmed{false};
    volatile bool           fStopping{false};
    volatile uint64_t       fFlipVblSeq{0};
    volatile uint64_t       fFlipAbs{0};
    volatile uint64_t       fFlipTargetVa{0};
    volatile uint32_t       fFlipOtgFc{0};
    volatile bool           fFlipCheckHw{false};
};

class NinpiaDisplayMachine : public IOAccelDisplayMachine {
    OSDeclareDefaultStructors(NinpiaDisplayMachine);
public:
    void free() override;
    bool displayModeWillChange() override;
    bool displayModeDidChange() override;
    IOReturn display_mode_will_change(unsigned int flags) override;
    IOReturn display_mode_did_change(unsigned int flags) override;
    void unwindModeChangeNest();
private:
    volatile int32_t fModeChangeNest{0};
};

class NinpiaSurface : public IOAccelSurface {
    OSDeclareDefaultStructors(NinpiaSurface);
public:
    bool isSurfaceSizeSupported(short, short) override;
    IOReturn copyFromBuffer(int, int, int, int, unsigned int, unsigned int, IOAccelEvent*,
                            IOAccelResource2*, IOAccelSysMemory*, unsigned int, unsigned long long,
                            unsigned int) override;
    IOReturn copyToBuffer(int, int, int, int, unsigned int, unsigned int, IOAccelEvent*,
                          IOAccelResource2*, IOAccelSysMemory*, unsigned int, unsigned long long,
                          unsigned int) override;
    IOReturn submitSwapCopy(IOAccelEvent*, IOAccelResource2*, IOAccelResource2*) override;
    IOReturn shapeSurface(unsigned int, unsigned short, unsigned short) override;
    IOReturn getDirtyBufferBitsFromPrivateModeBits(unsigned long long) override;
};

/* Seatbelt-compliant IOAccelerator proxy user client (class prefix "IOAccel",
 * provider = NinpiaAccelerator) forwarding user selectors 0..11 + BO CPU map
 * to sibling NinpiaKMD in-kernel without triggering MACF sandbox denials. */
class IOAccelNinpiaProxy : public IOUserClient {
    OSDeclareDefaultStructors(IOAccelNinpiaProxy);
public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
                      OSDictionary *properties) override;
    void setBackendKmd(IOService *kmdSvc);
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
    task_t        fTask{nullptr};
    void         *fSecId{nullptr};
    IOService    *fKmdSvc{nullptr};
    IOUserClient *fInner{nullptr};
    IOLock       *fLock{nullptr};
};

class NinpiaTask : public IOAccelTask {
    OSDeclareDefaultStructors(NinpiaTask);
};

class NinpiaSysMemory : public IOAccelSysMemory {
    OSDeclareDefaultStructors(NinpiaSysMemory);
};

class NinpiaVidMemory : public IOAccelVidMemory {
    OSDeclareDefaultStructors(NinpiaVidMemory);
public:
    uint64_t getPhysicalSegment(unsigned long long, unsigned long long*) override;
    bool allocPhysical() override;
    IOReturn deallocPhysical() override;
};

class NinpiaMemoryMap : public IOAccelMemoryMap {
    OSDeclareDefaultStructors(NinpiaMemoryMap);
public:
    bool commitIntoGPUPageTable() override;
    IOReturn releaseFromGPUPageTable() override;
    IOReturn updateGPUPageTable() override;
};

class NinpiaResource : public IOAccelResource2 {
    OSDeclareDefaultStructors(NinpiaResource);
public:
    IOReturn rebuildPagingBuffer() override;
    IOReturn getLevelOffset(unsigned char, unsigned char, int*) override;
    IOReturn getBackingLevelOffset(unsigned char, unsigned char, int*) override;
    IOReturn calculateIOSurfaceDeviceCacheVRAMBytes(unsigned long long*, unsigned long long*) override;
    bool addToAperture() override;
    IOReturn removeFromAperture() override;
    IOMemoryDescriptor *getApertureMemoryDescriptor(unsigned long long*) override;
};

class Ninpia2DContext : public IOAccel2DContext2 {
    OSDeclareDefaultStructors(Ninpia2DContext);
public:
    IOReturn blitCopy(IOAccelEvent*, IOAccelResource2*, IOAccelResource2*,
                      IOAccel2DBlitRectStruc*, unsigned int) override;
    IOReturn blitFill(IOAccelEvent*, unsigned int, IOAccelResource2*,
                      IOAccel2DBlitRectStruc*, unsigned int) override;
};

class NinpiaGLContext : public IOAccelGLContext2 {
    OSDeclareDefaultStructors(NinpiaGLContext);
public:
    IOReturn addDrawableToChannel(IOAccelDrawable2*) override;
    IOReturn removeDrawableFromChannel(IOAccelDrawable2*) override;
    IOReturn setCompatibleSurfaceMode(unsigned long long*, unsigned long long, int) override;
    IOReturn get_temp_allocation_info(IOAccelDrawable2*, unsigned int*, unsigned int*) override;
};

class NinpiaCLContext : public IOAccelCLContext2 {
    OSDeclareDefaultStructors(NinpiaCLContext);
};

class NinpiaVideoContext : public IOAccelVideoContext2 {
    OSDeclareDefaultStructors(NinpiaVideoContext);
};

class NinpiaAGDC : public AppleGraphicsDeviceControl {
    OSDeclareDefaultStructors(NinpiaAGDC);
public:
    IOReturn vendor_doDeviceAttribute(unsigned int, unsigned long*, unsigned long,
                                      unsigned long*, unsigned long*, IOExternalMethodArguments*) override;
    IOReturn vendor_doDeviceAttribute(unsigned int, unsigned long*, unsigned long,
                                      unsigned long*, unsigned long*, AGDCClientState_t*) override;
private:
    IOReturn handleDeviceAttribute(unsigned int attr, unsigned long *inBuf, unsigned long inBytes,
                                   unsigned long *outBuf, unsigned long *outBytes);
};

class NinpiaAccelerator : public IOGraphicsAccelerator2 {
    OSDeclareDefaultStructors(NinpiaAccelerator);
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;

    IOReturn resourceTypeForIOSurface(IOSurface*) override;
    IOMemoryDescriptor *getStampMemory(unsigned int*) override;
    IOAccelEventMachine2 *createEventMachine() override;
    IOAccelEventMachine2 *newEventMachine() override;
    IOAccelTask *createUserGPUTask() override;
    void populateAccelConfig(IOAccelConfig*) override;
    bool configureDevice(IOPCIDevice*) override;
    void teardownDevice(IOPCIDevice*) override;
    IOAccelTask *createKernelGPUTask() override;
    IOAccelDisplayMachine *newDisplayMachine() override;
    IOAccelDisplayPipe *newDisplayPipe() override;
    void *newGLContext() override;
    void *newCLContext() override;
    void *newSurface() override;
    void *new2DContext() override;
    void *newVideoContext() override;
    IOAccelSysMemory *newSysMemory() override;
    IOAccelVidMemory *newVidMemory() override;
    IOAccelResource2 *newResource() override;
    IOAccelMemoryMap *newMemoryMap() override;

    void syncAv1Capabilities(bool enable);
    static int markSurfaceGpuPending(uint32_t iosurfaceId, uint32_t pending);
    static int resumeDisplayPipes();
    static bool isHeadAsyncBusy(uint32_t head);

private:
    IOAccelTask *makeInitializedGpuTask();
    IOService   *retainKmdService();

    IOPCIDevice *fPci{nullptr};
    IOService   *fKmdSvc{nullptr};
    IOLock      *fKmdLock{nullptr};
    IOBufferMemoryDescriptor *fStampBuf{nullptr};
    NinpiaAGDC *fAgdc{nullptr};
    NinpiaDisplayMachine *fDisplayMachine{nullptr};
    uint64_t fReportedVramBytes{2048ull << 20};
    bool fSysctlsRegistered{false};
};

#endif /* NINPIA_ACCELERATOR_HPP */
