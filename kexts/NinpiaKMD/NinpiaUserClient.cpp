/*
 * NinpiaUserClient.cpp — Clean-room 'NPGA' IOUserClient implementation for NinpiaKMD.kext.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include "NinpiaKmdService.hpp"
#include "NinpiaGpuVm.hpp"
#include "NinpiaSmuPm.hpp"
#include "NinpiaRings.hpp"
#include "NinpiaFwBoot.hpp"

#include <IOKit/IOLib.h>
#include <kern/task.h>

#define super IOUserClient
OSDefineMetaClassAndStructors(NinpiaKmdUserClient, IOUserClient);

bool NinpiaKmdUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type,
                                       OSDictionary *properties) {
    if (!super::initWithTask(owningTask, securityID, type, properties))
        return false;
    fTask = owningTask;
    fFromProxy = false;
    fLock = IOLockAlloc();
    return fLock != nullptr;
}

bool NinpiaKmdUserClient::initForProxy(task_t userTask) {
    /* Called strictly in-kernel by IOAccelNinpiaProxy after Apple Seatbelt MACF
     * has already authorized the client task on NinpiaAccelerator (IOAccelerator).
     * Passing kernel_task to super::initWithTask avoids a redundant second MACF
     * denial on the internal NinpiaKmdUserClient while keeping fTask = userTask
     * for host-memory imports and hard-disabling all root/privileged selectors. */
    if (!userTask)
        return false;
    if (!super::initWithTask(kernel_task, nullptr, NINPIA_UC_TYPE, nullptr))
        return false;
    task_reference(userTask);
    fTask = userTask;
    fTaskRefHeld = true;
    fFromProxy = true;
    fLock = IOLockAlloc();
    return fLock != nullptr;
}

bool NinpiaKmdUserClient::start(IOService *provider) {
    if (!super::start(provider)) return false;
    fKmd = OSDynamicCast(NinpiaKMD, provider);
    if (!fKmd || !fKmd->vm()) return false;
    fClientId = fKmd->vm()->createClient();
    return fClientId != 0u;
}

IOReturn NinpiaKmdUserClient::clientClose() {
    terminate();
    return kIOReturnSuccess;
}

void NinpiaKmdUserClient::stop(IOService *provider) {
    if (fKmd && fKmd->vm() && fClientId) {
        fKmd->vm()->destroyClient(fClientId);
        fClientId = 0u;
    }
    if (fDebugSysBuf) {
        fDebugSysBuf->complete();
        OSSafeReleaseNULL(fDebugSysBuf);
    }
    super::stop(provider);
}

void NinpiaKmdUserClient::free() {
    if (fTaskRefHeld && fTask) {
        task_deallocate(fTask);
        fTask = nullptr;
        fTaskRefHeld = false;
    }
    if (fLock) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
    super::free();
}

bool NinpiaKmdUserClient::isRootClient() const {
    if (fFromProxy)
        return false;
    return clientHasPrivilege(fTask, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
}

IOReturn NinpiaKmdUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                  IOMemoryDescriptor **memory) {
    if (!fKmd || !fKmd->vm() || !memory || !fClientId)
        return kIOReturnBadArgument;
    IOMemoryDescriptor *md = fKmd->vm()->retainBoMemory(fClientId, type);
    if (!md) return kIOReturnNotFound;
    *memory = md;
    if (options) *options = 0;
    return kIOReturnSuccess;
}

