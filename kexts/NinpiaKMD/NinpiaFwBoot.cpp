/*
 * NinpiaFwBoot.cpp — Clean-room AMD PSP 13.0.4 KM ring & firmware staging engine.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include "NinpiaFwBoot.hpp"
#include "NinpiaKmdService.hpp"
#include "ninpia/NinpiaAmdRegs.h"

#include <IOKit/IOLib.h>

namespace ninpia::kmd {

FwBootEngine::FwBootEngine(NinpiaKMD *kmd) : fKmd(kmd) {}
FwBootEngine::~FwBootEngine() { teardown(); }

bool FwBootEngine::init() {
    fLock = IOLockAlloc();
    return fLock != nullptr;
}

void FwBootEngine::teardown() {
    if (fLock) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
}

bool FwBootEngine::waitTosReady(uint32_t timeoutMs) const {
    if (!fKmd || !fKmd->hasMmio()) return false;
    const uint32_t iters = timeoutMs * 10u;
    for (uint32_t i = 0; i < iters; i++) {
        const uint32_t v = fKmd->rreg(ninpia::regs::kPspC2pMsg64);
        if ((v & 0x8000FFFFu) == 0x80000000u)
            return true;
        IODelay(100);
    }
    return false;
}

IOReturn FwBootEngine::ringControl(uint32_t op, uint64_t vramOff, uint64_t out[4]) {
    if (!fKmd || !fKmd->hasMmio() || !fKmd->hasBar0() || !fLock)
        return kIOReturnNotReady;
    bzero(out, sizeof(uint64_t) * 4);
    IOLockLock(fLock);
    IOReturn r = kIOReturnSuccess;
    if (op == 1u) { /* Create PSP KM ring */
        if (fRingMc != 0ull) {
            r = kIOReturnExclusiveAccess;
        } else if ((vramOff & 0xFFFull) || vramOff + ninpia::regs::kPspFenceRel + 0x1000ull > fKmd->bar0Length()) {
            r = kIOReturnBadArgument;
        } else {
            volatile uint32_t *ring = reinterpret_cast<volatile uint32_t *>(fKmd->bar0Virt() + vramOff);
            for (uint32_t i = 0; i < ninpia::regs::kPspRingBufBytes / 4u; i++)
                ring[i] = 0u;
            __asm__ __volatile__("sfence" ::: "memory");
            fKmd->hdpFlush();

            const uint64_t mc = fKmd->fbMcBase() + vramOff;
            fKmd->wreg(ninpia::regs::kPspC2pMsg69, static_cast<uint32_t>(mc));
            fKmd->wreg(ninpia::regs::kPspC2pMsg70, static_cast<uint32_t>(mc >> 32));
            fKmd->wreg(ninpia::regs::kPspC2pMsg71, ninpia::regs::kPspRingSizeReg);
            fKmd->wreg(ninpia::regs::kPspC2pMsg64, (2u << 16)); /* RING_TYPE_KM */
            if (!waitTosReady(1000u)) {
                r = kIOReturnTimeout;
            } else {
                fRingOff = vramOff;
                fRingMc = mc;
                fCmdOff = vramOff + ninpia::regs::kPspCmdBufRel;
                fCmdMc = mc + ninpia::regs::kPspCmdBufRel;
                fFenceOff = vramOff + ninpia::regs::kPspFenceRel;
                fFenceMc = mc + ninpia::regs::kPspFenceRel;
                fFenceSeq = 0u;
                out[0] = fKmd->rreg(ninpia::regs::kPspC2pMsg64);
                out[1] = fRingMc;
                out[3] = fKmd->rreg(ninpia::regs::kPspC2pMsg67);
            }
        }
    } else if (op == 2u) { /* Destroy KM ring */
        fKmd->wreg(ninpia::regs::kPspC2pMsg64, 0x00030000u);
        (void)waitTosReady(500u);
        fRingMc = fRingOff = 0ull;
        out[0] = fKmd->rreg(ninpia::regs::kPspC2pMsg64);
    } else { /* Status */
        out[0] = fKmd->rreg(ninpia::regs::kPspC2pMsg64);
        out[1] = fRingMc;
        out[3] = fKmd->rreg(ninpia::regs::kPspC2pMsg67);
    }
    IOLockUnlock(fLock);
    return r;
}

IOReturn FwBootEngine::stageFirmwareChunk(uint64_t fwBufOff, const void *bytes, uint32_t len) {
    if (!fKmd || !fKmd->hasBar0() || !bytes || len == 0 || len > 4096u || (fwBufOff & 3ull))
        return kIOReturnBadArgument;
    const uint64_t vramOff = ninpia::regs::kVramFwBufOff + fwBufOff;
    if (fwBufOff + len > ninpia::regs::kVramFwBufSize || vramOff + len > fKmd->bar0Length())
        return kIOReturnBadArgument;
    volatile uint8_t *dst = reinterpret_cast<volatile uint8_t *>(fKmd->bar0Virt() + vramOff);
    const uint8_t *src = static_cast<const uint8_t *>(bytes);
    for (uint32_t i = 0; i < len; i++)
        dst[i] = src[i];
    __asm__ __volatile__("sfence" ::: "memory");
    fKmd->hdpFlush();
    return kIOReturnSuccess;
}

