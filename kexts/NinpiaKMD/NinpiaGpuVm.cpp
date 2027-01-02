/*
 * NinpiaGpuVm.cpp — Clean-room 4-level AMD GFXHUB 3.0.3 & MMHUB 3.0.1 GPUVM implementation.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include "NinpiaGpuVm.hpp"
#include "NinpiaKmdService.hpp"
#include "NinpiaRings.hpp"
#include "NinpiaSmuPm.hpp"
#include "ninpia/NinpiaAmdRegs.h"

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <mach/vm_param.h>

extern "C" uint64_t max_mem;

namespace ninpia::kmd {

UmaPools GpuVmManager::umaPools() const {
    return computeUmaPools(max_mem, __atomic_load_n(&umaBudgetMb, __ATOMIC_RELAXED));
}

static inline void clflushRange(const void *addr, size_t len) {
    const uintptr_t start = reinterpret_cast<uintptr_t>(addr) & ~63ull;
    const uintptr_t end = reinterpret_cast<uintptr_t>(addr) + len;
    for (uintptr_t p = start; p < end; p += 64u)
        __asm__ __volatile__("clflush (%0)" :: "r"(p) : "memory");
    __asm__ __volatile__("sfence" ::: "memory");
}

GpuVmManager::GpuVmManager(NinpiaKMD *kmd) : fKmd(kmd) {}
GpuVmManager::~GpuVmManager() { teardown(); }

bool GpuVmManager::init() {
    fLock = IOLockAlloc();
    fTlbLock = IOLockAlloc();
    fMmTlbLock = IOLockAlloc();
    if (!fLock || !fTlbLock || !fMmTlbLock) return false;

    const PtPoolConfig ptCfg = computePtPoolConfig(umaPools().gttCap);
    fPtCap = ptCfg.maxPtPages;
    fPtHashSize = ptCfg.hashSize;
    fPtReclaimWatermark = ptCfg.reclaimWatermark;
    fPtCacheCap = ptCfg.cacheCap;

    fPtPool = static_cast<PtNode *>(IOMallocZero(sizeof(PtNode) * fPtCap));
    fPtHash = static_cast<uint16_t *>(IOMallocZero(sizeof(uint16_t) * fPtHashSize));
    fPtFreeCache = static_cast<CachedPt *>(IOMallocZero(sizeof(CachedPt) * fPtCacheCap));
    if (!fPtPool || !fPtHash || !fPtFreeCache) {
        teardown();
        return false;
    }

    fFaultPage = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, 4096u, 0x0000FFFFFFFFF000ull);
    if (fFaultPage) {
        if (fFaultPage->prepare() == kIOReturnSuccess) {
            bzero(fFaultPage->getBytesNoCopy(), 4096u);
            IOByteCount segLen = 0;
            fFaultPagePhys = fFaultPage->getPhysicalSegment(0, &segLen);
            clflushRange(fFaultPage->getBytesNoCopy(), 4096u);
        }
    }
    return true;
}

void GpuVmManager::teardown() {
    if (fLock) IOLockLock(fLock);
    for (uint32_t i = 0; i < kMaxClients; i++) {
        if (fClients[i].active) {
            PtRetireList &pr = fClients[i].pendingRetire;
            for (uint32_t r = 0; r < pr.count; r++) {
                if (pr.bufs[r]) {
                    pr.bufs[r]->complete();
                    pr.bufs[r]->release();
                    pr.bufs[r] = nullptr;
                }
            }
            pr = {};
            if (fClients[i].bos) {
                for (uint32_t h = 0; h < NINPIA_MAX_BOS; h++) {
                    if (fClients[i].bos[h].inUse && fClients[i].bos[h].mem) {
                        fClients[i].bos[h].mem->complete();
                        fClients[i].bos[h].mem->release();
                    }
                }
                IOFree(fClients[i].bos, sizeof(BoEntry) * NINPIA_MAX_BOS);
                fClients[i].bos = nullptr;
            }
            fClients[i].active = false;
        }
    }
    if (fPtPool) {
        for (uint32_t i = 0; i < fPtCap; i++) {
            if (fPtPool[i].inUse) {
                if (fPtPool[i].buf) {
                    fPtPool[i].buf->complete();
                    fPtPool[i].buf->release();
                }
                fPtPool[i] = {};
            }
        }
        IOFree(fPtPool, sizeof(PtNode) * fPtCap);
        fPtPool = nullptr;
    }
    if (fPtHash) {
        IOFree(fPtHash, sizeof(uint16_t) * fPtHashSize);
        fPtHash = nullptr;
    }
    if (fPtFreeCache) {
        for (uint32_t i = 0; i < fPtFreeCount; i++) {
            if (fPtFreeCache[i].buf) {
                fPtFreeCache[i].buf->complete();
                fPtFreeCache[i].buf->release();
            }
            fPtFreeCache[i] = {};
        }
        IOFree(fPtFreeCache, sizeof(CachedPt) * fPtCacheCap);
        fPtFreeCache = nullptr;
    }
    fPtFreeCount = 0;
    __atomic_store_n(&fPtUsed, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&fWiredBytes, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&fHostImportBytes, 0ull, __ATOMIC_RELAXED);
    if (fLock) IOLockUnlock(fLock);

    if (fFaultPage) {
        fFaultPage->complete();
        OSSafeReleaseNULL(fFaultPage);
        fFaultPagePhys = 0;
    }
    if (fMmTlbLock) {
        IOLockFree(fMmTlbLock);
        fMmTlbLock = nullptr;
    }
    if (fTlbLock) {
        IOLockFree(fTlbLock);
        fTlbLock = nullptr;
    }
    if (fLock) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
}

void GpuVmManager::ptHashInsertLocked(uint64_t pa, uint16_t idx) {
    if (!fPtHash || fPtHashSize == 0u) return;
    uint32_t b = ptHashBucket(pa, fPtHashSize);
    for (uint32_t n = 0; n < fPtHashSize; n++) {
        const uint32_t pos = (b + n) & (fPtHashSize - 1u);
        if (fPtHash[pos] == 0u) {
            fPtHash[pos] = idx;
            return;
        }
    }
}

void GpuVmManager::ptHashRemoveLocked(uint64_t pa, uint16_t idx) {
    if (!fPtHash || !fPtPool || fPtHashSize == 0u) return;
    uint32_t b = ptHashBucket(pa, fPtHashSize);
    for (uint32_t n = 0; n < fPtHashSize; n++) {
        const uint32_t pos = (b + n) & (fPtHashSize - 1u);
        if (fPtHash[pos] == 0u)
            return;
        if (fPtHash[pos] == idx) {
            /* Backward-shift deletion preserves open-addressed probe invariants with zero tombstones */
            uint32_t hole = pos;
            uint32_t cur = (hole + 1u) & (fPtHashSize - 1u);
            while (fPtHash[cur] != 0u) {
                const uint16_t moved = fPtHash[cur];
                const uint32_t ideal = ptHashBucket(fPtPool[moved].phys, fPtHashSize);
                const uint32_t distCur = (cur - ideal) & (fPtHashSize - 1u);
                const uint32_t distHole = (hole - ideal) & (fPtHashSize - 1u);
                if (distHole < distCur) {
                    fPtHash[hole] = moved;
                    hole = cur;
                }
                cur = (cur + 1u) & (fPtHashSize - 1u);
            }
            fPtHash[hole] = 0u;
            return;
        }
    }
}

int GpuVmManager::ptHashFindLocked(uint64_t pa) const {
    if (!fPtHash || !fPtPool || fPtHashSize == 0u) return 0;
    const uint32_t b = ptHashBucket(pa, fPtHashSize);
    for (uint32_t n = 0; n < fPtHashSize; n++) {
        const uint32_t pos = (b + n) & (fPtHashSize - 1u);
        const uint16_t idx = fPtHash[pos];
        if (idx == 0u)
            return 0;
        if (idx < fPtCap && fPtPool[idx].inUse && fPtPool[idx].phys == pa)
            return static_cast<int>(idx);
    }
    return 0;
}

uint32_t GpuVmManager::sweepEmptyPtsLocked(uint32_t maxReclaim, uint32_t protectA, uint32_t protectB) {
    if (!fPtPool || fPtCap <= 1u || maxReclaim == 0u)
        return 0u;
    uint32_t reclaimed = 0u;
    const uint32_t span = fPtCap - 1u;
    const uint32_t start = (fSweepPtCursor >= 1u && fSweepPtCursor < fPtCap) ? fSweepPtCursor : 1u;
    uint32_t visited = 0u;
    for (; visited < span && reclaimed < maxReclaim; visited++) {
        const uint32_t idx = 1u + ((start - 1u + visited) % span);
        const PtNode &leaf = fPtPool[idx];
        if (!leaf.inUse || leaf.level >= 3u || leaf.liveCount != 0u)
            continue;
        if (idx == protectA || idx == protectB)
            continue;
        const uint32_t cid = leaf.ownerClient;
        if (cid == 0u || cid >= kMaxClients)
            continue;
        ClientVm &c = fClients[cid];
        if (!c.active || c.closing || c.pendingRetire.count + 3u > PtRetireList::kCap)
            continue;
        const uint32_t p0 = leaf.parentIdx;
        const uint32_t s0 = leaf.parentSlot;
        if (p0 == 0u || p0 >= fPtCap || s0 >= 512u || !fPtPool[p0].inUse || fPtPool[p0].ownerClient != cid)
            continue;
        const uint64_t p0Ent = fPtPool[p0].entries[s0];
        if (!(p0Ent & ninpia::regs::kPteValid) || ((p0Ent & 0x0000FFFFFFFFF000ull) != leaf.phys))
            continue;

        if (c.lastGfxSeq > c.pendingRetire.retireGfxSeq) c.pendingRetire.retireGfxSeq = c.lastGfxSeq;
        if (c.lastCompSeq > c.pendingRetire.retireCompSeq) c.pendingRetire.retireCompSeq = c.lastCompSeq;
        if (c.lastVcnSeq > c.pendingRetire.retireVcnSeq) c.pendingRetire.retireVcnSeq = c.lastVcnSeq;
        c.tlbDirty = true;
        if (c.mmhubBound) c.mmTlbDirty = true;
        c.vmGen = ++fNextVmGen;

        /* Unlink empty leaf PT and optionally cascade upward to empty PDB0/PDB1 (never root or protected). */
        uint32_t cur = idx;
        for (uint32_t depth = 0u; depth < 3u; depth++) {
            const uint32_t pIdx = fPtPool[cur].parentIdx;
            const uint32_t pSlot = fPtPool[cur].parentSlot;
            if (pIdx == 0u || pIdx >= fPtCap || pSlot >= 512u || !fPtPool[pIdx].inUse || fPtPool[pIdx].ownerClient != cid)
                break;
            const uint64_t ent = fPtPool[pIdx].entries[pSlot];
            if (!(ent & ninpia::regs::kPteValid) || ((ent & 0x0000FFFFFFFFF000ull) != fPtPool[cur].phys))
                break;
            fPtPool[pIdx].entries[pSlot] = 0ull;
            if (fPtPool[pIdx].liveCount > 0u) fPtPool[pIdx].liveCount--;
            clflushRange(&fPtPool[pIdx].entries[pSlot], sizeof(uint64_t));
            detachPtPageLocked(static_cast<int>(cur), c.pendingRetire);
            reclaimed++;
            __atomic_fetch_add(&fPtSwept, 1ull, __ATOMIC_RELAXED);
            if (fPtPool[pIdx].liveCount != 0u || fPtPool[pIdx].level >= 3u ||
                pIdx == protectA || pIdx == protectB) {
                break;
            }
            cur = pIdx;
        }
    }
    fSweepPtCursor = 1u + ((start - 1u + visited) % span);
    return reclaimed;
}

int GpuVmManager::allocPtPage(uint32_t ownerClient, uint32_t protectA, uint32_t protectB) {
    if (!fPtPool || !fPtHash || !fPtFreeCache || fPtCap <= 1u)
        return -1;
    /* Proactively sweep zombie empty leaf PTs accumulated below watermark once pressure rises */
    if (fPtUsed >= fPtReclaimWatermark && fPtFreeCount == 0u) {
        (void)sweepEmptyPtsLocked(8u, protectA, protectB);
    }

    auto findSlot = [&]() -> uint32_t {
        for (uint32_t n = 0; n < fPtCap - 1u; n++) {
            const uint32_t cand = 1u + ((fNextPtCursor - 1u + n) % (fPtCap - 1u));
            if (!fPtPool[cand].inUse) {
                fNextPtCursor = (cand + 1u < fPtCap) ? (cand + 1u) : 1u;
                return cand;
            }
        }
        return 0u;
    };

    uint32_t slot = findSlot();
    if (slot == 0u) {
        /* Last-resort retroactive sweep before failing with kIOReturnNoMemory */
        if (sweepEmptyPtsLocked(64u, protectA, protectB) > 0u)
            slot = findSlot();
    }
    if (slot == 0u)
        return -1;

    /* Fast path: pop a pre-wired, pre-zeroed 4 KiB PT page from the persistent free-pool (~5 ns) */
    if (fPtFreeCount > 0u) {
        const CachedPt cp = fPtFreeCache[--fPtFreeCount];
        fPtFreeCache[fPtFreeCount] = {};
        fPtPool[slot] = {cp.buf, cp.entries, cp.phys, 0u, ownerClient, 0u, 0u, 0u, true};
        ptHashInsertLocked(cp.phys, static_cast<uint16_t>(slot));
        __atomic_fetch_add(&fPtUsed, 1ull, __ATOMIC_RELAXED);
        __atomic_fetch_add(&fPtCacheHits, 1ull, __ATOMIC_RELAXED);
        return static_cast<int>(slot);
    }

    IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, 4096u, 0x0000FFFFFFFFF000ull);
    if (!b) return -1;
    if (b->prepare() != kIOReturnSuccess) { b->release(); return -1; }
    void *va = b->getBytesNoCopy();
    bzero(va, 4096u);
    clflushRange(va, 4096u);
    IOByteCount segLen = 0;
    const uint64_t pa = b->getPhysicalSegment(0, &segLen);
    fPtPool[slot] = {b, static_cast<uint64_t *>(va), pa, 0u, ownerClient, 0u, 0u, 0u, true};
    ptHashInsertLocked(pa, static_cast<uint16_t>(slot));
    __atomic_fetch_add(&fPtUsed, 1ull, __ATOMIC_RELAXED);
    return static_cast<int>(slot);
}

void GpuVmManager::freePtPage(int idx) {
    if (!fPtPool || idx <= 0 || idx >= static_cast<int>(fPtCap) || !fPtPool[idx].inUse)
        return;
    const uint64_t pa = fPtPool[idx].phys;
    IOBufferMemoryDescriptor *buf = fPtPool[idx].buf;
    uint64_t *entries = fPtPool[idx].entries;
    ptHashRemoveLocked(pa, static_cast<uint16_t>(idx));
    fPtPool[idx] = {};
    if (fPtUsed > 0) __atomic_fetch_sub(&fPtUsed, 1ull, __ATOMIC_RELAXED);
    __atomic_fetch_add(&fPtReclaimed, 1ull, __ATOMIC_RELAXED);
    if (buf) {
        if (fPtFreeCache && fPtFreeCount < fPtCacheCap && entries && pa != 0ull) {
            bzero(entries, 4096u);
            clflushRange(entries, 4096u);
            fPtFreeCache[fPtFreeCount++] = {buf, entries, pa};
        } else {
            buf->complete();
            buf->release();
        }
    }
}