IOReturn NinpiaKmdUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                             IOExternalMethodDispatch *, OSObject *, void *) {
    if (!fKmd || !args) return kIOReturnNotReady;
    switch (selector) {
        case NINPIA_SEL_HANDSHAKE:       return handleHandshake(args);
        case NINPIA_SEL_DEVICE_INFO:     return handleDeviceInfo(args);
        case NINPIA_SEL_READ_REGS:       return handleReadRegs(args);
        case NINPIA_SEL_BO_ALLOC:        return handleBoAlloc(args);
        case NINPIA_SEL_BO_FREE:         return handleBoFree(args);
        case NINPIA_SEL_VM_MAP:          return handleVmMap(args);
        case NINPIA_SEL_VM_MAP_BATCH:    return handleVmMapBatch(args);
        case NINPIA_SEL_CTX_CTL:         return handleCtxCtl(args);
        case NINPIA_SEL_SUBMIT:          return handleSubmit(args);
        case NINPIA_SEL_WAIT_SEQ:        return handleWaitSeq(args);
        case NINPIA_SEL_BO_IMPORT_HOST:  return handleBoImportHost(args);
        case NINPIA_SEL_SURF_MARK:       return handleSurfMark(args);
        case NINPIA_SEL_TOPOLOGY:        return handleTopology(args);
        case NINPIA_SEL_PRIV_WRITE_REG:  return handlePrivWriteReg(args);
        case NINPIA_SEL_PRIV_SMU_MSG:    return handlePrivSmuMsg(args);
        case NINPIA_SEL_PRIV_VRAM_RW:    return handlePrivVramRw(args);
        case NINPIA_SEL_PRIV_DOORBELL:   return handlePrivDoorbell(args);
        case NINPIA_SEL_PRIV_PSP_CTL:    return handlePrivPspCtl(args);
        case NINPIA_SEL_PRIV_FW_STAGE:   return handlePrivFwStage(args);
        case NINPIA_SEL_PRIV_ADOPT_RING: return handlePrivAdoptRing(args);
        case NINPIA_SEL_PRIV_CLAIM_GPU:  return handlePrivClaimGpu(args);
        case NINPIA_SEL_PRIV_SYSMEM:     return handlePrivSysmem(args);
        case NINPIA_SEL_PRIV_ADOPT_VCN:  return handlePrivAdoptVcn(args);
        default:                         return kIOReturnUnsupported;
    }
}

IOReturn NinpiaKmdUserClient::handleHandshake(IOExternalMethodArguments *a) {
    if (a->scalarOutputCount < 4) return kIOReturnBadArgument;
    a->scalarOutput[0] = NINPIA_ABI_MAJOR | (NINPIA_ABI_MINOR << 16);
    a->scalarOutput[1] = kNinpiaKmdBuild;
    a->scalarOutput[2] = NINPIA_MAX_IBS;
    a->scalarOutput[3] = 8u;
    a->scalarOutputCount = 4;
    return kIOReturnSuccess;
}

IOReturn NinpiaKmdUserClient::handleDeviceInfo(IOExternalMethodArguments *a) {
    if (!a->structureOutput || a->structureOutputSize < sizeof(NinpiaDeviceInfo))
        return kIOReturnBadArgument;
    NinpiaDeviceInfo inf{};
    inf.abi_version = NINPIA_ABI_MAJOR;
    inf.kmd_build = kNinpiaKmdBuild;
    inf.flags = NINPIA_DEV_F_S1B_POS | NINPIA_DEV_F_NATIVE_BOOT |
                NINPIA_DEV_F_TLB_DEFER | NINPIA_DEV_F_PTE_FRAG | NINPIA_DEV_F_VM_BATCH;
    if (fKmd->rings() && fKmd->rings()->vcnReady()) inf.flags |= NINPIA_DEV_F_VCN_READY;
    if (fKmd->rings() && fKmd->rings()->irqFenceActive()) inf.flags |= NINPIA_DEV_F_IRQ_MSI;
    if (fKmd->rings() && fKmd->rings()->compReady()) inf.flags |= NINPIA_DEV_F_COMP_READY;
    inf.vmid = 8u;
    inf.gb_addr_config = fKmd->cachedGbAddrConfig();
    inf.gc_version = 0x000B0001u; /* GC 11.0.1 */
    inf.ring_size_dw = 1024u;
    inf.max_ibs = NINPIA_MAX_IBS;
    const auto pools = fKmd->vm()->umaPools();
    inf.vram_vis_total = fKmd->bar0Length();
    inf.vram_vis_free = (fKmd->bar0Length() > (64ull << 20)) ? (fKmd->bar0Length() - (64ull << 20)) : 0ull;
    inf.gtt_cap = pools.gttCap;
    inf.gtt_used = fKmd->vm()->gttUsedBytes();
    inf.gtt_max_bo = pools.gttMaxBo;
    inf.pt_cap = fKmd->vm()->ptCapCount();
    inf.pt_used = fKmd->vm()->ptUsedCount();
    inf.seq_emitted = fKmd->rings()->seqEmitted();
    inf.seq_retired = fKmd->rings()->seqRetired();
    inf.va_low_first = 0x0000000000100000ull;
    inf.va_low_last  = 0x00007FFFFFFFE000ull;
    /* Canonical 48-bit upper half (sign-extended bit 47 -> 0xFFFF prefix per AMD GFX11/x86_64) */
    inf.va_high_first = 0xFFFF800000000000ull;
    inf.va_high_last  = 0xFFFFFFFFFFFE0000ull;
    inf.max_bos = NINPIA_MAX_BOS;
    inf.fence_slots = NINPIA_FENCE_SLOTS;
    inf.pci_device_id = fKmd->pciDeviceId();
    inf.pci_revision_id = fKmd->pciRevId();
    memcpy(a->structureOutput, &inf, sizeof(inf));
    a->structureOutputSize = sizeof(inf);
    return kIOReturnSuccess;
}