IOReturn FwBootEngine::runGpcomCmd(uint32_t cmdId, const uint32_t *unionWords, uint32_t nWords, uint64_t out[4]) {
    if (!fKmd || !fKmd->hasBar0() || !fKmd->hasMmio() || !fRingMc)
        return kIOReturnNotReady;
    bzero(out, sizeof(uint64_t) * 4);
    volatile uint32_t *cmd = reinterpret_cast<volatile uint32_t *>(fKmd->bar0Virt() + fCmdOff);
    for (uint32_t i = 0; i < 256u; i++) cmd[i] = 0u;
    cmd[2] = cmdId;
    for (uint32_t i = 0; i < nWords && i < 6u; i++)
        cmd[ninpia::regs::kPspCmdUnionOffset / 4u + i] = unionWords[i];

    const uint32_t fval = ++fFenceSeq;
    volatile uint32_t *fence = reinterpret_cast<volatile uint32_t *>(fKmd->bar0Virt() + fFenceOff);
    *fence = 0u;

    const uint32_t wptrDw = fKmd->rreg(ninpia::regs::kPspC2pMsg67);
    const uint32_t bytePos = (wptrDw * 4u) & (ninpia::regs::kPspRingBufBytes - 1u);
    volatile uint32_t *frame = reinterpret_cast<volatile uint32_t *>(fKmd->bar0Virt() + fRingOff + bytePos);
    for (uint32_t i = 0; i < 16u; i++) frame[i] = 0u;
    frame[0] = static_cast<uint32_t>(fCmdMc);
    frame[1] = static_cast<uint32_t>(fCmdMc >> 32);
    frame[2] = 0u; /* cmd_buf_size left 0 for GPCOM per AMD psp_ring_cmd_submit */
    frame[3] = static_cast<uint32_t>(fFenceMc);
    frame[4] = static_cast<uint32_t>(fFenceMc >> 32);
    frame[5] = fval;

    __asm__ __volatile__("sfence" ::: "memory");
    fKmd->hdpFlush();
    fKmd->wreg(ninpia::regs::kPspC2pMsg67, ((bytePos + 64u) & (ninpia::regs::kPspRingBufBytes - 1u)) / 4u);

    uint32_t us = 0;
    for (uint32_t i = 0; i < 20000u; i++) {
        fKmd->hdpInvalidate();
        if (*fence == fval) break;
        IODelay(50);
        us += 50u;
    }
    fKmd->hdpInvalidate();
    __asm__ __volatile__("lfence" ::: "memory");
    out[0] = cmd[ninpia::regs::kPspRespOffset / 4u];
    out[1] = us;
    if (cmdId == ninpia::regs::kPspCmdLoadToc) {
        out[2] = cmd[ninpia::regs::kPspRespTmrSizeOffset / 4u];
        out[3] = 0ull;
    } else {
        out[2] = cmd[ninpia::regs::kPspRespFwAddrLoOffset / 4u];
        out[3] = cmd[ninpia::regs::kPspRespFwAddrHiOffset / 4u];
    }
    return (*fence == fval) ? kIOReturnSuccess : kIOReturnTimeout;
}

IOReturn FwBootEngine::loadIpFirmware(uint32_t fwType, uint64_t fwBufOff, uint32_t fwSize, uint64_t out[4]) {
    if (!fLock) return kIOReturnNotReady;
    IOLockLock(fLock);
    const uint64_t mc = fKmd->fbMcBase() + ninpia::regs::kVramFwBufOff + fwBufOff;
    /* struct psp_gfx_cmd_load_ip_fw: { fw_phy_addr_lo, fw_phy_addr_hi, fw_size, fw_type } */
    const uint32_t words[6] = {
        static_cast<uint32_t>(mc), static_cast<uint32_t>(mc >> 32), fwSize, fwType, 0u, 0u
    };
    IOReturn r = runGpcomCmd(ninpia::regs::kPspCmdLoadIpFw, words, 4u, out);
    IOLockUnlock(fLock);
    return r;
}

IOReturn FwBootEngine::setupTmr(uint64_t tmrSize, uint64_t out[4]) {
    if (!fLock || tmrSize == 0 || tmrSize > ninpia::regs::kVramTmrCap) return kIOReturnBadArgument;
    IOLockLock(fLock);
    const uint64_t mc = fKmd->fbMcBase() + ninpia::regs::kVramTmrOff;
    const uint32_t words[6] = {
        static_cast<uint32_t>(mc), static_cast<uint32_t>(mc >> 32), static_cast<uint32_t>(tmrSize), 0u, 0u, 0u
    };
    IOReturn r = runGpcomCmd(ninpia::regs::kPspCmdSetupTmr, words, 3u, out);
    if (r == kIOReturnSuccess) { fTmrMc = mc; fTmrSize = tmrSize; }
    IOLockUnlock(fLock);
    return r;
}

IOReturn FwBootEngine::autoloadRlc(uint64_t out[4]) {
    if (!fLock) return kIOReturnNotReady;
    IOLockLock(fLock);
    const uint32_t words[6] = {};
    IOReturn r = runGpcomCmd(ninpia::regs::kPspCmdAutoloadRlc, words, 0u, out);
    IOLockUnlock(fLock);
    return r;
}

IOReturn FwBootEngine::submitRawCmd(uint32_t cmdId, const uint32_t unionWords[6], uint64_t out[4]) {
    if (!fLock) return kIOReturnNotReady;
    IOLockLock(fLock);
    IOReturn r = runGpcomCmd(cmdId, unionWords, 6u, out);
    IOLockUnlock(fLock);
    return r;
}

} /* namespace ninpia::kmd */