void GpuVmManager::detachPtPageLocked(int idx, PtRetireList &retire) {
    if (!fPtPool || idx <= 0 || idx >= static_cast<int>(fPtCap) || !fPtPool[idx].inUse)
        return;
    const uint64_t pa = fPtPool[idx].phys;
    IOBufferMemoryDescriptor *buf = fPtPool[idx].buf;
    ptHashRemoveLocked(pa, static_cast<uint16_t>(idx));
    fPtPool[idx] = {};
    if (fPtUsed > 0) __atomic_fetch_sub(&fPtUsed, 1ull, __ATOMIC_RELAXED);
    __atomic_fetch_add(&fPtReclaimed, 1ull, __ATOMIC_RELAXED);
    if (buf) {
        if (retire.count < PtRetireList::kCap) {
            const uint32_t s = retire.count++;
            retire.bufs[s] = buf;
            retire.ptPhys[s] = pa;
            retire.isPt[s] = true;
            retire.totalBytes += 4096ull;
            retire.tlbFlushed = false;
            retire.mmTlbFlushed = false;
        } else {
            buf->complete();
            buf->release();
        }
    }
}

void GpuVmManager::waitClientSeqs(uint64_t gfxSeq, uint64_t compSeq, uint64_t vcnSeq, uint64_t timeoutNs) const {
    if (!fKmd || !fKmd->rings()) return;
    if (gfxSeq > 0ull && fKmd->rings()->gfxSeqRetired() < gfxSeq) {
        (void)fKmd->rings()->waitSequence(gfxSeq, timeoutNs, nullptr, nullptr, /*interruptible=*/false);
    }
    if (compSeq > 0ull && fKmd->rings()->compSeqRetired() < compSeq) {
        (void)fKmd->rings()->waitSequence(compSeq, timeoutNs, nullptr, nullptr, /*interruptible=*/false);
    }
    if (vcnSeq > 0ull && fKmd->rings()->vcnSeqRetired() < vcnSeq) {
        (void)fKmd->rings()->waitSequence(vcnSeq, timeoutNs, nullptr, nullptr, /*interruptible=*/false);
    }
}

void GpuVmManager::releaseRetireList(PtRetireList &retire) {
    if (retire.count == 0u) {
        retire.totalBytes = 0ull;
        retire.retireGfxSeq = 0ull;
        retire.retireCompSeq = 0ull;
        retire.retireVcnSeq = 0ull;
        retire.tlbFlushed = false;
        retire.mmTlbFlushed = false;
        return;
    }
    CachedPt recycled[PtRetireList::kCap]{};
    uint32_t recCnt = 0u;
    for (uint32_t i = 0; i < retire.count; i++) {
        IOMemoryDescriptor *md = retire.bufs[i];
        retire.bufs[i] = nullptr;
        if (!md) continue;
        if (retire.isPt[i] && retire.ptPhys[i] != 0ull) {
            IOBufferMemoryDescriptor *b = static_cast<IOBufferMemoryDescriptor *>(md);
            uint64_t *va = static_cast<uint64_t *>(b->getBytesNoCopy());
            if (va && recCnt < PtRetireList::kCap) {
                /* Zero & clflush outside fLock so reusing this PT page costs ~5 ns under fLock */
                bzero(va, 4096u);
                clflushRange(va, 4096u);
                recycled[recCnt++] = {b, va, retire.ptPhys[i]};
                continue;
            }
        }
        md->complete();
        md->release();
    }
    if (recCnt > 0u) {
        uint32_t dropIdx = recCnt;
        if (fLock) {
            IOLockLock(fLock);
            uint32_t pushed = 0u;
            while (fPtFreeCache && pushed < recCnt && fPtFreeCount < fPtCacheCap) {
                fPtFreeCache[fPtFreeCount++] = recycled[pushed++];
            }
            dropIdx = pushed;
            IOLockUnlock(fLock);
        } else {
            dropIdx = 0u;
        }
        for (uint32_t i = dropIdx; i < recCnt; i++) {
            recycled[i].buf->complete();
            recycled[i].buf->release();
        }
    }
    retire.count = 0u;
    retire.totalBytes = 0ull;
    retire.retireGfxSeq = 0ull;
    retire.retireCompSeq = 0ull;
    retire.retireVcnSeq = 0ull;
    retire.tlbFlushed = false;
    retire.mmTlbFlushed = false;
}

void GpuVmManager::flushAndReleaseRetireList(PtRetireList &retire, uint32_t gfxVmid,
                                             uint32_t mmVmid, IOMemoryDescriptor *extraBo,
                                             uint64_t extraGfxSeq, uint64_t extraCompSeq,
                                             uint64_t extraVcnSeq) {
    const uint64_t needGfx  = (retire.retireGfxSeq > extraGfxSeq) ? retire.retireGfxSeq : extraGfxSeq;
    const uint64_t needComp = (retire.retireCompSeq > extraCompSeq) ? retire.retireCompSeq : extraCompSeq;
    const uint64_t needVcn  = (retire.retireVcnSeq > extraVcnSeq) ? retire.retireVcnSeq : extraVcnSeq;
    if (needGfx > 0ull || needComp > 0ull || needVcn > 0ull) {
        const uint64_t hangWaitNs =
            static_cast<uint64_t>((fKmd && fKmd->rings() && fKmd->rings()->hangTimeoutMs > 500)
                                      ? fKmd->rings()->hangTimeoutMs
                                      : 3000) * 1000000ull;
        waitClientSeqs(needGfx, needComp, needVcn, hangWaitNs);
    }
    if (retire.count > 0u || extraBo != nullptr) {
        if (gfxVmid >= kFirstVmid && gfxVmid < kFirstVmid + kNumVmids)
            flushGfxhubTlbEng17(gfxVmid);
        if (mmVmid >= kMmFirstVmid && mmVmid < kMmFirstVmid + kMmNumVmids)
            flushMmhubTlbEng17(mmVmid);
    }
    releaseRetireList(retire);
    if (extraBo) {
        extraBo->complete();
        extraBo->release();
    }
}

void GpuVmManager::endTlbFlushInFlight(uint32_t clientId, uint64_t clientEpoch, bool didGfx, bool didMm) {
    if (!fLock || (!didGfx && !didMm) || clientId == 0u || clientId >= kMaxClients)
        return;
    IOLockLock(fLock);
    ClientVm &c = fClients[clientId];
    if (c.active && c.clientEpoch == clientEpoch) {
        if (didGfx && c.gfxTlbInFlight > 0u) c.gfxTlbInFlight--;
        if (didMm && c.mmTlbInFlight > 0u)   c.mmTlbInFlight--;
    }
    IOLockUnlock(fLock);
}

uint32_t GpuVmManager::createClient() {
    if (!fLock) return 0u;
    IOLockLock(fLock);
    for (uint32_t i = 1; i < kMaxClients; i++) {
        if (!fClients[i].active) {
            BoEntry *bos = static_cast<BoEntry *>(IOMallocZero(sizeof(BoEntry) * NINPIA_MAX_BOS));
            if (!bos) { IOLockUnlock(fLock); return 0u; }
            int root = allocPtPage(i);
            if (root < 0) {
                IOFree(bos, sizeof(BoEntry) * NINPIA_MAX_BOS);
                IOLockUnlock(fLock);
                return 0u;
            }
            fPtPool[root].level = 3u;
            fPtPool[root].parentIdx = 0u;
            fPtPool[root].parentSlot = 0u;
            fClients[i] = {};
            fClients[i].active = true;
            fClients[i].rootPtIdx = static_cast<uint32_t>(root);
            fClients[i].clientEpoch = ++fNextClientEpoch;
            fClients[i].vmGen = ++fNextVmGen;
            fClients[i].bos = bos;
            IOLockUnlock(fLock);
            return i;
        }
    }
    IOLockUnlock(fLock);
    return 0u;
}

void GpuVmManager::destroyClient(uint32_t clientId) {
    if (!fLock || clientId == 0 || clientId >= kMaxClients) return;
    bool hadMmhub = false;
    IOLockLock(fLock);
    if (!fClients[clientId].active) {
        IOLockUnlock(fLock);
        return;
    }
    /* Fence off all new alloc/map/bind calls BEFORE waiting on in-flight GPU work. */
    fClients[clientId].closing = true;
    hadMmhub = fClients[clientId].mmhubBound;
    IOLockUnlock(fLock);

    /* Ensure any concurrent submitIbs() already holding fQueueLock/fVcnLock finishes
     * recordClientSeq() before we snapshot lastGcSeq / lastVcnSeq. */
    if (fKmd && fKmd->rings())
        fKmd->rings()->syncSubmitBarrier(hadMmhub);

    uint64_t waitGfx = 0ull, waitComp = 0ull, waitVcn = 0ull;
    IOLockLock(fLock);
    if (fClients[clientId].active) {
        waitGfx  = fClients[clientId].lastGfxSeq;
        waitComp = fClients[clientId].lastCompSeq;
        waitVcn  = fClients[clientId].lastVcnSeq;
        if (fClients[clientId].pendingRetire.retireGfxSeq > waitGfx)
            waitGfx = fClients[clientId].pendingRetire.retireGfxSeq;
        if (fClients[clientId].pendingRetire.retireCompSeq > waitComp)
            waitComp = fClients[clientId].pendingRetire.retireCompSeq;
        if (fClients[clientId].pendingRetire.retireVcnSeq > waitVcn)
            waitVcn = fClients[clientId].pendingRetire.retireVcnSeq;
    }
    IOLockUnlock(fLock);

    if (fKmd && fKmd->rings()) {
        const uint32_t hangMs = (fKmd->rings()->hangTimeoutMs > 500) ? static_cast<uint32_t>(fKmd->rings()->hangTimeoutMs) : 3000u;
        const uint64_t drainNs = static_cast<uint64_t>(hangMs + 1000u) * 1000000ull;
        waitClientSeqs(waitGfx, waitComp, waitVcn, drainNs);
        /* If a dying client still has a wedged GPU wave after full hang timeout, trigger
         * SQ_CMD hang recovery BEFORE unwiring its page tables and BO RAM! */
        const bool stillStuck =
            ((waitGfx > 0ull && fKmd->rings()->gfxSeqRetired() < waitGfx) ||
             (waitComp > 0ull && fKmd->rings()->compSeqRetired() < waitComp));
        if (stillStuck && !fKmd->isSleeping()) {
            fKmd->rings()->triggerHangRecovery();
            waitClientSeqs(waitGfx, waitComp, 0ull, 500000000ull);
        }
    }

    uint32_t boundGfxVmid = 0u;
    uint32_t boundMmVmid  = 0u;
    IOLockLock(fLock);
    ClientVm &c = fClients[clientId];
    if (c.active) {
        for (uint32_t v = 0; v < kNumVmids; v++) {
            if (fVmidOwner[v] == clientId) {
                boundGfxVmid = kFirstVmid + v;
                fVmidOwner[v] = 0u;
            }
        }
        for (uint32_t v = 0; v < kMmNumVmids; v++) {
            if (fMmVmidOwner[v] == clientId) {
                boundMmVmid = kMmFirstVmid + v;
                fMmVmidOwner[v] = 0u;
            }
        }
        c.boundVmid = 0u;
        c.boundMmVmid = 0u;
    }
    IOLockUnlock(fLock);

    if (boundGfxVmid >= kFirstVmid && fKmd && fKmd->rings())
        fKmd->rings()->invalidateVmidSeen(boundGfxVmid);

    /* Flush any hardware L1/L2 TLB references to this client's PTs/BOs BEFORE freeing backing memory */
    if (!fKmd || !fKmd->isSleeping()) {
        if (boundGfxVmid >= kFirstVmid)
            flushGfxhubTlbEng17(boundGfxVmid);
        if (boundMmVmid >= kMmFirstVmid)
            flushMmhubTlbEng17(boundMmVmid);
    }

    PtRetireList toRelease{};
    IOLockLock(fLock);
    if (c.active) {
        toRelease = c.pendingRetire;
        c.pendingRetire = {};
        c.lastGfxSeq = 0ull;
        c.lastCompSeq = 0ull;
        c.lastVcnSeq = 0ull;
        c.closing = false;
        if (c.bos) {
            for (uint32_t h = 1; h < NINPIA_MAX_BOS; h++) {
                if (c.bos[h].inUse && c.bos[h].mem) {
                    if (c.bos[h].hostImported) {
                        if (fHostImportBytes >= c.bos[h].size)
                            __atomic_fetch_sub(&fHostImportBytes, c.bos[h].size, __ATOMIC_RELAXED);
                    } else if (fWiredBytes >= c.bos[h].size) {
                        __atomic_fetch_sub(&fWiredBytes, c.bos[h].size, __ATOMIC_RELAXED);
                    }
                    c.bos[h].mem->complete();
                    c.bos[h].mem->release();
                }
            }
            IOFree(c.bos, sizeof(BoEntry) * NINPIA_MAX_BOS);
            c.bos = nullptr;
        }
        /* Reclaim EVERY page-table page (PDB2/PDB1/PDB0/leaf) owned by this client */
        if (fPtPool) {
            for (uint32_t p = 1; p < fPtCap; p++) {
                if (fPtPool[p].inUse && fPtPool[p].ownerClient == clientId)
                    freePtPage(static_cast<int>(p));
            }
        }
        c.rootPtIdx = 0;
        c.active = false;
    }
    IOLockUnlock(fLock);
    releaseRetireList(toRelease);
}