IOReturn NinpiaKmdUserClient::handleReadRegs(IOExternalMethodArguments *a) {
    if (!isRootClient()) return kIOReturnNotPrivileged;
    if (a->scalarInputCount < 2 || !a->structureOutput) return kIOReturnBadArgument;
    const uint32_t startDw = static_cast<uint32_t>(a->scalarInput[0]);
    const uint32_t cnt = static_cast<uint32_t>(a->scalarInput[1]);
    if (cnt == 0 || cnt > 256u || a->structureOutputSize < cnt * sizeof(uint32_t))
        return kIOReturnBadArgument;
    uint32_t *out = static_cast<uint32_t *>(a->structureOutput);
    for (uint32_t i = 0; i < cnt; i++)
        out[i] = fKmd->rreg(startDw + i);
    a->structureOutputSize = cnt * sizeof(uint32_t);
    return kIOReturnSuccess;
}

IOReturn NinpiaKmdUserClient::handleBoAlloc(IOExternalMethodArguments *a) {
    if (!a->structureInput || a->structureInputSize < sizeof(NinpiaBoAllocIn) || a->scalarOutputCount < 4)
        return kIOReturnBadArgument;
    const auto *in = static_cast<const NinpiaBoAllocIn *>(a->structureInput);
    uint32_t h = 0, placed = 0;
    uint64_t actual = 0;
    IOReturn r = fKmd->vm()->allocBo(fClientId, in->size, in->domains, in->flags, &h, &actual, &placed);
    if (r == kIOReturnSuccess) {
        a->scalarOutput[0] = h;
        a->scalarOutput[1] = actual;
        a->scalarOutput[2] = NINPIA_DOMAIN_GTT;
        a->scalarOutput[3] = placed;
        a->scalarOutputCount = 4;
    }
    return r;
}

IOReturn NinpiaKmdUserClient::handleBoFree(IOExternalMethodArguments *a) {
    if (a->scalarInputCount < 1) return kIOReturnBadArgument;
    return fKmd->vm()->freeBo(fClientId, static_cast<uint32_t>(a->scalarInput[0]));
}

IOReturn NinpiaKmdUserClient::handleVmMap(IOExternalMethodArguments *a) {
    if (!a->structureInput || a->structureInputSize < sizeof(NinpiaVmMapIn))
        return kIOReturnBadArgument;
    const auto *in = static_cast<const NinpiaVmMapIn *>(a->structureInput);
    return fKmd->vm()->mapVa(fClientId, *in);
}

IOReturn NinpiaKmdUserClient::handleVmMapBatch(IOExternalMethodArguments *a) {
    if (!a->structureInput || a->structureInputSize < sizeof(NinpiaVmBatchIn))
        return kIOReturnBadArgument;
    const auto *in = static_cast<const NinpiaVmBatchIn *>(a->structureInput);
    uint32_t completed = 0u, firstErr = 0u;
    IOReturn r = fKmd->vm()->mapVaBatch(fClientId, *in, &completed, &firstErr);
    if (a->scalarOutputCount >= 2) {
        a->scalarOutput[0] = completed;
        a->scalarOutput[1] = firstErr;
        a->scalarOutputCount = 2;
    } else if (a->scalarOutputCount == 1) {
        a->scalarOutput[0] = completed;
        a->scalarOutputCount = 1;
    }
    return r;
}

