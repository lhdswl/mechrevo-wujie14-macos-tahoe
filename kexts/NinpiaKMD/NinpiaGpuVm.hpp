/*
 * NinpiaGpuVm.hpp — Clean-room 4-level AMD GFXHUB 3.0.3 & MMHUB 3.0.1 GPUVM manager.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#ifndef NINPIA_GPU_VM_HPP
#define NINPIA_GPU_VM_HPP

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <stdint.h>
#include "ninpia/NinpiaKmdAbi.h"
#include "NinpiaKmdPolicies.hpp"

class NinpiaKMD;

namespace ninpia::kmd {

class GpuVmManager {
public:
    static constexpr uint32_t kMaxClients     = 64u;
    static constexpr uint32_t kDefaultPtPages = 16384u;
    static constexpr uint32_t kDefaultPtHash  = 32768u;
    static constexpr uint32_t kDefaultPtCache = 1024u;
    static constexpr uint64_t kMaxRetireBytes = 128ull << 20; /* 128 MiB deferred-BO cap */
    static constexpr uint32_t kFirstVmid      = 8u;
    static constexpr uint32_t kNumVmids       = 8u;  /* GFXHUB VMIDs 8..15 */
    static constexpr uint32_t kMmFirstVmid    = 1u;
    static constexpr uint32_t kMmNumVmids     = 15u; /* Independent MMHUB VMIDs 1..15 */
    static constexpr uint32_t kMaxBoMaps      = 32u;

    struct PtRetireList {
        static constexpr uint32_t kCap = 128u;
        IOMemoryDescriptor *bufs[kCap]{};
        uint64_t ptPhys[kCap]{};
        bool     isPt[kCap]{};
        uint64_t totalBytes{0};
        uint64_t retireGfxSeq{0};
        uint64_t retireCompSeq{0};
        uint64_t retireVcnSeq{0};
        uint32_t count{0};
        bool     tlbFlushed{false};
        bool     mmTlbFlushed{false};
    };

    enum SeqQueue : uint8_t {
        kSeqGfx     = 0u,
        kSeqCompute = 1u,
        kSeqVcn     = 2u,
    };

    explicit GpuVmManager(NinpiaKMD *kmd);
    ~GpuVmManager();

    bool init();
    void teardown();

    uint32_t createClient();
    void     destroyClient(uint32_t clientId);

    IOReturn allocBo(uint32_t clientId, uint64_t size, uint64_t domains, uint64_t flags,
                     uint32_t *handleOut, uint64_t *actualSizeOut, uint32_t *placedOut);
    IOReturn importHostBo(uint32_t clientId, task_t task, uint64_t hostVa, uint64_t size,
                          uint64_t flags, uint32_t *handleOut, uint64_t *actualSizeOut, uint32_t *placedOut);
    IOReturn freeBo(uint32_t clientId, uint32_t handle);
    IOReturn freeBoBatch(uint32_t clientId, const uint32_t *handles, uint32_t count,
                         uint32_t *completedOut = nullptr);
    IOMemoryDescriptor *retainBoMemory(uint32_t clientId, uint32_t handle);

    IOReturn mapVa(uint32_t clientId, const NinpiaVmMapIn &req, bool skipPreWait = false);
    IOReturn mapVaBatch(uint32_t clientId, const NinpiaVmBatchIn &batch,
                        uint32_t *completedOut = nullptr, uint32_t *firstErrIdxOut = nullptr);
    IOReturn tryBindClientVmid(uint32_t clientId, bool needMmhub,
                               uint64_t gfxRetiredNow, uint64_t compRetiredNow, uint64_t vcnRetiredNow,
                               uint32_t *vmidOut, uint64_t *waitSeqOut,
                               uint64_t *rootPhysOut = nullptr, uint64_t *vmGenOut = nullptr,
                               PtRetireList *deferredReleaseOut = nullptr);
    void     flushTlbIfDirty(uint32_t clientId, uint32_t vmid, bool isMmhub,
                             uint64_t gfxRetiredNow, uint64_t compRetiredNow, uint64_t vcnRetiredNow,
                             PtRetireList *deferredReleaseOut = nullptr);
    void     releaseRetireList(PtRetireList &retire);
    void     recordClientSeq(uint32_t clientId, uint64_t seq, SeqQueue q = kSeqGfx);
    void     invalidateAllVmids();
    uint32_t rebindActiveGfxVmidsAfterWake(bool hadVcnOff, bool forceRebind);
    void     enableFaultDefaultPage(bool allowDuringWake = false);
    void     configureMmhubVm(bool enable);
    void     resetMmhubStateAfterWake();
    void     waitHwIdle(uint32_t timeoutMs) const;

    /* Diagnostics (lock-free atomic loads for safe concurrent sysctl/observer reads) */
    UmaPools umaPools() const;
    uint64_t gttUsedBytes() const { return __atomic_load_n(&fWiredBytes, __ATOMIC_RELAXED); }
    uint64_t hostImportBytes() const { return __atomic_load_n(&fHostImportBytes, __ATOMIC_RELAXED); }
    uint64_t ptUsedCount() const { return __atomic_load_n(&fPtUsed, __ATOMIC_RELAXED); }
    uint64_t ptCapCount() const { return fPtCap; }
    uint64_t ptSweptCount() const { return __atomic_load_n(&fPtSwept, __ATOMIC_RELAXED); }
    uint32_t tlbFlushes() const { return __atomic_load_n(&fTlbFlushes, __ATOMIC_RELAXED); }
    uint32_t tlbDeferred() const { return __atomic_load_n(&fTlbDeferred, __ATOMIC_RELAXED); }
    uint32_t tlbCoalesced() const { return __atomic_load_n(&fTlbCoalesced, __ATOMIC_RELAXED); }
    uint64_t fragPagesStamped() const { return __atomic_load_n(&fFragPages, __ATOMIC_RELAXED); }
    uint64_t contigOk() const { return __atomic_load_n(&fContigOk, __ATOMIC_RELAXED); }
    uint64_t contigFallback() const { return __atomic_load_n(&fContigFb, __ATOMIC_RELAXED); }
    uint64_t ptReclaimed() const { return __atomic_load_n(&fPtReclaimed, __ATOMIC_RELAXED); }
    uint64_t ptCacheHits() const { return __atomic_load_n(&fPtCacheHits, __ATOMIC_RELAXED); }
    uint64_t boNoMem() const { return __atomic_load_n(&fBoNoMem, __ATOMIC_RELAXED); }
    uint64_t boNoRes() const { return __atomic_load_n(&fBoNoRes, __ATOMIC_RELAXED); }
    uint64_t wiredCapHits() const { return __atomic_load_n(&fWiredCapHits, __ATOMIC_RELAXED); }
    uint64_t vmBatchCalls() const { return __atomic_load_n(&fVmBatchCalls, __ATOMIC_RELAXED); }
    uint64_t vmBatchOps() const { return __atomic_load_n(&fVmBatchOps, __ATOMIC_RELAXED); }
    bool     mmhubEnabled() const { return __atomic_load_n(&fMmhubOn, __ATOMIC_ACQUIRE); }

    /* Runtime tunables */
    int  tlbDeferEnabled{1};
    int  vmFragEnabled{1};
    int  boContigEnabled{1};
    int  boContigMaxKb{static_cast<int>(kContigDefaultMaxKb)};
    int  umaBudgetMb{0}; /* 0 = auto 75% of physical RAM (Apple Silicon style) */