IOReturn GpuVmManager::allocBo(uint32_t clientId, uint64_t size, uint64_t domains, uint64_t flags,
                               uint32_t *handleOut, uint64_t *actualSizeOut, uint32_t *placedOut) {
    (void)domains;
    if (!fLock || clientId == 0 || clientId >= kMaxClients || size == 0)
        return kIOReturnBadArgument;
    const UmaPools pools = umaPools();
    if (size > pools.gttMaxBo)
        return kIOReturnNoMemory;
    const uint64_t alignedSize = (size + 4095ull) & ~4095ull;
    if (alignedSize == 0 || alignedSize > pools.gttMaxBo)
        return kIOReturnNoMemory;

    uint64_t nowNs = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
    bool triedContig = false;
    bool gotContig = false;
    IOBufferMemoryDescriptor *md = nullptr;

    IOLockLock(fLock);
    const bool overCap = (alignedSize > pools.sysWiredCap) ||
                         (fWiredBytes > pools.sysWiredCap - alignedSize);
    const uint64_t backoffUntil = fContigBackoffUntilNs;
    IOLockUnlock(fLock);
    if (overCap) {
        __atomic_fetch_add(&fWiredCapHits, 1ull, __ATOMIC_RELAXED);
        __atomic_fetch_add(&fBoNoMem, 1ull, __ATOMIC_RELAXED);
        return kIOReturnNoMemory;
    }

    if (shouldTryContigBo(__atomic_load_n(&boContigEnabled, __ATOMIC_RELAXED) != 0,
                          alignedSize,
                          __atomic_load_n(&boContigMaxKb, __ATOMIC_RELAXED),
                          nowNs, backoffUntil)) {
        triedContig = true;
        const uint64_t t0 = mach_absolute_time();
        md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared | kIOMemoryPhysicallyContiguous,
            alignedSize, 0x0000FFFFFFFF0000ull);
        uint64_t dtNs = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - t0, &dtNs);
        IOLockLock(fLock);
        const auto outcome = evaluateContigAttempt(md != nullptr, dtNs, nowNs + dtNs, fContigStreak);
        fContigStreak = outcome.nextStreak;
        if (outcome.tripped)
            fContigBackoffUntilNs = outcome.backoffUntilNs;
        if (md) {
            gotContig = true;
            __atomic_fetch_add(&fContigOk, 1ull, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&fContigFb, 1ull, __ATOMIC_RELAXED);
        }
        IOLockUnlock(fLock);
    }

    if (!md) {
        md = IOBufferMemoryDescriptor::withOptions(
            kIODirectionInOut | kIOMemoryKernelUserShared, alignedSize, 4096u);
    }
    if (!md) {
        __atomic_fetch_add(&fBoNoMem, 1ull, __ATOMIC_RELAXED);
        return kIOReturnNoMemory;
    }
    if (md->prepare() != kIOReturnSuccess) {
        md->release();
        __atomic_fetch_add(&fBoNoMem, 1ull, __ATOMIC_RELAXED);
        return kIOReturnNoMemory;
    }
    bzero(md->getBytesNoCopy(), alignedSize);

    IOLockLock(fLock);
    ClientVm &c = fClients[clientId];
    if (!c.active || c.closing || !c.bos) {
        IOLockUnlock(fLock);
        md->complete();
        md->release();
        return kIOReturnNotOpen;
    }
    uint32_t handle = 0;
    const uint32_t boSpan = NINPIA_MAX_BOS - 1u;
    const uint32_t startCur = (c.nextBoCursor >= 1u && c.nextBoCursor < NINPIA_MAX_BOS) ? c.nextBoCursor : 1u;
    for (uint32_t n = 0; n < boSpan; n++) {
        const uint32_t h = 1u + ((startCur - 1u + n) % boSpan);
        if (!c.bos[h].inUse) {
            c.bos[h] = {};
            c.bos[h].mem = md;
            c.bos[h].size = alignedSize;
            c.bos[h].flags = static_cast<uint32_t>(flags);
            c.bos[h].contiguous = gotContig;
            c.bos[h].inUse = true;
            __atomic_fetch_add(&fWiredBytes, alignedSize, __ATOMIC_RELAXED);
            c.nextBoCursor = (h + 1u < NINPIA_MAX_BOS) ? (h + 1u) : 1u;
            handle = h;
            break;
        }
    }
    IOLockUnlock(fLock);

    if (handle == 0) {
        md->complete();
        md->release();
        __atomic_fetch_add(&fBoNoRes, 1ull, __ATOMIC_RELAXED);
        return kIOReturnNoResources;
    }
    if (handleOut) *handleOut = handle;
    if (actualSizeOut) *actualSizeOut = alignedSize;
    if (placedOut) {
        *placedOut = NINPIA_PLACED_CPU_MAP | NINPIA_PLACED_ZEROED | (gotContig ? NINPIA_PLACED_CONTIG : 0u);
    }
    (void)triedContig;
    return kIOReturnSuccess;
}

IOReturn GpuVmManager::importHostBo(uint32_t clientId, task_t task, uint64_t hostVa, uint64_t size,
                                    uint64_t flags, uint32_t *handleOut, uint64_t *actualSizeOut,
                                    uint32_t *placedOut) {
    if (!fLock || !task || clientId == 0 || clientId >= kMaxClients || size == 0 || (hostVa & 4095ull) != 0)
        return kIOReturnBadArgument;
    const UmaPools pools = umaPools();
    if (size > pools.gttMaxBo)
        return kIOReturnNoMemory;
    const uint64_t alignedSize = (size + 4095ull) & ~4095ull;
    if (alignedSize == 0 || alignedSize > pools.gttMaxBo)
        return kIOReturnNoMemory;
    bool readOnly = (flags & NINPIA_BO_F_READONLY) != 0;
    IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(
        hostVa, alignedSize, readOnly ? kIODirectionOut : kIODirectionInOut, task);
    if (!md) return kIOReturnBadArgument;
    if (md->prepare() != kIOReturnSuccess) {
        md->release();
        if (!readOnly) {
            /* Retry read-only for immutable host text/const mappings */
            readOnly = true;
            md = IOMemoryDescriptor::withAddressRange(hostVa, alignedSize, kIODirectionOut, task);
            if (!md || md->prepare() != kIOReturnSuccess) {
                if (md) md->release();
                return kIOReturnNoMemory;
            }
        } else {
            return kIOReturnNoMemory;
        }
    }

    IOLockLock(fLock);
    ClientVm &c = fClients[clientId];
    if (!c.active || c.closing || !c.bos) {
        IOLockUnlock(fLock);
        md->complete();
        md->release();
        return kIOReturnNotOpen;
    }
    uint32_t handle = 0;
    const uint32_t boSpan = NINPIA_MAX_BOS - 1u;
    const uint32_t startCur = (c.nextBoCursor >= 1u && c.nextBoCursor < NINPIA_MAX_BOS) ? c.nextBoCursor : 1u;
    for (uint32_t n = 0; n < boSpan; n++) {
        const uint32_t h = 1u + ((startCur - 1u + n) % boSpan);
        if (!c.bos[h].inUse) {
            c.bos[h] = {};
            c.bos[h].mem = md;
            c.bos[h].size = alignedSize;
            c.bos[h].flags = static_cast<uint32_t>(flags);
            c.bos[h].hostImported = true;
            c.bos[h].readOnly = readOnly;
            c.bos[h].inUse = true;
            __atomic_fetch_add(&fHostImportBytes, alignedSize, __ATOMIC_RELAXED);
            c.nextBoCursor = (h + 1u < NINPIA_MAX_BOS) ? (h + 1u) : 1u;
            handle = h;
            break;
        }
    }
    IOLockUnlock(fLock);
    if (!handle) {
        md->complete();
        md->release();
        return kIOReturnNoResources;
    }
    if (handleOut) *handleOut = handle;
    if (actualSizeOut) *actualSizeOut = alignedSize;
    if (placedOut) *placedOut = NINPIA_PLACED_CPU_MAP;
    return kIOReturnSuccess;
}

void GpuVmManager::unmapRangeLocked(ClientVm &c, uint64_t &gpuVa, uint64_t &remBytes,
                                    PtRetireList &retire) {
    if (!c.active || c.rootPtIdx == 0 || (gpuVa & 4095ull) || (remBytes & 4095ull) || remBytes == 0)
        return;
    auto findChild = [&](uint32_t parentIdx, uint32_t slot) -> int {
        const uint64_t ent = fPtPool[parentIdx].entries[slot];
        if (!(ent & ninpia::regs::kPteValid)) return 0;
        const uint64_t pa = ent & 0x0000FFFFFFFFF000ull;
        return ptHashFindLocked(pa);
    };
    while (remBytes > 0) {
        if (retire.count + 3u > PtRetireList::kCap)
            return; /* Caller flushes TLB + frees batch, then resumes from updated gpuVa/remBytes */
        const uint32_t i2 = static_cast<uint32_t>((gpuVa >> 39) & 0x1FFu);
        const uint32_t i1 = static_cast<uint32_t>((gpuVa >> 30) & 0x1FFu);
        const uint32_t i0 = static_cast<uint32_t>((gpuVa >> 21) & 0x1FFu);
        const uint32_t il = static_cast<uint32_t>((gpuVa >> 12) & 0x1FFu);
        const uint32_t leafRoom = 512u - il;
        const uint64_t remPages = remBytes >> 12;
        const uint32_t batchPages = (remPages > leafRoom) ? leafRoom : static_cast<uint32_t>(remPages);

        const int p1 = findChild(c.rootPtIdx, i2);
        const int p0 = p1 ? findChild(static_cast<uint32_t>(p1), i1) : 0;
        const int pt = p0 ? findChild(static_cast<uint32_t>(p0), i0) : 0;
        if (pt > 0) {
            PtNode &leaf = fPtPool[pt];
            uint32_t fStart = il, fEnd = il + batchPages;
            (void)stripLeafFragOverlaps(leaf.entries, il, batchPages,
                                        ninpia::regs::kPteValid, ninpia::regs::kPteFragShift,
                                        &fStart, &fEnd);
            for (uint32_t d = 0; d < batchPages; d++) {
                if (leaf.entries[il + d] & ninpia::regs::kPteValid) {
                    leaf.entries[il + d] = 0ull;
                    if (leaf.liveCount > 0) leaf.liveCount--;
                }
            }
            clflushRange(&leaf.entries[fStart], static_cast<size_t>(fEnd - fStart) * sizeof(uint64_t));
            if (leaf.liveCount == 0u && p0 > 0 && shouldReclaimEmptyPt(fPtUsed, fPtReclaimWatermark)) {
                if (c.lastGfxSeq > retire.retireGfxSeq) retire.retireGfxSeq = c.lastGfxSeq;
                if (c.lastCompSeq > retire.retireCompSeq) retire.retireCompSeq = c.lastCompSeq;
                if (c.lastVcnSeq > retire.retireVcnSeq) retire.retireVcnSeq = c.lastVcnSeq;
                fPtPool[p0].entries[i0] = 0ull;
                if (fPtPool[p0].liveCount > 0) fPtPool[p0].liveCount--;
                clflushRange(&fPtPool[p0].entries[i0], sizeof(uint64_t));
                detachPtPageLocked(pt, retire);
                if (fPtPool[p0].liveCount == 0u && p1 > 0) {
                    fPtPool[p1].entries[i1] = 0ull;
                    if (fPtPool[p1].liveCount > 0) fPtPool[p1].liveCount--;
                    clflushRange(&fPtPool[p1].entries[i1], sizeof(uint64_t));
                    detachPtPageLocked(p0, retire);
                    if (fPtPool[p1].liveCount == 0u) {
                        fPtPool[c.rootPtIdx].entries[i2] = 0ull;
                        if (fPtPool[c.rootPtIdx].liveCount > 0) fPtPool[c.rootPtIdx].liveCount--;
                        clflushRange(&fPtPool[c.rootPtIdx].entries[i2], sizeof(uint64_t));
                        detachPtPageLocked(p1, retire);
                    }
                }
            }
        }
        const uint64_t stepBytes = static_cast<uint64_t>(batchPages) << 12;
        gpuVa += stepBytes;
        remBytes -= stepBytes;
    }
}