IOReturn NinpiaKmdUserClient::handleCtxCtl(IOExternalMethodArguments *a) {
    if (!a->structureInput || a->structureInputSize < sizeof(NinpiaCtxCtl) ||
        !a->structureOutput || a->structureOutputSize < sizeof(NinpiaCtxCtl))
        return kIOReturnBadArgument;
    NinpiaCtxCtl ctl{};
    memcpy(&ctl, a->structureInput, sizeof(ctl));
    if (ctl.op == NINPIA_CTX_OP_ALLOC) {
        IOLockLock(fLock);
        uint32_t cid = (fNextCtxId % NINPIA_MAX_CTXS) + 1u;
        fNextCtxId = cid;
        IOLockUnlock(fLock);
        ctl.op = cid;
        ctl.ctx_id = cid;
    } else if (ctl.op == NINPIA_CTX_OP_FREE) {
        ctl.op = 0u;
    } else if (ctl.op == NINPIA_CTX_OP_QUERY) {
        ctl.op = 0u;
        ctl.flags = 0u;
    }
    memcpy(a->structureOutput, &ctl, sizeof(ctl));
    a->structureOutputSize = sizeof(ctl);
    return kIOReturnSuccess;
}

IOReturn NinpiaKmdUserClient::handleSubmit(IOExternalMethodArguments *a) {
    if (!a->structureInput || a->structureInputSize < sizeof(NinpiaSubmitIn) || a->scalarOutputCount < 1)
        return kIOReturnBadArgument;
    const auto *in = static_cast<const NinpiaSubmitIn *>(a->structureInput);
    if (in->num_ibs == 0 || in->num_ibs > NINPIA_MAX_IBS ||
        a->structureInputSize < sizeof(NinpiaSubmitIn) + in->num_ibs * sizeof(NinpiaIbDesc))
        return kIOReturnBadArgument;
    const auto *ibs = reinterpret_cast<const NinpiaIbDesc *>(
        static_cast<const uint8_t *>(a->structureInput) + sizeof(NinpiaSubmitIn));
    uint64_t seq = 0;
    IOReturn r = fKmd->rings()->submitIbs(fClientId, *in, ibs, in->num_ibs, &seq);
    if (r == kIOReturnSuccess) {
        a->scalarOutput[0] = seq;
        a->scalarOutputCount = 1;
    }
    return r;
}

IOReturn NinpiaKmdUserClient::handleWaitSeq(IOExternalMethodArguments *a) {
    if (a->scalarInputCount < 2 || a->scalarOutputCount < 2)
        return kIOReturnBadArgument;
    uint64_t retired = 0;
    bool timedOut = false;
    IOReturn r = fKmd->rings()->waitSequence(a->scalarInput[0], a->scalarInput[1], &retired, &timedOut);
    /* Transport contract: out[0] = 0 (done) / 1 (timed out), out[1] = retired seq, out[2] = 0 */
    a->scalarOutput[0] = timedOut ? 1ull : 0ull;
    a->scalarOutput[1] = retired;
    if (a->scalarOutputCount >= 3) {
        a->scalarOutput[2] = 0ull;
        a->scalarOutputCount = 3;
    }
    return r;
}

IOReturn NinpiaKmdUserClient::handleBoImportHost(IOExternalMethodArguments *a) {
    if (a->scalarInputCount < 3 || a->scalarOutputCount < 4)
        return kIOReturnBadArgument;
    uint32_t h = 0, placed = 0;
    uint64_t actual = 0;
    IOReturn r = fKmd->vm()->importHostBo(fClientId, fTask, a->scalarInput[0], a->scalarInput[1],
                                          a->scalarInput[2], &h, &actual, &placed);
    if (r == kIOReturnSuccess) {
        a->scalarOutput[0] = h;
        a->scalarOutput[1] = actual;
        a->scalarOutput[2] = 0;
        a->scalarOutput[3] = placed;
        a->scalarOutputCount = 4;
    }
    return r;
}