private:
    struct BoMapRange {
        uint64_t gpuVa{0};
        uint64_t mapSize{0};
    };

    struct BoEntry {
        IOMemoryDescriptor *mem{nullptr};
        uint64_t   size{0};
        uint32_t   flags{0};
        bool       hostImported{false};
        bool       readOnly{false};
        bool       contiguous{false};
        bool       everMapped{false};
        bool       hasUntrackedMaps{false};
        bool       freeing{false};
        bool       inUse{false};
        BoMapRange maps[kMaxBoMaps]{};
    };

    struct PtNode {
        IOBufferMemoryDescriptor *buf{nullptr};
        uint64_t *entries{nullptr};
        uint64_t  phys{0};
        uint32_t  liveCount{0};
        uint32_t  ownerClient{0};
        uint16_t  parentIdx{0};
        uint16_t  parentSlot{0};
        uint8_t   level{0}; /* 3=PDB2 root, 2=PDB1, 1=PDB0, 0=leaf PTB */
        bool      inUse{false};
    };

    struct CachedPt {
        IOBufferMemoryDescriptor *buf{nullptr};
        uint64_t *entries{nullptr};
        uint64_t  phys{0};
    };

    struct ClientVm {
        bool     active{false};
        bool     closing{false};
        uint32_t boundVmid{0};
        uint32_t boundMmVmid{0};
        uint32_t rootPtIdx{0};
        uint32_t nextBoCursor{1};
        uint64_t clientEpoch{0};
        uint64_t vmGen{1};
        bool     tlbDirty{false};
        bool     mmTlbDirty{false};
        bool     mmhubBound{false};
        uint32_t gfxTlbInFlight{0};
        uint32_t mmTlbInFlight{0};
        uint64_t lastGfxSeq{0};
        uint64_t lastCompSeq{0};
        uint64_t lastVcnSeq{0};
        BoEntry *bos{nullptr};
        PtRetireList pendingRetire{};
    };

    void endTlbFlushInFlight(uint32_t clientId, uint64_t clientEpoch, bool didGfx, bool didMm);

    void ptHashInsertLocked(uint64_t pa, uint16_t idx);
    void ptHashRemoveLocked(uint64_t pa, uint16_t idx);
    int  ptHashFindLocked(uint64_t pa) const;
    uint32_t sweepEmptyPtsLocked(uint32_t maxReclaim, uint32_t protectA = 0u, uint32_t protectB = 0u);
    int  allocPtPage(uint32_t ownerClient, uint32_t protectA = 0u, uint32_t protectB = 0u);
    void freePtPage(int idx);
    void detachPtPageLocked(int idx, PtRetireList &retire);
    void waitClientSeqs(uint64_t gfxSeq, uint64_t compSeq, uint64_t vcnSeq, uint64_t timeoutNs) const;
    void flushAndReleaseRetireList(PtRetireList &retire, uint32_t gfxVmid, uint32_t mmVmid,
                                   IOMemoryDescriptor *extraBo,
                                   uint64_t extraGfxSeq = 0ull, uint64_t extraCompSeq = 0ull,
                                   uint64_t extraVcnSeq = 0ull);
    void unmapRangeLocked(ClientVm &c, uint64_t &gpuVa, uint64_t &remBytes, PtRetireList &retire);
    void flushGfxhubTlbEng17(uint32_t vmid, bool allowDuringWake = false);
    void flushMmhubTlbEng17(uint32_t vmid, bool allowDuringWake = false);
    void programGfxVmidRoot(uint32_t vmid, uint64_t rootPhys, bool allowDuringWake = false);
    void programMmVmidRoot(uint32_t vmid, uint64_t rootPhys, bool allowDuringWake = false);

    NinpiaKMD *fKmd{nullptr};
    IOLock    *fLock{nullptr};
    IOLock    *fTlbLock{nullptr};
    IOLock    *fMmTlbLock{nullptr};
    mutable volatile int32_t fVmHwActive{0};
    ClientVm   fClients[kMaxClients]{};
    PtNode    *fPtPool{nullptr};
    uint16_t  *fPtHash{nullptr};
    CachedPt  *fPtFreeCache{nullptr};
    uint32_t   fPtCap{kDefaultPtPages};
    uint32_t   fPtHashSize{kDefaultPtHash};
    uint32_t   fPtReclaimWatermark{12288u};
    uint32_t   fPtCacheCap{kDefaultPtCache};
    uint32_t   fPtFreeCount{0};
    uint32_t   fNextPtCursor{1};
    uint32_t   fSweepPtCursor{1};
    PtRetireList fWakeRetire{};
    uint32_t   fVmidOwner[kNumVmids]{};
    uint32_t   fNextVmidRr{0};
    uint32_t   fMmVmidOwner[kMmNumVmids]{};
    uint32_t   fNextMmVmidRr{0};
    uint64_t   fNextVmGen{1};
    uint64_t   fNextClientEpoch{1};

    IOBufferMemoryDescriptor *fFaultPage{nullptr};
    uint64_t fFaultPagePhys{0};
    volatile bool fMmhubOn{false};
    bool     fMmSavedValid{false};
    uint32_t fMmSaved[10]{};

    uint64_t fWiredBytes{0};
    uint64_t fHostImportBytes{0};
    uint64_t fPtUsed{0};
    uint64_t fPtReclaimed{0};
    uint64_t fPtSwept{0};
    uint64_t fPtCacheHits{0};
    uint64_t fFragPages{0};
    uint64_t fContigOk{0};
    uint64_t fContigFb{0};
    uint64_t fContigBackoffUntilNs{0};
    uint32_t fContigStreak{0};
    uint32_t fTlbFlushes{0};
    uint32_t fTlbDeferred{0};
    uint32_t fTlbCoalesced{0};
    volatile uint64_t fBoNoMem{0};
    volatile uint64_t fBoNoRes{0};
    volatile uint64_t fWiredCapHits{0};
    volatile uint64_t fVmBatchCalls{0};
    volatile uint64_t fVmBatchOps{0};
};

} /* namespace ninpia::kmd */

#endif /* NINPIA_GPU_VM_HPP */