IOReturn GpuVmManager::freeBo(uint32_t clientId, uint32_t handle) {
    if (!fLock || clientId == 0 || clientId >= kMaxClients || handle == 0 || handle >= NINPIA_MAX_BOS)
        return kIOReturnBadArgument;

    IOMemoryDescriptor *md = nullptr;
    BoMapRange mapsCopy[kMaxBoMaps]{};
    uint32_t mapCount = 0u;
    bool wasMapped = false;
    bool hasUntracked = false;
    bool isHostImported = false;
    bool hadMmhub = false;
    bool wasDirtyBefore = false;
    uint64_t origEpoch = 0ull;
    uint64_t waitGfx = 0ull, waitComp = 0ull, waitVcn = 0ull;
    uint32_t boundGfxVmid = 0u;
    uint32_t boundMmVmid = 0u;

    /* Unlink BO handle FIRST under fLock so no concurrent mapVa()/freeBo() can race on it,
     * then drain in-flight GPU work BEFORE unmapping PTEs or unwiring host RAM. */
    IOLockLock(fLock);
    ClientVm &c = fClients[clientId];
    if (c.active && !c.closing && c.bos && c.bos[handle].inUse && !c.bos[handle].freeing) {
        origEpoch = c.clientEpoch;
        waitGfx  = c.lastGfxSeq;
        waitComp = c.lastCompSeq;
        waitVcn  = c.lastVcnSeq;
        hadMmhub = c.mmhubBound;
        wasDirtyBefore = c.tlbDirty;
        for (uint32_t m = 0; m < kMaxBoMaps; m++) {
            if (c.bos[handle].maps[m].mapSize > 0)
                mapsCopy[mapCount++] = c.bos[handle].maps[m];
        }
        wasMapped = (mapCount > 0u) || c.bos[handle].everMapped;
        hasUntracked = c.bos[handle].hasUntrackedMaps;
        isHostImported = c.bos[handle].hostImported;
        md = c.bos[handle].mem;
        const uint64_t boBytes = c.bos[handle].size;
        if (c.bos[handle].hostImported) {
            if (fHostImportBytes >= boBytes)
                __atomic_fetch_sub(&fHostImportBytes, boBytes, __ATOMIC_RELAXED);
        } else if (fWiredBytes >= boBytes) {
            __atomic_fetch_sub(&fWiredBytes, boBytes, __ATOMIC_RELAXED);
        }
        c.bos[handle] = {};
        if (handle < c.nextBoCursor)
            c.nextBoCursor = handle;
    }
    IOLockUnlock(fLock);
    if (!md) return kIOReturnNotFound;
    const uint64_t mdBytes = md->getLength();

    const uint64_t hangWaitNs =
        static_cast<uint64_t>((fKmd && fKmd->rings() && fKmd->rings()->hangTimeoutMs > 500)
                                  ? fKmd->rings()->hangTimeoutMs
                                  : 3000) * 1000000ull;

    if (wasMapped)
        waitClientSeqs(waitGfx, waitComp, waitVcn, hangWaitNs);

    /* Unmap all tracked GPUVM PTEs referencing this BO. */
    for (uint32_t m = 0; m < mapCount; m++) {
        uint64_t curVa = mapsCopy[m].gpuVa;
        uint64_t rem   = mapsCopy[m].mapSize;
        while (rem > 0) {
            PtRetireList overflowRetire{};
            uint64_t ovEpoch = 0ull;
            uint32_t ovGfxVmid = 0u, ovMmVmid = 0u;
            IOLockLock(fLock);
            if (!c.active || c.clientEpoch != origEpoch) {
                IOLockUnlock(fLock);
                break;
            }
            const uint64_t prevRem = rem;
            unmapRangeLocked(c, curVa, rem, c.pendingRetire);
            /* Mark TLBs dirty & bump vmGen in the SAME lock acquisition as PTE unmap so no
             * concurrent submitIbs() can skip ENG17 TLB flush before step 5 completes! */
            c.tlbDirty = true;
            if (c.mmhubBound) {
                c.mmTlbDirty = true;
                hadMmhub = true;
            }
            c.vmGen = ++fNextVmGen;
            c.pendingRetire.tlbFlushed = false;
            c.pendingRetire.mmTlbFlushed = false;
            if (rem > 0 && c.pendingRetire.count > 0u) {
                overflowRetire = c.pendingRetire;
                c.pendingRetire = {};
                ovEpoch = c.clientEpoch;
                ovGfxVmid = (c.boundVmid >= kFirstVmid && fVmidOwner[c.boundVmid - kFirstVmid] == clientId)
                                ? c.boundVmid : 0u;
                ovMmVmid  = (c.mmhubBound && c.boundMmVmid >= kMmFirstVmid &&
                             fMmVmidOwner[c.boundMmVmid - kMmFirstVmid] == clientId)
                                ? c.boundMmVmid : 0u;
                if (ovGfxVmid != 0u) { c.tlbDirty = false; c.gfxTlbInFlight++; }
                if (ovMmVmid != 0u)  { c.mmTlbDirty = false; c.mmTlbInFlight++; }
            }
            IOLockUnlock(fLock);
            if (overflowRetire.count > 0u) {
                flushAndReleaseRetireList(overflowRetire, ovGfxVmid, ovMmVmid, nullptr);
                endTlbFlushInFlight(clientId, ovEpoch, ovGfxVmid != 0u, ovMmVmid != 0u);
            } else if (rem == prevRem && rem > 0) {
                break;
            }
        }
    }

    /* Post-unmap submit barrier + re-wait: closes the window where a concurrent submitIbs()
     * passed flushTlbIfDirty() while this BO's PTEs were still live, guaranteeing zero GPU
     * waves can still access these physical pages before we flush TLBs or unwire RAM! */
    uint64_t postGfx = waitGfx, postComp = waitComp, postVcn = waitVcn;
    if (wasMapped) {
        if (fKmd && fKmd->rings())
            fKmd->rings()->syncSubmitBarrier(hadMmhub || mmhubEnabled());
        IOLockLock(fLock);
        if (c.active && c.clientEpoch == origEpoch) {
            postGfx  = c.lastGfxSeq;
            postComp = c.lastCompSeq;
            postVcn  = c.lastVcnSeq;
        }
        IOLockUnlock(fLock);
        if (postGfx > waitGfx || postComp > waitComp || postVcn > waitVcn)
            waitClientSeqs(postGfx, postComp, postVcn, hangWaitNs);
    }

    PtRetireList immediateRetire{};
    bool needImmediateFlush = false;
    bool mdDeferred = false;
    uint64_t flushEpoch = 0ull;
    IOLockLock(fLock);
    if (c.active && c.clientEpoch == origEpoch) {
        boundGfxVmid = (c.boundVmid >= kFirstVmid && fVmidOwner[c.boundVmid - kFirstVmid] == clientId)
                           ? c.boundVmid : 0u;
        boundMmVmid  = (c.mmhubBound && c.boundMmVmid >= kMmFirstVmid &&
                        fMmVmidOwner[c.boundMmVmid - kMmFirstVmid] == clientId)
                           ? c.boundMmVmid : 0u;
        const bool effGfxDirty = c.tlbDirty || (c.gfxTlbInFlight > 0u);
        const bool effMmDirty  = c.mmTlbDirty || (c.mmTlbInFlight > 0u);
        const bool needTlbSync = boNeedsTlbSyncOnFree(
            mapCount, wasMapped, hasUntracked, effGfxDirty, effMmDirty);
        if (needTlbSync) {
            if (c.mmhubBound) c.mmTlbDirty = true;
            if (mapCount > 0u || hasUntracked)
                c.vmGen = ++fNextVmGen;
            if (postGfx > c.pendingRetire.retireGfxSeq) c.pendingRetire.retireGfxSeq = postGfx;
            if (postComp > c.pendingRetire.retireCompSeq) c.pendingRetire.retireCompSeq = postComp;
            if (postVcn > c.pendingRetire.retireVcnSeq) c.pendingRetire.retireVcnSeq = postVcn;
            const bool sleeping = (fKmd && fKmd->isSleeping());
            if (canDeferBoRetire(__atomic_load_n(&tlbDeferEnabled, __ATOMIC_RELAXED) != 0, sleeping,
                                 isHostImported, hasUntracked,
                                 c.pendingRetire.count, PtRetireList::kCap,
                                 c.pendingRetire.totalBytes, mdBytes, kMaxRetireBytes)) {
                if (wasDirtyBefore || (c.pendingRetire.count > 0u))
                    __atomic_fetch_add(&fTlbCoalesced, 1u, __ATOMIC_RELAXED);
                else
                    __atomic_fetch_add(&fTlbDeferred, 1u, __ATOMIC_RELAXED);
                c.tlbDirty = true;
                const uint32_t s = c.pendingRetire.count++;
                c.pendingRetire.bufs[s] = md;
                c.pendingRetire.ptPhys[s] = 0ull;
                c.pendingRetire.isPt[s] = false;
                c.pendingRetire.totalBytes += mdBytes;
                c.pendingRetire.tlbFlushed = false;
                c.pendingRetire.mmTlbFlushed = false;
                mdDeferred = true;
            } else if (!sleeping) {
                needImmediateFlush = true;
                flushEpoch = c.clientEpoch;
                immediateRetire = c.pendingRetire;
                c.pendingRetire = {};
                if (boundGfxVmid != 0u) { c.tlbDirty = false; c.gfxTlbInFlight++; }
                if (boundMmVmid != 0u)  { c.mmTlbDirty = false; c.mmTlbInFlight++; }
            } else {
                c.tlbDirty = true;
                if (c.mmhubBound) c.mmTlbDirty = true;
            }
        }
    }
    IOLockUnlock(fLock);

    if (needImmediateFlush) {
        flushAndReleaseRetireList(immediateRetire, boundGfxVmid, boundMmVmid, md, postGfx, postComp, postVcn);
        endTlbFlushInFlight(clientId, flushEpoch, boundGfxVmid != 0u, boundMmVmid != 0u);
    } else if (!mdDeferred) {
        md->complete();
        md->release();
    }
    return kIOReturnSuccess;
}

IOMemoryDescriptor *GpuVmManager::retainBoMemory(uint32_t clientId, uint32_t handle) {
    if (!fLock || clientId == 0 || clientId >= kMaxClients || handle == 0 || handle >= NINPIA_MAX_BOS)
        return nullptr;
    IOMemoryDescriptor *md = nullptr;
    IOLockLock(fLock);
    ClientVm &c = fClients[clientId];
    if (c.active && c.bos && c.bos[handle].inUse && !c.bos[handle].freeing && c.bos[handle].mem) {
        md = c.bos[handle].mem;
        md->retain();
    }
    IOLockUnlock(fLock);
    return md;
}

IOReturn GpuVmManager::freeBoBatch(uint32_t clientId, const uint32_t *handles, uint32_t count,
                                   uint32_t *completedOut) {
    if (completedOut) *completedOut = 0u;
    if (!fLock || !handles || clientId == 0 || clientId >= kMaxClients ||
        count == 0u || count > NINPIA_VM_BATCH_MAX) {
        return kIOReturnBadArgument;
    }

    uint32_t validHandles[NINPIA_VM_BATCH_MAX]{};
    uint32_t nValid = 0u;
    bool anyMapped = false;
    bool hadMmhub = false;
    bool wasDirtyBefore = false;
    uint64_t origEpoch = 0ull;
    uint64_t waitGfx = 0ull, waitComp = 0ull, waitVcn = 0ull;

    /* 1. Single fLock pass: mark valid BOs as freeing=true so no concurrent free/map/mmap races. */
    IOLockLock(fLock);
    ClientVm &c = fClients[clientId];
    if (!c.active || c.closing || !c.bos) {
        IOLockUnlock(fLock);
        return kIOReturnNotOpen;
    }
    origEpoch = c.clientEpoch;
    waitGfx  = c.lastGfxSeq;
    waitComp = c.lastCompSeq;
    waitVcn  = c.lastVcnSeq;
    hadMmhub = c.mmhubBound;
    wasDirtyBefore = c.tlbDirty;
    for (uint32_t i = 0u; i < count; i++) {
        const uint32_t h = handles[i];
        if (h == 0u || h >= NINPIA_MAX_BOS || !c.bos[h].inUse || c.bos[h].freeing)
            continue;
        c.bos[h].freeing = true;
        validHandles[nValid++] = h;
        if (c.bos[h].everMapped || c.bos[h].hasUntrackedMaps) {
            anyMapped = true;
        } else {
            for (uint32_t m = 0u; m < kMaxBoMaps; m++) {
                if (c.bos[h].maps[m].mapSize > 0ull) {
                    anyMapped = true;
                    break;
                }
            }
        }
    }
    IOLockUnlock(fLock);

    if (nValid == 0u)
        return kIOReturnSuccess;

    const uint64_t hangWaitNs =
        static_cast<uint64_t>((fKmd && fKmd->rings() && fKmd->rings()->hangTimeoutMs > 500)
                                  ? fKmd->rings()->hangTimeoutMs
                                  : 3000) * 1000000ull;

    /* 2. Single pre-unmap GPU fence drain covering the entire batch. */
    if (anyMapped)
        waitClientSeqs(waitGfx, waitComp, waitVcn, hangWaitNs);

    /* 3. Unmap all tracked GPUVM ranges and detach IOMemoryDescriptors under fLock. */
    IOMemoryDescriptor *mds[NINPIA_VM_BATCH_MAX]{};
    uint64_t mdBytes[NINPIA_VM_BATCH_MAX]{};
    bool mdWasMapped[NINPIA_VM_BATCH_MAX]{};
    bool mdUntracked[NINPIA_VM_BATCH_MAX]{};
    bool mdHostImported[NINPIA_VM_BATCH_MAX]{};
    uint32_t mdMapCount[NINPIA_VM_BATCH_MAX]{};
    uint32_t nDetached = 0u;

    IOLockLock(fLock);
    if (!c.active || c.clientEpoch != origEpoch || !c.bos) {
        /* destroyClient() already tore down all c.bos[] cleanly while we waited. */
        IOLockUnlock(fLock);
        return kIOReturnNotOpen;
    }
    for (uint32_t i = 0u; i < nValid; i++) {
        const uint32_t h = validHandles[i];
        if (!c.active || c.clientEpoch != origEpoch || !c.bos || !c.bos[h].inUse)
            continue;
        uint32_t mcnt = 0u;
        for (uint32_t m = 0u; m < kMaxBoMaps; m++) {
            uint64_t curVa = c.bos[h].maps[m].gpuVa;
            uint64_t rem   = c.bos[h].maps[m].mapSize;
            if (rem == 0ull) continue;
            mcnt++;
            c.bos[h].maps[m] = {};
            while (rem > 0ull) {
                const uint64_t prevRem = rem;
                unmapRangeLocked(c, curVa, rem, c.pendingRetire);
                /* Mark TLBs dirty & bump vmGen immediately under fLock after PTE unmap so no
                 * concurrent submitIbs() can skip ENG17 TLB flush before step 5 finishes. */
                c.tlbDirty = true;
                if (c.mmhubBound) {
                    c.mmTlbDirty = true;
                    hadMmhub = true;
                }
                c.vmGen = ++fNextVmGen;
                c.pendingRetire.tlbFlushed = false;
                c.pendingRetire.mmTlbFlushed = false;
                if (rem > 0ull && c.pendingRetire.count > 0u) {
                    PtRetireList overflowRetire = c.pendingRetire;
                    c.pendingRetire = {};
                    const uint32_t bg = (c.boundVmid >= kFirstVmid && fVmidOwner[c.boundVmid - kFirstVmid] == clientId)
                                            ? c.boundVmid : 0u;
                    const uint32_t bm = (c.mmhubBound && c.boundMmVmid >= kMmFirstVmid &&
                                         fMmVmidOwner[c.boundMmVmid - kMmFirstVmid] == clientId)
                                            ? c.boundMmVmid : 0u;
                    if (bg != 0u) { c.tlbDirty = false; c.gfxTlbInFlight++; }
                    if (bm != 0u) { c.mmTlbDirty = false; c.mmTlbInFlight++; }
                    IOLockUnlock(fLock);
                    flushAndReleaseRetireList(overflowRetire, bg, bm, nullptr);
                    IOLockLock(fLock);
                    if (c.active && c.clientEpoch == origEpoch) {
                        if (bg != 0u && c.gfxTlbInFlight > 0u) c.gfxTlbInFlight--;
                        if (bm != 0u && c.mmTlbInFlight > 0u)  c.mmTlbInFlight--;
                    }
                    if (!c.active || c.clientEpoch != origEpoch || !c.bos) break;
                } else if (rem == prevRem && rem > 0ull) {
                    break;
                }
            }
            if (!c.active || c.clientEpoch != origEpoch || !c.bos) break;
        }
        if (!c.active || c.clientEpoch != origEpoch || !c.bos) break;
        if (c.bos[h].inUse && c.bos[h].mem) {
            mds[nDetached] = c.bos[h].mem;
            mdBytes[nDetached] = c.bos[h].mem->getLength();
            mdWasMapped[nDetached] = (mcnt > 0u) || c.bos[h].everMapped;
            mdUntracked[nDetached] = c.bos[h].hasUntrackedMaps;
            mdHostImported[nDetached] = c.bos[h].hostImported;
            mdMapCount[nDetached] = mcnt;
            if (c.bos[h].hostImported) {
                if (fHostImportBytes >= c.bos[h].size)
                    __atomic_fetch_sub(&fHostImportBytes, c.bos[h].size, __ATOMIC_RELAXED);
            } else if (fWiredBytes >= c.bos[h].size) {
                __atomic_fetch_sub(&fWiredBytes, c.bos[h].size, __ATOMIC_RELAXED);
            }
            c.bos[h] = {};
            if (h < c.nextBoCursor) c.nextBoCursor = h;
            nDetached++;
        }
    }
    IOLockUnlock(fLock);

    if (nDetached == 0u) {
        if (completedOut) *completedOut = nValid;
        return kIOReturnSuccess;
    }

    /* 4. Single post-unmap submit barrier + re-wait across the entire batch! */
    uint64_t postGfx = waitGfx, postComp = waitComp, postVcn = waitVcn;
    if (anyMapped) {
        if (fKmd && fKmd->rings())
            fKmd->rings()->syncSubmitBarrier(hadMmhub || mmhubEnabled());
        IOLockLock(fLock);
        if (c.active && c.clientEpoch == origEpoch) {
            postGfx  = c.lastGfxSeq;
            postComp = c.lastCompSeq;
            postVcn  = c.lastVcnSeq;
        }
        IOLockUnlock(fLock);
        if (postGfx > waitGfx || postComp > waitComp || postVcn > waitVcn)
            waitClientSeqs(postGfx, postComp, postVcn, hangWaitNs);
    }

    /* 5. Coalesced TLB dirty mark + deferred retire enqueue (or single batch TLB flush). */
    PtRetireList immediateRetire{};
    bool needImmediateFlush = false;
    uint32_t boundGfxVmid = 0u;
    uint32_t boundMmVmid = 0u;
    uint64_t flushEpoch = 0ull;
    IOMemoryDescriptor *immFree[NINPIA_VM_BATCH_MAX]{};
    uint32_t nImmFree = 0u;
    bool bumpedGen = false;

    IOLockLock(fLock);
    const bool activeNow = c.active && (c.clientEpoch == origEpoch);
    const bool sleeping = (fKmd && fKmd->isSleeping());
    const bool deferEn = (__atomic_load_n(&tlbDeferEnabled, __ATOMIC_RELAXED) != 0);
    if (activeNow) {
        boundGfxVmid = (c.boundVmid >= kFirstVmid && fVmidOwner[c.boundVmid - kFirstVmid] == clientId)
                           ? c.boundVmid : 0u;
        boundMmVmid  = (c.mmhubBound && c.boundMmVmid >= kMmFirstVmid &&
                        fMmVmidOwner[c.boundMmVmid - kMmFirstVmid] == clientId)
                           ? c.boundMmVmid : 0u;
        if (postGfx > c.pendingRetire.retireGfxSeq) c.pendingRetire.retireGfxSeq = postGfx;
        if (postComp > c.pendingRetire.retireCompSeq) c.pendingRetire.retireCompSeq = postComp;
        if (postVcn > c.pendingRetire.retireVcnSeq) c.pendingRetire.retireVcnSeq = postVcn;
    }
    for (uint32_t i = 0u; i < nDetached; i++) {
        if (!activeNow) {
            immFree[nImmFree++] = mds[i];
            continue;
        }
        const bool effGfxDirty = c.tlbDirty || (c.gfxTlbInFlight > 0u);
        const bool effMmDirty  = c.mmTlbDirty || (c.mmTlbInFlight > 0u);
        const bool needTlb = boNeedsTlbSyncOnFree(
            mdMapCount[i], mdWasMapped[i], mdUntracked[i], effGfxDirty, effMmDirty);
        if (!needTlb) {
            immFree[nImmFree++] = mds[i];
            continue;
        }
        if (c.mmhubBound) c.mmTlbDirty = true;
        if ((mdMapCount[i] > 0u || mdUntracked[i]) && !bumpedGen) {
            c.vmGen = ++fNextVmGen;
            bumpedGen = true;
        }
        if (canDeferBoRetire(deferEn, sleeping, mdHostImported[i], mdUntracked[i],
                             c.pendingRetire.count, PtRetireList::kCap,
                             c.pendingRetire.totalBytes, mdBytes[i], kMaxRetireBytes)) {
            if (wasDirtyBefore || (c.pendingRetire.count > 0u))
                __atomic_fetch_add(&fTlbCoalesced, 1u, __ATOMIC_RELAXED);
            else
                __atomic_fetch_add(&fTlbDeferred, 1u, __ATOMIC_RELAXED);
            c.tlbDirty = true;
            const uint32_t s = c.pendingRetire.count++;
            c.pendingRetire.bufs[s] = mds[i];
            c.pendingRetire.ptPhys[s] = 0ull;
            c.pendingRetire.isPt[s] = false;
            c.pendingRetire.totalBytes += mdBytes[i];
            c.pendingRetire.tlbFlushed = false;
            c.pendingRetire.mmTlbFlushed = false;
        } else {
            if (!sleeping) needImmediateFlush = true;
            else {
                c.tlbDirty = true;
                if (c.mmhubBound) c.mmTlbDirty = true;
            }
            immFree[nImmFree++] = mds[i];
        }
    }
    const bool hadImmRetire = needImmediateFlush && (c.pendingRetire.count > 0u);
    if (needImmediateFlush) {
        flushEpoch = c.clientEpoch;
        immediateRetire = c.pendingRetire;
        c.pendingRetire = {};
        if (boundGfxVmid != 0u) { c.tlbDirty = false; c.gfxTlbInFlight++; }
        if (boundMmVmid != 0u)  { c.mmTlbDirty = false; c.mmTlbInFlight++; }
    }
    IOLockUnlock(fLock);

    if (needImmediateFlush) {
        /* Single hardware TLB flush covers both immediateRetire and all immFree[0..nImmFree-1]! */
        flushAndReleaseRetireList(immediateRetire, boundGfxVmid, boundMmVmid, nullptr, postGfx, postComp, postVcn);
        if (!hadImmRetire && nImmFree > 0u) {
            if (boundGfxVmid >= kFirstVmid && boundGfxVmid < kFirstVmid + kNumVmids)
                flushGfxhubTlbEng17(boundGfxVmid);
            if (boundMmVmid >= kMmFirstVmid && boundMmVmid < kMmFirstVmid + kMmNumVmids)
                flushMmhubTlbEng17(boundMmVmid);
        }
        endTlbFlushInFlight(clientId, flushEpoch, boundGfxVmid != 0u, boundMmVmid != 0u);
    }
    for (uint32_t i = 0u; i < nImmFree; i++) {
        if (immFree[i]) {
            immFree[i]->complete();
            immFree[i]->release();
        }
    }

    __atomic_fetch_add(&fVmBatchCalls, 1ull, __ATOMIC_RELAXED);
    __atomic_fetch_add(&fVmBatchOps, nDetached, __ATOMIC_RELAXED);
    if (completedOut) *completedOut = nDetached;
    return kIOReturnSuccess;
}