IOReturn NinpiaKmdUserClient::handleSurfMark(IOExternalMethodArguments *a) {
    if (a->scalarInputCount < 2 || a->scalarOutputCount < 1)
        return kIOReturnBadArgument;
    a->scalarOutput[0] = static_cast<uint64_t>(
        fKmd->notifySurfaceMark(static_cast<uint32_t>(a->scalarInput[0]),
                                static_cast<uint32_t>(a->scalarInput[1])));
    return kIOReturnSuccess;
}

IOReturn NinpiaKmdUserClient::handleTopology(IOExternalMethodArguments *a) {
    if (!a->structureOutput || a->structureOutputSize < sizeof(NinpiaTopologyInfo))
        return kIOReturnBadArgument;
    NinpiaTopologyInfo t{};
    t.version = 1u;
    t.flags = 1u | ((fKmd->rings() && fKmd->rings()->gcReady()) ? 2u : 0u);
    t.vendor = ninpia::regs::kPciVendorAmd;
    t.device = fKmd->pciDeviceId();
    t.revision = fKmd->pciRevId();
    t.subvendor = fKmd->pciDevice() ? fKmd->pciDevice()->configRead16(0x2Cu) : 0u;
    t.subdevice = fKmd->pciDevice() ? fKmd->pciDevice()->configRead16(0x2Eu) : 0u;
    const ninpia::kmd::GpuCuTopology &topo = fKmd->gpuTopology();
    t.num_shader_engines = topo.numShaderEngines;
    t.num_shader_arrays_per_engine = topo.numShaderArraysPerSe;
    t.num_cu_per_sh = topo.numCuPerSh;
    t.num_rb_pipes = topo.numRbPipes;
    t.enabled_rb_pipes_mask = topo.enabledRbMask;
    t.cu_active_number = topo.activeCu;
    t.cu_bitmap[0][0] = topo.cuBitmap[0];
    t.cu_bitmap[0][1] = topo.cuBitmap[1];
    memcpy(a->structureOutput, &t, sizeof(t));
    a->structureOutputSize = sizeof(t);
    return kIOReturnSuccess;
}

IOReturn NinpiaKmdUserClient::handlePrivWriteReg(IOExternalMethodArguments *a) {
    if (!isRootClient()) return kIOReturnNotPrivileged;
    if (a->scalarInputCount < 2) return kIOReturnBadArgument;
    const uint32_t dw = static_cast<uint32_t>(a->scalarInput[0]);
    const uint32_t val = static_cast<uint32_t>(a->scalarInput[1]);
    const bool noRb = (a->scalarInputCount >= 3 && a->scalarInput[2] != 0);
    fKmd->wreg(dw, val);
    if (a->scalarOutputCount >= 1)
        a->scalarOutput[0] = noRb ? 0u : fKmd->rreg(dw);
    return kIOReturnSuccess;
}

IOReturn NinpiaKmdUserClient::handlePrivSmuMsg(IOExternalMethodArguments *a) {
    if (!isRootClient()) return kIOReturnNotPrivileged;
    if (a->scalarInputCount < 2 || a->scalarOutputCount < 2) return kIOReturnBadArgument;
    uint32_t resp = 0, after = 0;
    (void)fKmd->pm()->sendSmuMsg(static_cast<uint32_t>(a->scalarInput[0]),
                                 static_cast<uint32_t>(a->scalarInput[1]), &resp, &after);
    a->scalarOutput[0] = resp;
    a->scalarOutput[1] = after;
    return kIOReturnSuccess;
}

