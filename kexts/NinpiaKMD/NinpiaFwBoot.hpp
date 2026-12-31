/*
 * NinpiaFwBoot.hpp — Clean-room AMD PSP 13.0.4 KM ring & firmware staging engine.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#ifndef NINPIA_FW_BOOT_HPP
#define NINPIA_FW_BOOT_HPP

#include <IOKit/IOLocks.h>
#include <IOKit/IOReturn.h>
#include <stdint.h>

class NinpiaKMD;

namespace ninpia::kmd {

class FwBootEngine {
public:
    explicit FwBootEngine(NinpiaKMD *kmd);
    ~FwBootEngine();

    bool init();
    void teardown();

    /* Privileged PSP KM ring & firmware upload ops */
    IOReturn ringControl(uint32_t op, uint64_t vramOff, uint64_t out[4]);
    IOReturn stageFirmwareChunk(uint64_t fwBufOff, const void *bytes, uint32_t len);
    IOReturn loadIpFirmware(uint32_t fwType, uint64_t fwBufOff, uint32_t fwSize, uint64_t out[4]);
    IOReturn setupTmr(uint64_t tmrSize, uint64_t out[4]);
    IOReturn autoloadRlc(uint64_t out[4]);
    IOReturn submitRawCmd(uint32_t cmdId, const uint32_t unionWords[6], uint64_t out[4]);

private:
    bool     waitTosReady(uint32_t timeoutMs) const;
    IOReturn runGpcomCmd(uint32_t cmdId, const uint32_t *unionWords, uint32_t nWords, uint64_t out[4]);

    NinpiaKMD *fKmd{nullptr};
    IOLock    *fLock{nullptr};
    uint64_t   fRingMc{0}, fRingOff{0};
    uint64_t   fCmdOff{0}, fCmdMc{0};
    uint64_t   fFenceOff{0}, fFenceMc{0};
    uint32_t   fFenceSeq{0};
    uint64_t   fTmrMc{0}, fTmrSize{0};
};

} /* namespace ninpia::kmd */

#endif /* NINPIA_FW_BOOT_HPP */