IOReturn GpuVmManager::mapVaBatch(uint32_t clientId, const NinpiaVmBatchIn &batch,
                                  uint32_t *completedOut, uint32_t *firstErrIdxOut) {
    if (completedOut) *completedOut = 0u;
    if (firstErrIdxOut) *firstErrIdxOut = 0u;
    if (!fLock || clientId == 0 || clientId >= kMaxClients ||
        batch.count == 0u || batch.count > NINPIA_VM_BATCH_MAX) {
        return kIOReturnBadArgument;
    }

    uint32_t ops[NINPIA_VM_BATCH_MAX]{};
    uint32_t handles[NINPIA_VM_BATCH_MAX]{};
    uint64_t vas[NINPIA_VM_BATCH_MAX]{};
    uint64_t sizes[NINPIA_VM_BATCH_MAX]{};
    for (uint32_t i = 0u; i < batch.count; i++) {
        ops[i] = batch.ops[i].op;
        handles[i] = batch.ops[i].handle;
        vas[i] = batch.ops[i].gpu_va;
        sizes[i] = batch.ops[i].map_size;
    }
    const VmBatchSummary sum = classifyVmBatch(
        batch.count, batch.flags, ops, handles, vas, sizes, NINPIA_VM_BATCH_MAX, NINPIA_MAX_BOS);
    if (!sum.valid) {
        if (firstErrIdxOut) *firstErrIdxOut = sum.firstBadIdx;
        return kIOReturnBadArgument;
    }

    if (sum.allBoFree) {
        return freeBoBatch(clientId, handles, batch.count, completedOut);
    }

    /* Mixed MAP/UNMAP/CLEAR batch: single pre-unmap wait if any op unmaps, then loop with deferred TLB. */
    if (sum.hasUnmap) {
        uint64_t waitGfx = 0ull, waitComp = 0ull, waitVcn = 0ull;
        IOLockLock(fLock);
        if (fClients[clientId].active) {
            waitGfx  = fClients[clientId].lastGfxSeq;
            waitComp = fClients[clientId].lastCompSeq;
            waitVcn  = fClients[clientId].lastVcnSeq;
        }
        IOLockUnlock(fLock);
        const uint64_t hangWaitNs =
            static_cast<uint64_t>((fKmd && fKmd->rings() && fKmd->rings()->hangTimeoutMs > 500)
                                      ? fKmd->rings()->hangTimeoutMs
                                      : 3000) * 1000000ull;
        waitClientSeqs(waitGfx, waitComp, waitVcn, hangWaitNs);
    }

    /* Execute all MAP/UNMAP operations in a single IOKit call (coalescing TLB across all ops). */
    uint32_t doneCnt = 0u;
    IOReturn err = kIOReturnSuccess;
    for (uint32_t i = 0u; i < batch.count; i++) {
        err = mapVa(clientId, batch.ops[i], /*skipPreWait=*/sum.hasUnmap);
        if (err != kIOReturnSuccess) {
            if (firstErrIdxOut) *firstErrIdxOut = i;
            break;
        }
        doneCnt++;
    }
    __atomic_fetch_add(&fVmBatchCalls, 1ull, __ATOMIC_RELAXED);
    __atomic_fetch_add(&fVmBatchOps, doneCnt, __ATOMIC_RELAXED);
    if (completedOut) *completedOut = doneCnt;
    return err;
}