IOReturn NinpiaKmdUserClient::handlePrivVramRw(IOExternalMethodArguments *a) {
    if (!isRootClient()) return kIOReturnNotPrivileged;
    if (!fKmd->hasBar0() || a->scalarInputCount < 3) return kIOReturnBadArgument;
    const uint32_t op = static_cast<uint32_t>(a->scalarInput[0]);
    const uint64_t off = a->scalarInput[1];
    if ((off & 3ull) || off >= fKmd->bar0Length()) return kIOReturnBadArgument;
    if (op == 0u) {
        const uint32_t cnt = static_cast<uint32_t>(a->scalarInput[2]);
        if (cnt == 0 || cnt > 256u || off + cnt * 4ull > fKmd->bar0Length() ||
            !a->structureOutput || a->structureOutputSize < cnt * 4u)
            return kIOReturnBadArgument;
        fKmd->hdpInvalidate();
        __asm__ __volatile__("lfence" ::: "memory");
        volatile const uint32_t *src = reinterpret_cast<volatile const uint32_t *>(fKmd->bar0Virt() + off);
        uint32_t *dst = static_cast<uint32_t *>(a->structureOutput);
        for (uint32_t i = 0; i < cnt; i++) dst[i] = src[i];
        a->structureOutputSize = cnt * 4u;
        return kIOReturnSuccess;
    } else if (op == 1u) {
        *reinterpret_cast<volatile uint32_t *>(fKmd->bar0Virt() + off) = static_cast<uint32_t>(a->scalarInput[2]);
        __asm__ __volatile__("sfence" ::: "memory");
        fKmd->hdpFlush();
        return kIOReturnSuccess;
    } else if (op == 2u) {
        /* Bulk VRAM write (up to 4096 bytes per call) for MQD/GART/fw_shared setup */
        if (!a->structureInput || a->structureInputSize == 0 || a->structureInputSize > 4096u ||
            (a->structureInputSize & 3u) || off + a->structureInputSize > fKmd->bar0Length())
            return kIOReturnBadArgument;
        volatile uint32_t *dst = reinterpret_cast<volatile uint32_t *>(fKmd->bar0Virt() + off);
        const uint32_t *src = static_cast<const uint32_t *>(a->structureInput);
        const uint32_t cnt = static_cast<uint32_t>(a->structureInputSize >> 2);
        for (uint32_t i = 0; i < cnt; i++) dst[i] = src[i];
        __asm__ __volatile__("sfence" ::: "memory");
        fKmd->hdpFlush();
        return kIOReturnSuccess;
    }
    return kIOReturnBadArgument;
}

IOReturn NinpiaKmdUserClient::handlePrivDoorbell(IOExternalMethodArguments *a) {
    if (!isRootClient()) return kIOReturnNotPrivileged;
    if (!fKmd->hasDoorbell() || a->scalarInputCount < 3) return kIOReturnBadArgument;
    const uint64_t off = a->scalarInput[0];
    if ((off & 7ull) || off + 8ull > 0x200000ull) return kIOReturnBadArgument;
    const uint64_t val = (a->scalarInput[2] << 32) | (a->scalarInput[1] & 0xFFFFFFFFull);
    *reinterpret_cast<volatile uint64_t *>(fKmd->doorbellVirt() + off) = val;
    __asm__ __volatile__("mfence" ::: "memory");
    return kIOReturnSuccess;
}

IOReturn NinpiaKmdUserClient::handlePrivPspCtl(IOExternalMethodArguments *a) {
    if (!isRootClient()) return kIOReturnNotPrivileged;
    if (a->scalarInputCount < 2 || a->scalarOutputCount < 4) return kIOReturnBadArgument;
    uint64_t out[4] = {};
    const uint32_t op = static_cast<uint32_t>(a->scalarInput[0]);
    IOReturn r = kIOReturnBadArgument;
    if (op == 1u || op == 2u || op == 3u) {
        r = fKmd->fw()->ringControl(op, a->scalarInput[1], out);
    } else if (op == 4u && a->scalarInputCount >= 4) {
        r = fKmd->fw()->loadIpFirmware(static_cast<uint32_t>(a->scalarInput[1]),
                                       a->scalarInput[2], static_cast<uint32_t>(a->scalarInput[3]), out);
    } else if (op == 5u) {
        r = fKmd->fw()->setupTmr(a->scalarInput[1], out);
    } else if (op == 6u) {
        r = fKmd->fw()->autoloadRlc(out);
    } else if (op == 7u && a->scalarInputCount >= 8) {
        uint32_t w[6] = {
            static_cast<uint32_t>(a->scalarInput[2]), static_cast<uint32_t>(a->scalarInput[3]),
            static_cast<uint32_t>(a->scalarInput[4]), static_cast<uint32_t>(a->scalarInput[5]),
            static_cast<uint32_t>(a->scalarInput[6]), static_cast<uint32_t>(a->scalarInput[7]),
        };
        r = fKmd->fw()->submitRawCmd(static_cast<uint32_t>(a->scalarInput[1]), w, out);
    }
    for (int i = 0; i < 4; i++) a->scalarOutput[i] = out[i];
    return r;
}