IOReturn GpuVmManager::mapVa(uint32_t clientId, const NinpiaVmMapIn &req, bool skipPreWait) {
    if (!fLock || clientId == 0 || clientId >= kMaxClients)
        return kIOReturnBadArgument;
    const UmaPools pools = umaPools();
    if (!isValidGpuVaRange(req.gpu_va, req.map_size, pools.gttMaxBo))
        return kIOReturnBadArgument;

    const bool isUnmap = (req.op == NINPIA_VM_OP_UNMAP || req.op == NINPIA_VM_OP_CLEAR);
    if (isUnmap && !skipPreWait) {
        uint64_t waitGfx = 0ull, waitComp = 0ull, waitVcn = 0ull;
        IOLockLock(fLock);
        if (fClients[clientId].active) {
            waitGfx  = fClients[clientId].lastGfxSeq;
            waitComp = fClients[clientId].lastCompSeq;
            waitVcn  = fClients[clientId].lastVcnSeq;
        }
        IOLockUnlock(fLock);
        const uint64_t hangWaitNs =
            static_cast<uint64_t>((fKmd && fKmd->rings() && fKmd->rings()->hangTimeoutMs > 500)
                                      ? fKmd->rings()->hangTimeoutMs
                                      : 3000) * 1000000ull;
        waitClientSeqs(waitGfx, waitComp, waitVcn, hangWaitNs);
    }

    IOLockLock(fLock);
    ClientVm &c = fClients[clientId];
    if (!c.active || c.closing || !c.bos || c.rootPtIdx == 0) {
        IOLockUnlock(fLock);
        return kIOReturnNotOpen;
    }
    const uint64_t origEpoch = c.clientEpoch;
    const bool wasDirtyBefore = c.tlbDirty;

    if (isUnmap) {
        if (req.handle > 0 && req.handle < NINPIA_MAX_BOS && c.bos[req.handle].inUse) {
            BoEntry &bo = c.bos[req.handle];
            for (uint32_t m = 0; m < kMaxBoMaps; m++) {
                if (bo.maps[m].gpuVa == req.gpu_va && bo.maps[m].mapSize == req.map_size)
                    bo.maps[m] = {};
            }
        }
        uint64_t curVa = req.gpu_va;
        uint64_t rem   = req.map_size;
        uint32_t boundGfxVmid = 0u;
        uint32_t boundMmVmid  = 0u;
        while (rem > 0) {
            const uint64_t prevRem = rem;
            unmapRangeLocked(c, curVa, rem, c.pendingRetire);
            /* Mark TLBs dirty & bump vmGen in the SAME lock acquisition as every PTE unmap chunk
             * (fixes Bug B: tail PTEs/PTs unmapped after a pendingRetire overflow ALWAYS stay dirty
             * and get flushed under tlbDeferEnabled == 0!). */
            c.tlbDirty = true;
            if (c.mmhubBound) c.mmTlbDirty = true;
            c.vmGen = ++fNextVmGen;
            c.pendingRetire.tlbFlushed = false;
            c.pendingRetire.mmTlbFlushed = false;
            boundGfxVmid = (c.boundVmid >= kFirstVmid && fVmidOwner[c.boundVmid - kFirstVmid] == clientId)
                               ? c.boundVmid : 0u;
            boundMmVmid  = (c.mmhubBound && c.boundMmVmid >= kMmFirstVmid &&
                            fMmVmidOwner[c.boundMmVmid - kMmFirstVmid] == clientId)
                               ? c.boundMmVmid : 0u;
            if (rem > 0 && c.pendingRetire.count > 0u) {
                PtRetireList overflowRetire = c.pendingRetire;
                c.pendingRetire = {};
                if (boundGfxVmid != 0u) { c.tlbDirty = false; c.gfxTlbInFlight++; }
                if (boundMmVmid != 0u)  { c.mmTlbDirty = false; c.mmTlbInFlight++; }
                IOLockUnlock(fLock);
                flushAndReleaseRetireList(overflowRetire, boundGfxVmid, boundMmVmid, nullptr);
                IOLockLock(fLock);
                if (c.active && c.clientEpoch == origEpoch) {
                    if (boundGfxVmid != 0u && c.gfxTlbInFlight > 0u) c.gfxTlbInFlight--;
                    if (boundMmVmid != 0u && c.mmTlbInFlight > 0u)   c.mmTlbInFlight--;
                }
                if (!c.active || c.clientEpoch != origEpoch) { IOLockUnlock(fLock); return kIOReturnNotOpen; }
            } else if (rem == prevRem && rem > 0) {
                break;
            }
        }
        if (c.lastGfxSeq > c.pendingRetire.retireGfxSeq) c.pendingRetire.retireGfxSeq = c.lastGfxSeq;
        if (c.lastCompSeq > c.pendingRetire.retireCompSeq) c.pendingRetire.retireCompSeq = c.lastCompSeq;
        if (c.lastVcnSeq > c.pendingRetire.retireVcnSeq) c.pendingRetire.retireVcnSeq = c.lastVcnSeq;
        if (__atomic_load_n(&tlbDeferEnabled, __ATOMIC_RELAXED) || (fKmd && fKmd->isSleeping())) {
            if (wasDirtyBefore) __atomic_fetch_add(&fTlbCoalesced, 1u, __ATOMIC_RELAXED);
            else                __atomic_fetch_add(&fTlbDeferred, 1u, __ATOMIC_RELAXED);
            c.tlbDirty = true;
            IOLockUnlock(fLock);
            return kIOReturnSuccess;
        }
        boundGfxVmid = (c.boundVmid >= kFirstVmid && fVmidOwner[c.boundVmid - kFirstVmid] == clientId)
                           ? c.boundVmid : 0u;
        boundMmVmid  = (c.mmhubBound && c.boundMmVmid >= kMmFirstVmid &&
                        fMmVmidOwner[c.boundMmVmid - kMmFirstVmid] == clientId)
                           ? c.boundMmVmid : 0u;
        if ((c.tlbDirty && boundGfxVmid >= kFirstVmid) ||
            (c.mmTlbDirty && boundMmVmid >= kMmFirstVmid) ||
            c.pendingRetire.count > 0u) {
            PtRetireList immRetire = c.pendingRetire;
            c.pendingRetire = {};
            const uint64_t flushEpoch = c.clientEpoch;
            if (boundGfxVmid != 0u) { c.tlbDirty = false; c.gfxTlbInFlight++; }
            if (boundMmVmid != 0u)  { c.mmTlbDirty = false; c.mmTlbInFlight++; }
            IOLockUnlock(fLock);
            if (immRetire.count > 0u) {
                flushAndReleaseRetireList(immRetire, boundGfxVmid, boundMmVmid, nullptr);
            } else {
                if (boundGfxVmid >= kFirstVmid)
                    flushGfxhubTlbEng17(boundGfxVmid);
                if (boundMmVmid >= kMmFirstVmid)
                    flushMmhubTlbEng17(boundMmVmid);
            }
            endTlbFlushInFlight(clientId, flushEpoch, boundGfxVmid != 0u, boundMmVmid != 0u);
            return kIOReturnSuccess;
        }
        IOLockUnlock(fLock);
        return kIOReturnSuccess;
    }

    if (req.handle == 0 || req.handle >= NINPIA_MAX_BOS || !c.bos[req.handle].inUse || c.bos[req.handle].freeing) {
        IOLockUnlock(fLock);
        return kIOReturnNotFound;
    }
    BoEntry &bo = c.bos[req.handle];
    if ((req.bo_offset & 4095ull) != 0 || req.bo_offset > bo.size || req.map_size > bo.size - req.bo_offset) {
        IOLockUnlock(fLock);
        return kIOReturnBadArgument;
    }
    int mapSlot = -1;
    int mergeSlot = -1;
    bool alreadyTracked = false;
    for (uint32_t m = 0; m < kMaxBoMaps; m++) {
        if (bo.maps[m].mapSize > 0) {
            if (bo.maps[m].gpuVa == req.gpu_va && bo.maps[m].mapSize == req.map_size) {
                alreadyTracked = true;
                break;
            }
            if (mergeSlot < 0 && bo.maps[m].gpuVa + bo.maps[m].mapSize == req.gpu_va &&
                (bo.maps[m].mapSize + req.map_size) >= bo.maps[m].mapSize) {
                mergeSlot = static_cast<int>(m);
            }
        } else if (mapSlot < 0) {
            mapSlot = static_cast<int>(m);
        }
    }
    IOMemoryDescriptor *mem = bo.mem;
    const bool readOnly = bo.readOnly;

    /* 4-level GFX11 page walk (PDB2 -> PDB1 -> PDB0 -> PTB, 9 bits per level) */
    uint64_t va = req.gpu_va;
    uint64_t rem = req.map_size;
    uint64_t boOff = req.bo_offset;
    const uint64_t basePteFlags =
        (readOnly ? ninpia::regs::kPteSysRoFlags : ninpia::regs::kPteSysRwFlags) |
        ((req.flags & NINPIA_VM_F_EXECUTABLE) ? ninpia::regs::kPteExecutable : 0ull);

    auto ensureChild = [&](uint32_t parentIdx, uint32_t slot, bool create,
                           uint32_t protectA, uint32_t protectB) -> int {
        PtNode &pn = fPtPool[parentIdx];
        uint64_t ent = pn.entries[slot];
        if (ent & ninpia::regs::kPteValid) {
            const uint64_t pa = ent & 0x0000FFFFFFFFF000ull;
            const int found = ptHashFindLocked(pa);
            return (found > 0) ? found : -1;
        }
        if (!create) return 0;
        const uint8_t childLevel = (pn.level > 0u) ? static_cast<uint8_t>(pn.level - 1u) : 0u;
        int child = allocPtPage(clientId, protectA, protectB);
        if (child < 0) return -1;
        fPtPool[child].parentIdx = static_cast<uint16_t>(parentIdx);
        fPtPool[child].parentSlot = static_cast<uint16_t>(slot);
        fPtPool[child].level = childLevel;
        fPtPool[parentIdx].entries[slot] = (fPtPool[child].phys & 0x0000FFFFFFFFF000ull) | ninpia::regs::kPdeSysFlags;
        fPtPool[parentIdx].liveCount++;
        clflushRange(&fPtPool[parentIdx].entries[slot], sizeof(uint64_t));
        return child;
    };

    auto rollbackMapped = [&](uint64_t mappedBytes) {
        if (mappedBytes == 0) return;
        uint64_t rbVa = req.gpu_va;
        uint64_t rbRem = mappedBytes;
        while (rbRem > 0) {
            const uint64_t prevRem = rbRem;
            unmapRangeLocked(c, rbVa, rbRem, c.pendingRetire);
            c.tlbDirty = true;
            if (c.mmhubBound) c.mmTlbDirty = true;
            c.vmGen = ++fNextVmGen;
            c.pendingRetire.tlbFlushed = false;
            c.pendingRetire.mmTlbFlushed = false;
            if (rbRem > 0 && c.pendingRetire.count > 0u) {
                PtRetireList ov = c.pendingRetire;
                c.pendingRetire = {};
                const uint32_t bg = (c.boundVmid >= kFirstVmid && fVmidOwner[c.boundVmid - kFirstVmid] == clientId)
                                        ? c.boundVmid : 0u;
                const uint32_t bm = (c.mmhubBound && c.boundMmVmid >= kMmFirstVmid &&
                                     fMmVmidOwner[c.boundMmVmid - kMmFirstVmid] == clientId)
                                        ? c.boundMmVmid : 0u;
                if (bg != 0u) { c.tlbDirty = false; c.gfxTlbInFlight++; }
                if (bm != 0u) { c.mmTlbDirty = false; c.mmTlbInFlight++; }
                IOLockUnlock(fLock);
                flushAndReleaseRetireList(ov, bg, bm, nullptr);
                IOLockLock(fLock);
                if (c.active && c.clientEpoch == origEpoch) {
                    if (bg != 0u && c.gfxTlbInFlight > 0u) c.gfxTlbInFlight--;
                    if (bm != 0u && c.mmTlbInFlight > 0u)  c.mmTlbInFlight--;
                }
                if (!c.active || c.clientEpoch != origEpoch) return;
            } else if (rbRem == prevRem && rbRem > 0) {
                break;
            }
        }
        c.tlbDirty = true;
        if (c.mmhubBound) c.mmTlbDirty = true;
        c.pendingRetire.tlbFlushed = false;
        c.pendingRetire.mmTlbFlushed = false;
        c.vmGen = ++fNextVmGen;
    };

    while (rem > 0) {
        const uint32_t i2 = static_cast<uint32_t>((va >> 39) & 0x1FFu);
        const uint32_t i1 = static_cast<uint32_t>((va >> 30) & 0x1FFu);
        const uint32_t i0 = static_cast<uint32_t>((va >> 21) & 0x1FFu);
        const uint32_t il = static_cast<uint32_t>((va >> 12) & 0x1FFu);

        const uint32_t leafRoom = 512u - il;
        const uint64_t remPages = rem >> 12;
        const uint32_t batchPages = (remPages > leafRoom) ? leafRoom : static_cast<uint32_t>(remPages);

        int p1 = ensureChild(c.rootPtIdx, i2, true, 0u, 0u);
        if (p1 < 0) { rollbackMapped(va - req.gpu_va); IOLockUnlock(fLock); return kIOReturnNoMemory; }
        int p0 = ensureChild(static_cast<uint32_t>(p1), i1, true, static_cast<uint32_t>(p1), 0u);
        if (p0 < 0) { rollbackMapped(va - req.gpu_va); IOLockUnlock(fLock); return kIOReturnNoMemory; }
        int pt = ensureChild(static_cast<uint32_t>(p0), i0, true, static_cast<uint32_t>(p0), static_cast<uint32_t>(p1));
        if (pt < 0) { rollbackMapped(va - req.gpu_va); IOLockUnlock(fLock); return kIOReturnNoMemory; }

        PtNode &leaf = fPtPool[pt];
        uint32_t fStart = il, fEnd = il + batchPages;
        (void)stripLeafFragOverlaps(leaf.entries, il, batchPages,
                                    ninpia::regs::kPteValid, ninpia::regs::kPteFragShift,
                                    &fStart, &fEnd);
        uint32_t done = 0;
        while (done < batchPages) {
            IOByteCount segLen = 0;
            const uint64_t pa = mem->getPhysicalSegment(boOff + (static_cast<uint64_t>(done) << 12), &segLen);
            if (pa == 0ull || segLen < 4096u) {
                if (done > 0 || fStart < il || fEnd > il + batchPages)
                    clflushRange(&leaf.entries[fStart], static_cast<size_t>(fEnd - fStart) * sizeof(uint64_t));
                rollbackMapped((va - req.gpu_va) + (static_cast<uint64_t>(done) << 12));
                IOLockUnlock(fLock);
                return kIOReturnVMError;
            }
            const uint64_t segPages64 = segLen >> 12;
            const uint32_t segPages = (segPages64 > (batchPages - done))
                                          ? (batchPages - done)
                                          : static_cast<uint32_t>(segPages64);
            const auto step = nextLeafFragStep(va + (static_cast<uint64_t>(done) << 12), pa,
                                               batchPages - done, segPages,
                                               __atomic_load_n(&vmFragEnabled, __ATOMIC_RELAXED) != 0);
            const uint64_t fragMask = static_cast<uint64_t>(step.fragBits) << ninpia::regs::kPteFragShift;
            if (step.fragBits > 0) __atomic_fetch_add(&fFragPages, step.pages, __ATOMIC_RELAXED);
            for (uint32_t k = 0; k < step.pages; k++) {
                if (!(leaf.entries[il + done + k] & ninpia::regs::kPteValid))
                    leaf.liveCount++;
                const uint64_t pAddr = (pa + (static_cast<uint64_t>(k) << 12)) & 0x0000FFFFFFFFF000ull;
                leaf.entries[il + done + k] = pAddr | basePteFlags | fragMask;
            }
            done += step.pages;
        }
        clflushRange(&leaf.entries[fStart], static_cast<size_t>(fEnd - fStart) * sizeof(uint64_t));

        const uint64_t stepBytes = static_cast<uint64_t>(batchPages) << 12;
        va += stepBytes;
        boOff += stepBytes;
        rem -= stepBytes;
    }

    bo.everMapped = true;
    if (!alreadyTracked) {
        if (mergeSlot >= 0)
            bo.maps[mergeSlot].mapSize += req.map_size;
        else if (mapSlot >= 0)
            bo.maps[mapSlot] = {req.gpu_va, req.map_size};
        else
            bo.hasUntrackedMaps = true; /* Sparse tile alias BO: driver unmaps explicitly on dealloc */
    }

    c.vmGen = ++fNextVmGen;
    if (c.mmhubBound)
        c.mmTlbDirty = true;

    if (__atomic_load_n(&tlbDeferEnabled, __ATOMIC_RELAXED) || (fKmd && fKmd->isSleeping())) {
        if (c.tlbDirty)
            __atomic_fetch_add(&fTlbCoalesced, 1u, __ATOMIC_RELAXED);
        else
            __atomic_fetch_add(&fTlbDeferred, 1u, __ATOMIC_RELAXED);
        c.tlbDirty = true;
    } else if (c.boundVmid >= kFirstVmid && fVmidOwner[c.boundVmid - kFirstVmid] == clientId) {
        const uint32_t vmid = c.boundVmid;
        const uint64_t flushEpoch = c.clientEpoch;
        c.tlbDirty = false;
        c.gfxTlbInFlight++;
        IOLockUnlock(fLock);
        flushGfxhubTlbEng17(vmid);
        endTlbFlushInFlight(clientId, flushEpoch, true, false);
        return kIOReturnSuccess;
    }
    IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

void GpuVmManager::waitHwIdle(uint32_t timeoutMs) const {
    for (uint32_t i = 0; i < timeoutMs && __atomic_load_n(&fVmHwActive, __ATOMIC_ACQUIRE) != 0; i++)
        IOSleep(1);
}

void GpuVmManager::programGfxVmidRoot(uint32_t vmid, uint64_t rootPhys, bool allowDuringWake) {
    if (!fKmd || !fKmd->hasMmio() || vmid < kFirstVmid || vmid >= kFirstVmid + kNumVmids)
        return;
    if (!allowDuringWake && fKmd->isSleeping())
        return;
    __atomic_fetch_add(&fVmHwActive, 1, __ATOMIC_ACQ_REL);
    if (!allowDuringWake && fKmd->isSleeping()) {
        __atomic_fetch_sub(&fVmHwActive, 1, __ATOMIC_ACQ_REL);
        return;
    }
    {
        ScopedGfxAwake awake(fKmd->pm());
        const uint64_t baseAddr = (rootPhys & 0x0000FFFFFFFFF000ull) | ninpia::regs::kPdeSysFlags;
        fKmd->wreg(ninpia::regs::kGcVmCtx0BaseLo + vmid * 2u, static_cast<uint32_t>(baseAddr));
        fKmd->wreg(ninpia::regs::kGcVmCtx0BaseLo + vmid * 2u + 1u, static_cast<uint32_t>(baseAddr >> 32));
        fKmd->wreg(ninpia::regs::kGcVmCtx0StartLo + vmid * 2u, 0u);
        fKmd->wreg(ninpia::regs::kGcVmCtx0StartLo + vmid * 2u + 1u, 0u);
        fKmd->wreg(ninpia::regs::kGcVmCtx0EndLo + vmid * 2u, 0xFFFFFFFFu);
        fKmd->wreg(ninpia::regs::kGcVmCtx0EndLo + vmid * 2u + 1u, 0xFu);
        fKmd->wreg(ninpia::regs::kGcVmCtx0Cntl + vmid, ninpia::regs::kGcVmCtxCntlDefault);
    }
    __atomic_fetch_sub(&fVmHwActive, 1, __ATOMIC_ACQ_REL);
}

void GpuVmManager::programMmVmidRoot(uint32_t vmid, uint64_t rootPhys, bool allowDuringWake) {
    if (!fKmd || !fKmd->hasMmio() || !__atomic_load_n(&fMmhubOn, __ATOMIC_ACQUIRE) ||
        vmid < kMmFirstVmid || vmid >= kMmFirstVmid + kMmNumVmids)
        return;
    if (!allowDuringWake && fKmd->isSleeping())
        return;
    __atomic_fetch_add(&fVmHwActive, 1, __ATOMIC_ACQ_REL);
    if (!allowDuringWake && fKmd->isSleeping()) {
        __atomic_fetch_sub(&fVmHwActive, 1, __ATOMIC_ACQ_REL);
        return;
    }
    const uint64_t baseAddr = (rootPhys & 0x0000FFFFFFFFF000ull) | ninpia::regs::kPdeSysFlags;
    fKmd->wreg(ninpia::regs::kMmVmCtx0BaseLo + vmid * 2u, static_cast<uint32_t>(baseAddr));
    fKmd->wreg(ninpia::regs::kMmVmCtx0BaseLo + vmid * 2u + 1u, static_cast<uint32_t>(baseAddr >> 32));
    fKmd->wreg(ninpia::regs::kMmVmCtx0StartLo + vmid * 2u, 0u);
    fKmd->wreg(ninpia::regs::kMmVmCtx0StartLo + vmid * 2u + 1u, 0u);
    fKmd->wreg(ninpia::regs::kMmVmCtx0EndLo + vmid * 2u, 0xFFFFFFFFu);
    fKmd->wreg(ninpia::regs::kMmVmCtx0EndLo + vmid * 2u + 1u, 0xFu);
    fKmd->wreg(ninpia::regs::kMmVmCtx0Cntl + vmid, ninpia::regs::kGcVmCtxCntlDefault);
    __atomic_fetch_sub(&fVmHwActive, 1, __ATOMIC_ACQ_REL);
}

void GpuVmManager::flushGfxhubTlbEng17(uint32_t vmid, bool allowDuringWake) {
    if (!fKmd || !fKmd->hasMmio()) return;
    if (!allowDuringWake && fKmd->isSleeping()) return;
    __atomic_fetch_add(&fVmHwActive, 1, __ATOMIC_ACQ_REL);
    if (!allowDuringWake && fKmd->isSleeping()) {
        __atomic_fetch_sub(&fVmHwActive, 1, __ATOMIC_ACQ_REL);
        return;
    }
    {
        ScopedGfxAwake awake(fKmd->pm());
        if (fTlbLock) IOLockLock(fTlbLock);
        __asm__ __volatile__("mfence" ::: "memory");
        const uint32_t req = makeVmInvReq(vmid);
        fKmd->wreg(ninpia::regs::kGcVmInvEng17Req, req);
        uint32_t us = 0;
        while (!(fKmd->rreg(ninpia::regs::kGcVmInvEng17Ack) & (1u << vmid))) {
            if (us >= 50000u) break;
            const uint32_t step = (us < 1000u) ? 1u : 10u;
            IODelay(step);
            us += step;
        }
        __atomic_fetch_add(&fTlbFlushes, 1u, __ATOMIC_RELAXED);
        if (fTlbLock) IOLockUnlock(fTlbLock);
    }
    __atomic_fetch_sub(&fVmHwActive, 1, __ATOMIC_ACQ_REL);
}

void GpuVmManager::flushMmhubTlbEng17(uint32_t vmid, bool allowDuringWake) {
    if (!fKmd || !fKmd->hasMmio() || !__atomic_load_n(&fMmhubOn, __ATOMIC_ACQUIRE)) return;
    if (!allowDuringWake && fKmd->isSleeping()) return;
    __atomic_fetch_add(&fVmHwActive, 1, __ATOMIC_ACQ_REL);
    if (!allowDuringWake && fKmd->isSleeping()) {
        __atomic_fetch_sub(&fVmHwActive, 1, __ATOMIC_ACQ_REL);
        return;
    }
    if (fMmTlbLock) IOLockLock(fMmTlbLock);
    /* Acquire MMHUB ENG17 hardware semaphore before issuing VM_INVALIDATE_ENG17_REQ
     * (MIT gmc_v11_0_flush_gpu_tlb) so VCN/PSP MMHUB invalidations never collide.
     * Abort rather than colliding if the hardware semaphore could not be acquired. */
    bool semHeld = false;
    for (int s = 0; s < 5000; s++) {
        if (fKmd->rreg(ninpia::regs::kMmVmInvEng17Sem) & 1u) {
            semHeld = true;
            break;
        }
        IODelay(2);
    }
    if (semHeld) {
        __asm__ __volatile__("mfence" ::: "memory");
        const uint32_t req = makeVmInvReq(vmid);
        fKmd->wreg(ninpia::regs::kMmVmInvEng17Req, req);
        for (int i = 0; i < 5000; i++) {
            if (fKmd->rreg(ninpia::regs::kMmVmInvEng17Ack) & (1u << vmid))
                break;
            IODelay(2);
        }
        fKmd->wreg(ninpia::regs::kMmVmInvEng17Sem, 0u);
    }
    if (fMmTlbLock) IOLockUnlock(fMmTlbLock);
    __atomic_fetch_sub(&fVmHwActive, 1, __ATOMIC_ACQ_REL);
}

IOReturn GpuVmManager::tryBindClientVmid(uint32_t clientId, bool needMmhub,
                                         uint64_t gfxRetiredNow, uint64_t compRetiredNow, uint64_t vcnRetiredNow,
                                         uint32_t *vmidOut, uint64_t *waitSeqOut,
                                         uint64_t *rootPhysOut, uint64_t *vmGenOut,
                                         PtRetireList *deferredReleaseOut) {
    if (!fLock || clientId == 0 || clientId >= kMaxClients || !vmidOut)
        return kIOReturnBadArgument;

    IOLockLock(fLock);
    ClientVm &c = fClients[clientId];
    if (!c.active || c.closing || c.rootPtIdx == 0) {
        IOLockUnlock(fLock);
        return kIOReturnNotOpen;
    }
    const uint64_t rootPhys = fPtPool[c.rootPtIdx].phys;
    uint32_t *owners = needMmhub ? fMmVmidOwner : fVmidOwner;
    const uint32_t firstVmid = needMmhub ? kMmFirstVmid : kFirstVmid;
    const uint32_t numVmids = needMmhub ? kMmNumVmids : kNumVmids;
    uint32_t &boundField = needMmhub ? c.boundMmVmid : c.boundVmid;
    uint32_t &rrField = needMmhub ? fNextMmVmidRr : fNextVmidRr;

    uint32_t vmid = boundField;
    if (vmid >= firstVmid && vmid < firstVmid + numVmids &&
        owners[vmid - firstVmid] == clientId) {
        const uint64_t genNow = c.vmGen;
        IOLockUnlock(fLock);
        *vmidOut = vmid;
        if (rootPhysOut) *rootPhysOut = rootPhys;
        if (vmGenOut) *vmGenOut = genNow;
        return kIOReturnSuccess;
    }

    VmidSlotPick pick{};
    if (needMmhub) {
        uint64_t slotSeq[kMmNumVmids]{};
        for (uint32_t k = 0; k < numVmids; k++) {
            const uint32_t o = owners[k];
            slotSeq[k] = (o != 0u && o < kMaxClients && fClients[o].active) ? fClients[o].lastVcnSeq : 0ull;
        }
        pick = selectVmidSlot(owners, slotSeq, numVmids, rrField, vcnRetiredNow);
    } else {
        uint64_t slotGfx[kNumVmids]{};
        uint64_t slotComp[kNumVmids]{};
        for (uint32_t k = 0; k < numVmids; k++) {
            const uint32_t o = owners[k];
            if (o != 0u && o < kMaxClients && fClients[o].active) {
                slotGfx[k]  = fClients[o].lastGfxSeq;
                slotComp[k] = fClients[o].lastCompSeq;
            }
        }
        pick = selectGcVmidSlot(owners, slotGfx, slotComp, numVmids, rrField, gfxRetiredNow, compRetiredNow);
    }
    if (!pick.ready) {
        IOLockUnlock(fLock);
        if (waitSeqOut) *waitSeqOut = pick.waitSeq;
        return kIOReturnBusy;
    }

    PtRetireList toRelease{};
    const uint32_t slot = pick.slot;
    rrField = (slot + 1u) % numVmids;
    const uint32_t victim = owners[slot];
    if (victim != 0u && victim < kMaxClients) {
        if (needMmhub) fClients[victim].boundMmVmid = 0u;
        else           fClients[victim].boundVmid = 0u;
    }
    vmid = firstVmid + slot;
    owners[slot] = clientId;
    boundField = vmid;
    c.vmGen = ++fNextVmGen;
    const uint64_t genNow = c.vmGen;
    const bool retireReady = canReleaseRetiredMemory3(
        c.pendingRetire.retireGfxSeq, c.pendingRetire.retireCompSeq, c.pendingRetire.retireVcnSeq,
        gfxRetiredNow, compRetiredNow, vcnRetiredNow);
    const uint64_t flushEpoch = c.clientEpoch;
    uint32_t peerVmidToFlush = 0u;
    if (needMmhub) {
        c.mmhubBound = true;
        c.mmTlbDirty = false;
        c.mmTlbInFlight++;
        const uint32_t gfxVmid = (c.boundVmid >= kFirstVmid && fVmidOwner[c.boundVmid - kFirstVmid] == clientId)
                                     ? c.boundVmid : 0u;
        if (c.pendingRetire.count > 0u && retireReady) {
            if (gfxVmid != 0u && (c.tlbDirty || c.gfxTlbInFlight > 0u || !c.pendingRetire.tlbFlushed)) {
                c.tlbDirty = false;
                c.gfxTlbInFlight++;
                peerVmidToFlush = gfxVmid;
            }
            toRelease = c.pendingRetire;
            c.pendingRetire = {};
        } else if (c.pendingRetire.count > 0u) {
            c.pendingRetire.mmTlbFlushed = true;
        }
    } else {
        c.tlbDirty = false;
        c.gfxTlbInFlight++;
        const uint32_t mmVmid = (c.mmhubBound && c.boundMmVmid >= kMmFirstVmid &&
                                 fMmVmidOwner[c.boundMmVmid - kMmFirstVmid] == clientId)
                                    ? c.boundMmVmid : 0u;
        if (c.pendingRetire.count > 0u && retireReady) {
            if (mmVmid != 0u && (c.mmTlbDirty || c.mmTlbInFlight > 0u || !c.pendingRetire.mmTlbFlushed)) {
                c.mmTlbDirty = false;
                c.mmTlbInFlight++;
                peerVmidToFlush = mmVmid;
            }
            toRelease = c.pendingRetire;
            c.pendingRetire = {};
        } else if (c.pendingRetire.count > 0u) {
            c.pendingRetire.tlbFlushed = true;
        }
    }
    IOLockUnlock(fLock);

    if (needMmhub) {
        programMmVmidRoot(vmid, rootPhys);
        flushMmhubTlbEng17(vmid);
        if (peerVmidToFlush != 0u)
            flushGfxhubTlbEng17(peerVmidToFlush);
        endTlbFlushInFlight(clientId, flushEpoch, peerVmidToFlush != 0u, true);
    } else {
        /* Note: caller (RingScheduler::submitIbs) already holds fQueueLock; monotonic 64-bit
         * vmGen = ++fNextVmGen above guarantees Compute MEC emits an in-ring ENG1 VM flush
         * without re-entering fQueueLock via invalidateVmidSeen().
         * Hold a single ScopedGfxAwake across root program + ENG17 flush to avoid double SMU bounce. */
        ScopedGfxAwake awake(fKmd ? fKmd->pm() : nullptr);
        programGfxVmidRoot(vmid, rootPhys);
        flushGfxhubTlbEng17(vmid);
        if (peerVmidToFlush != 0u)
            flushMmhubTlbEng17(peerVmidToFlush);
        endTlbFlushInFlight(clientId, flushEpoch, true, peerVmidToFlush != 0u);
    }
    if (toRelease.count > 0u) {
        if (deferredReleaseOut && deferredReleaseOut->count == 0u)
            *deferredReleaseOut = toRelease;
        else
            releaseRetireList(toRelease);
    }
    *vmidOut = vmid;
    if (rootPhysOut) *rootPhysOut = rootPhys;
    if (vmGenOut) *vmGenOut = genNow;
    return kIOReturnSuccess;
}

void GpuVmManager::flushTlbIfDirty(uint32_t clientId, uint32_t vmid, bool isMmhub,
                                   uint64_t gfxRetiredNow, uint64_t compRetiredNow, uint64_t vcnRetiredNow,
                                   PtRetireList *deferredReleaseOut) {
    if (!fLock || clientId == 0 || clientId >= kMaxClients) return;
    bool needFlush = false;
    uint32_t peerVmidToFlush = 0u;
    uint64_t flushEpoch = 0ull;
    PtRetireList toRelease{};
    IOLockLock(fLock);
    if (fClients[clientId].active) {
        ClientVm &c = fClients[clientId];
        flushEpoch = c.clientEpoch;
        const bool retireReady = canReleaseRetiredMemory3(
            c.pendingRetire.retireGfxSeq, c.pendingRetire.retireCompSeq, c.pendingRetire.retireVcnSeq,
            gfxRetiredNow, compRetiredNow, vcnRetiredNow);
        const bool effGfxDirty   = c.tlbDirty || (c.gfxTlbInFlight > 0u);
        const bool effMmDirty    = c.mmTlbDirty || (c.mmTlbInFlight > 0u);
        const bool effGfxFlushed = c.pendingRetire.tlbFlushed && (c.gfxTlbInFlight == 0u);
        const bool effMmFlushed  = c.pendingRetire.mmTlbFlushed && (c.mmTlbInFlight == 0u);
        if (isMmhub && c.boundMmVmid == vmid) {
            const uint32_t gfxVmid = (c.boundVmid >= kFirstVmid && fVmidOwner[c.boundVmid - kFirstVmid] == clientId)
                                         ? c.boundVmid : 0u;
            const auto act = decideDualHubSubmitTlbAction(
                effMmDirty, gfxVmid != 0u, effGfxDirty,
                c.pendingRetire.count > 0u, retireReady,
                effMmFlushed, effGfxFlushed);
            if (act.flushPrimary) {
                c.mmTlbDirty = false;
                c.mmTlbInFlight++;
                if (c.pendingRetire.count > 0u && !act.drainRetire)
                    c.pendingRetire.mmTlbFlushed = true;
                needFlush = true;
            }
            if (act.flushOther && gfxVmid != 0u) {
                c.tlbDirty = false;
                c.gfxTlbInFlight++;
                peerVmidToFlush = gfxVmid;
            }
            if (act.drainRetire) {
                toRelease = c.pendingRetire;
                c.pendingRetire = {};
            }
        } else if (!isMmhub && c.boundVmid == vmid) {
            const uint32_t mmVmid = (c.mmhubBound && c.boundMmVmid >= kMmFirstVmid &&
                                     fMmVmidOwner[c.boundMmVmid - kMmFirstVmid] == clientId)
                                        ? c.boundMmVmid : 0u;
            const auto act = decideDualHubSubmitTlbAction(
                effGfxDirty, mmVmid != 0u, effMmDirty,
                c.pendingRetire.count > 0u, retireReady,
                effGfxFlushed, effMmFlushed);
            if (act.flushPrimary) {
                c.tlbDirty = false;
                c.gfxTlbInFlight++;
                if (c.pendingRetire.count > 0u && !act.drainRetire)
                    c.pendingRetire.tlbFlushed = true;
                needFlush = true;
            }
            if (act.flushOther && mmVmid != 0u) {
                c.mmTlbDirty = false;
                c.mmTlbInFlight++;
                peerVmidToFlush = mmVmid;
            }
            if (act.drainRetire) {
                toRelease = c.pendingRetire;
                c.pendingRetire = {};
            }
        }
    }
    IOLockUnlock(fLock);
    if (needFlush) {
        if (isMmhub) flushMmhubTlbEng17(vmid);
        else         flushGfxhubTlbEng17(vmid);
    }
    if (peerVmidToFlush != 0u) {
        if (isMmhub) flushGfxhubTlbEng17(peerVmidToFlush);
        else         flushMmhubTlbEng17(peerVmidToFlush);
    }
    if (needFlush || peerVmidToFlush != 0u) {
        const bool didGfx = isMmhub ? (peerVmidToFlush != 0u) : needFlush;
        const bool didMm  = isMmhub ? needFlush : (peerVmidToFlush != 0u);
        endTlbFlushInFlight(clientId, flushEpoch, didGfx, didMm);
    }
    if (toRelease.count > 0u) {
        if (deferredReleaseOut && deferredReleaseOut->count == 0u)
            *deferredReleaseOut = toRelease;
        else
            releaseRetireList(toRelease);
    }
}

void GpuVmManager::recordClientSeq(uint32_t clientId, uint64_t seq, SeqQueue q) {
    if (!fLock || clientId == 0 || clientId >= kMaxClients) return;
    IOLockLock(fLock);
    if (fClients[clientId].active) {
        if (q == kSeqVcn) {
            if (seq > fClients[clientId].lastVcnSeq)
                fClients[clientId].lastVcnSeq = seq;
        } else if (q == kSeqCompute) {
            if (seq > fClients[clientId].lastCompSeq)
                fClients[clientId].lastCompSeq = seq;
        } else {
            if (seq > fClients[clientId].lastGfxSeq)
                fClients[clientId].lastGfxSeq = seq;
        }
    }
    IOLockUnlock(fLock);
}

void GpuVmManager::invalidateAllVmids() {
    if (!fLock) return;
    IOLockLock(fLock);
    for (uint32_t i = 0; i < kNumVmids; i++) fVmidOwner[i] = 0u;
    for (uint32_t i = 0; i < kMmNumVmids; i++) fMmVmidOwner[i] = 0u;
    for (uint32_t i = 1; i < kMaxClients; i++) {
        fClients[i].boundVmid = 0u;
        fClients[i].boundMmVmid = 0u;
        fClients[i].mmhubBound = false;
        fClients[i].tlbDirty = true;
        fClients[i].mmTlbDirty = true;
        fClients[i].pendingRetire.tlbFlushed = false;
        fClients[i].pendingRetire.mmTlbFlushed = false;
    }
    IOLockUnlock(fLock);
}

void GpuVmManager::resetMmhubStateAfterWake() {
    if (!fLock) return;
    IOLockLock(fLock);
    __atomic_store_n(&fMmhubOn, false, __ATOMIC_RELEASE);
    fMmSavedValid = false;
    for (uint32_t i = 0; i < kMmNumVmids; i++) fMmVmidOwner[i] = 0u;
    for (uint32_t c = 1; c < kMaxClients; c++) {
        fClients[c].boundMmVmid = 0u;
        fClients[c].mmhubBound = false;
        fClients[c].mmTlbDirty = true;
        fClients[c].pendingRetire.mmTlbFlushed = false;
    }
    IOLockUnlock(fLock);
}

uint32_t GpuVmManager::rebindActiveGfxVmidsAfterWake(bool hadVcnOff, bool forceRebind) {
    if (!fLock || !fKmd || !fKmd->hasMmio()) return 0u;
    if (hadVcnOff)
        resetMmhubStateAfterWake();

    /* Process one VMID slot at a time using member fWakeRetire (avoids 8 KiB kernel stack frame). */
    uint32_t rebound = 0u;
    ScopedGfxAwake awake(fKmd->pm());
    for (uint32_t i = 0; i < kNumVmids; i++) {
        uint64_t rootPhys = 0ull;
        uint64_t wakeEpoch = 0ull;
        uint32_t wakeCid = 0u;
        uint32_t mmVmidToFlush = 0u;
        bool isActive = false;
        fWakeRetire.count = 0u;

        IOLockLock(fLock);
        const uint32_t cid = fVmidOwner[i];
        if (cid > 0u && cid < kMaxClients && fClients[cid].active && fClients[cid].rootPtIdx > 0u) {
            ClientVm &c = fClients[cid];
            rootPhys = fPtPool[c.rootPtIdx].phys;
            wakeCid = cid;
            wakeEpoch = c.clientEpoch;
            isActive = true;
            c.tlbDirty = false;
            c.gfxTlbInFlight++;
            c.vmGen = ++fNextVmGen;
            if (c.pendingRetire.count > 0u) {
                fWakeRetire = c.pendingRetire;
                c.pendingRetire = {};
            }
            /* P0-1: When VCN/MMHUB survived S0i3 in DPG-idle (!hadVcnOff), also flush any live
             * MMHUB VMID before unwiring fWakeRetire so MMHUB TLB never retains stale PTEs! */
            if (!hadVcnOff && c.mmhubBound && c.boundMmVmid >= kMmFirstVmid &&
                c.boundMmVmid < kMmFirstVmid + kMmNumVmids &&
                fMmVmidOwner[c.boundMmVmid - kMmFirstVmid] == cid &&
                (c.mmTlbDirty || c.mmTlbInFlight > 0u ||
                 (fWakeRetire.count > 0u && !fWakeRetire.mmTlbFlushed))) {
                c.mmTlbDirty = false;
                c.mmTlbInFlight++;
                mmVmidToFlush = c.boundMmVmid;
            }
        }
        IOLockUnlock(fLock);

        if (!isActive) continue;
        const uint32_t vmid = kFirstVmid + i;
        const uint64_t wantBase = (rootPhys & 0x0000FFFFFFFFF000ull) | ninpia::regs::kPdeSysFlags;
        const uint32_t wantLo = static_cast<uint32_t>(wantBase);
        const uint32_t wantHi = static_cast<uint32_t>(wantBase >> 32);
        const uint32_t curLo = fKmd->rreg(ninpia::regs::kGcVmCtx0BaseLo + 2u * vmid);
        const uint32_t curHi = fKmd->rreg(ninpia::regs::kGcVmCtx0BaseLo + 2u * vmid + 1u);
        const uint32_t curCntl = fKmd->rreg(ninpia::regs::kGcVmCtx0Cntl + vmid);
        if (shouldRebindVmidOnWake(forceRebind, curLo, curHi, wantLo, wantHi,
                                   curCntl, ninpia::regs::kGcVmCtxCntlDefault)) {
            programGfxVmidRoot(vmid, rootPhys, /*allowDuringWake=*/true);
            rebound++;
        }
        flushGfxhubTlbEng17(vmid, /*allowDuringWake=*/true);
        if (mmVmidToFlush != 0u)
            flushMmhubTlbEng17(mmVmidToFlush, /*allowDuringWake=*/true);
        endTlbFlushInFlight(wakeCid, wakeEpoch, true, mmVmidToFlush != 0u);
        releaseRetireList(fWakeRetire);
    }
    return rebound;
}

void GpuVmManager::enableFaultDefaultPage(bool allowDuringWake) {
    if (!fKmd || !fKmd->hasMmio() || !fFaultPagePhys) return;
    if (!allowDuringWake && fKmd->isSleeping()) return;
    ScopedGfxAwake awake(fKmd->pm());
    const uint64_t pfn = fFaultPagePhys >> 12;
    fKmd->wreg(ninpia::regs::kGcVmL2ProtFaultDefLo, static_cast<uint32_t>(pfn));
    fKmd->wreg(ninpia::regs::kGcVmL2ProtFaultDefHi, static_cast<uint32_t>(pfn >> 32));
    /* Enable all 11 *_PROTECTION_FAULT_ENABLE_DEFAULT bits + 0x2 (matches gfxhub_v3_0_3 default page) */
    fKmd->wreg(ninpia::regs::kGcVmL2ProtFaultCntl,
               fKmd->rreg(ninpia::regs::kGcVmL2ProtFaultCntl) | 0x2u | ninpia::regs::kGcVmFaultEnableDefault);
    flushGfxhubTlbEng17(0u, allowDuringWake);
}

void GpuVmManager::configureMmhubVm(bool enable) {
    if (!fKmd || !fKmd->hasMmio()) return;
    static constexpr uint32_t kMmSaveRegs[10] = {
        ninpia::regs::kMmVmL2Cntl,
        ninpia::regs::kMmVmL2Cntl3,
        ninpia::regs::kMmVmL2Cntl4,
        ninpia::regs::kMmVmL2Cntl5,
        ninpia::regs::kMmVmFaultCntl2,
        ninpia::regs::kMmVmFaultDefLo,
        ninpia::regs::kMmVmFaultDefHi,
        ninpia::regs::kMmSysapDefLsb,
        ninpia::regs::kMmSysapDefMsb,
        ninpia::regs::kMmVmMxL1TlbCntl,
    };

    if (!enable) {
        bool doRestore = false;
        uint32_t savedSnap[10]{};
        if (fLock) IOLockLock(fLock);
        const bool wasOn = __atomic_load_n(&fMmhubOn, __ATOMIC_ACQUIRE);
        if (wasOn && fMmSavedValid) {
            doRestore = true;
            for (uint32_t i = 0; i < 10u; i++) savedSnap[i] = fMmSaved[i];
        }
        /* Detach all MMHUB bindings BEFORE wiping hardware VMID contexts (P0-5) */
        for (uint32_t i = 0; i < kMmNumVmids; i++) fMmVmidOwner[i] = 0u;
        for (uint32_t c = 1; c < kMaxClients; c++) {
            fClients[c].boundMmVmid = 0u;
            fClients[c].mmhubBound = false;
            fClients[c].mmTlbDirty = true;
            fClients[c].pendingRetire.mmTlbFlushed = false;
        }
        fMmSavedValid = false;
        if (fLock) IOLockUnlock(fLock);

        if (doRestore && !fKmd->isSleeping()) {
            for (uint32_t c = 1u; c < 16u; c++)
                fKmd->wreg(ninpia::regs::kMmVmCtx0Cntl + c, 0u);
            for (uint32_t i = 0; i < 10u; i++)
                fKmd->wreg(kMmSaveRegs[i], savedSnap[i]);
            fKmd->wreg(ninpia::regs::kMmVmL2Cntl2, 0x00000003u);
            flushMmhubTlbEng17(0u);
        }
        __atomic_store_n(&fMmhubOn, false, __ATOMIC_RELEASE);
        return;
    }

    if (fKmd->isSleeping()) return;
    bool needSave = false;
    if (fLock) IOLockLock(fLock);
    needSave = !fMmSavedValid;
    if (fLock) IOLockUnlock(fLock);
    if (needSave) {
        uint32_t snap[10]{};
        for (uint32_t i = 0; i < 10u; i++)
            snap[i] = fKmd->rreg(kMmSaveRegs[i]);
        if (fLock) IOLockLock(fLock);
        if (!fMmSavedValid) {
            for (uint32_t i = 0; i < 10u; i++) fMmSaved[i] = snap[i];
            fMmSavedValid = true;
        }
        if (fLock) IOLockUnlock(fLock);
    }

    /* Full clean-room MMHUB 3.0.1 GART/VM enable (MIT mmhub_v3_0_1):
     * Clear ENG0..17 semaphores + full 48-bit invalidation range, default fault/sysap page,
     * empty identity aperture, L2_CNTL/2/3/4/5 + MX_L1_TLB_CNTL, and VMID 1..15 contexts. */
    for (uint32_t e = 0; e < 18u; e++) {
        fKmd->wreg(ninpia::regs::kMmVmInvEng0Sem + e, 0u);
        fKmd->wreg(ninpia::regs::kMmVmInvEng0StartLo + 2u * e, 0xFFFFFFFFu);
        fKmd->wreg(ninpia::regs::kMmVmInvEng0StartLo + 2u * e + 1u, 0x0000001Fu);
    }
    if (fFaultPagePhys) {
        const uint64_t pfn = fFaultPagePhys >> 12;
        fKmd->wreg(ninpia::regs::kMmSysapDefLsb, static_cast<uint32_t>(pfn));
        fKmd->wreg(ninpia::regs::kMmSysapDefMsb, static_cast<uint32_t>(pfn >> 32));
        fKmd->wreg(ninpia::regs::kMmVmFaultDefLo, static_cast<uint32_t>(pfn));
        fKmd->wreg(ninpia::regs::kMmVmFaultDefHi, static_cast<uint32_t>(pfn >> 32));
    }
    fKmd->wreg(ninpia::regs::kMmVmIdApLowLo + 0u, 0xFFFFFFFFu);
    fKmd->wreg(ninpia::regs::kMmVmIdApLowLo + 1u, 0x0000000Fu);
    fKmd->wreg(ninpia::regs::kMmVmIdApLowLo + 2u, 0u);
    fKmd->wreg(ninpia::regs::kMmVmIdApLowLo + 3u, 0u);
    fKmd->wreg(ninpia::regs::kMmVmFaultCntl2, 0x000E0000u);
    for (uint32_t c = 1u; c < 16u; c++) {
        fKmd->wreg(ninpia::regs::kMmVmCtx0StartLo + 2u * c, 0u);
        fKmd->wreg(ninpia::regs::kMmVmCtx0StartLo + 2u * c + 1u, 0u);
        fKmd->wreg(ninpia::regs::kMmVmCtx0EndLo + 2u * c, 0xFFFFFFFFu);
        fKmd->wreg(ninpia::regs::kMmVmCtx0EndLo + 2u * c + 1u, 0x0000000Fu);
        fKmd->wreg(ninpia::regs::kMmVmCtx0Cntl + c, 0u);
    }
    fKmd->wreg(ninpia::regs::kMmVmL2Cntl3, 0x80130009u);
    fKmd->wreg(ninpia::regs::kMmVmL2Cntl4, 0x00000001u);
    fKmd->wreg(ninpia::regs::kMmVmL2Cntl5, 0x00003FE0u);
    fKmd->wreg(ninpia::regs::kMmVmL2Cntl,  0x00080E01u);
    fKmd->wreg(ninpia::regs::kMmVmL2Cntl2, 0x00000003u);
    fKmd->wreg(ninpia::regs::kMmVmMxL1TlbCntl, 0x00001859u);

    /* P0-5: Re-program every active MMHUB VMID context BEFORE publishing fMmhubOn = true
     * so concurrent submitIbs(VCN) can never observe fMmhubOn==true on a wiped CNTL=0 context! */
    uint64_t mmRoots[kMmNumVmids]{};
    IOLockLock(fLock);
    for (uint32_t i = 0; i < kMmNumVmids; i++) {
        const uint32_t cid = fMmVmidOwner[i];
        if (cid > 0u && cid < kMaxClients && fClients[cid].active && fClients[cid].rootPtIdx > 0u)
            mmRoots[i] = fPtPool[fClients[cid].rootPtIdx].phys;
    }
    IOLockUnlock(fLock);
    for (uint32_t i = 0; i < kMmNumVmids; i++) {
        if (mmRoots[i] != 0ull) {
            const uint32_t vmid = kMmFirstVmid + i;
            const uint64_t baseAddr = (mmRoots[i] & 0x0000FFFFFFFFF000ull) | ninpia::regs::kPdeSysFlags;
            fKmd->wreg(ninpia::regs::kMmVmCtx0BaseLo + vmid * 2u, static_cast<uint32_t>(baseAddr));
            fKmd->wreg(ninpia::regs::kMmVmCtx0BaseLo + vmid * 2u + 1u, static_cast<uint32_t>(baseAddr >> 32));
            fKmd->wreg(ninpia::regs::kMmVmCtx0Cntl + vmid, ninpia::regs::kGcVmCtxCntlDefault);
        }
    }
    __atomic_store_n(&fMmhubOn, true, __ATOMIC_RELEASE);
    flushMmhubTlbEng17(0u);
    for (uint32_t i = 0; i < kMmNumVmids; i++) {
        if (mmRoots[i] != 0ull) {
            flushMmhubTlbEng17(kMmFirstVmid + i);
        }
    }
}

} /* namespace ninpia::kmd */