IOReturn NinpiaKmdUserClient::handlePrivFwStage(IOExternalMethodArguments *a) {
    if (!isRootClient()) return kIOReturnNotPrivileged;
    if (a->scalarInputCount < 1 || !a->structureInput) return kIOReturnBadArgument;
    return fKmd->fw()->stageFirmwareChunk(a->scalarInput[0], a->structureInput,
                                          static_cast<uint32_t>(a->structureInputSize));
}

IOReturn NinpiaKmdUserClient::handlePrivAdoptRing(IOExternalMethodArguments *a) {
    if (!isRootClient()) return kIOReturnNotPrivileged;
    if (a->scalarInputCount < 6) return kIOReturnBadArgument;
    const uint64_t fword = a->scalarInput[5];
    const uint32_t qIdx = static_cast<uint32_t>(fword & 1ull);
    const uint64_t fenceOff = fword & ~7ull;
    return fKmd->rings()->adoptGcQueue(qIdx, a->scalarInput[0], static_cast<uint32_t>(a->scalarInput[1]),
                                       a->scalarInput[2], a->scalarInput[3], a->scalarInput[4], fenceOff);
}

IOReturn NinpiaKmdUserClient::handlePrivClaimGpu(IOExternalMethodArguments *a) {
    if (!isRootClient()) return kIOReturnNotPrivileged;
    if (a->scalarInputCount < 1) return kIOReturnBadArgument;
    fKmd->publishGpuReady(a->scalarInput[0] != 0);
    return kIOReturnSuccess;
}

IOReturn NinpiaKmdUserClient::handlePrivSysmem(IOExternalMethodArguments *a) {
    if (!isRootClient()) return kIOReturnNotPrivileged;
    if (!fLock || a->scalarInputCount < 2 || a->scalarOutputCount < 2) return kIOReturnBadArgument;
    const uint32_t op = static_cast<uint32_t>(a->scalarInput[0]);
    if (op == 1u) {
        const uint64_t sz = (a->scalarInput[1] + 4095ull) & ~4095ull;
        if (sz == 0 || sz > (16ull << 20)) return kIOReturnBadArgument;
        IOBufferMemoryDescriptor *nb = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, sz, 0x0000FFFFFFFFF000ull);
        if (!nb || nb->prepare() != kIOReturnSuccess) {
            OSSafeReleaseNULL(nb);
            return kIOReturnNoMemory;
        }
        bzero(nb->getBytesNoCopy(), sz);
        IOByteCount segLen = 0;
        const uint64_t pa = nb->getPhysicalSegment(0, &segLen);
        IOBufferMemoryDescriptor *oldBuf = nullptr;
        IOLockLock(fLock);
        oldBuf = fDebugSysBuf;
        fDebugSysBuf = nb;
        IOLockUnlock(fLock);
        if (oldBuf) { oldBuf->complete(); oldBuf->release(); }
        a->scalarOutput[0] = pa;
        a->scalarOutput[1] = sz;
        return kIOReturnSuccess;
    } else if (op == 4u) {
        IOBufferMemoryDescriptor *oldBuf = nullptr;
        IOLockLock(fLock);
        oldBuf = fDebugSysBuf;
        fDebugSysBuf = nullptr;
        IOLockUnlock(fLock);
        if (oldBuf) { oldBuf->complete(); oldBuf->release(); }
        a->scalarOutput[0] = 0;
        a->scalarOutput[1] = 0;
        return kIOReturnSuccess;
    }
    return kIOReturnUnsupported;
}

IOReturn NinpiaKmdUserClient::handlePrivAdoptVcn(IOExternalMethodArguments *a) {
    if (!isRootClient()) return kIOReturnNotPrivileged;
    if (a->scalarInputCount < 1) return kIOReturnBadArgument;
    return fKmd->rings()->adoptVcnRing(a->scalarInput[0] != 0);
}
