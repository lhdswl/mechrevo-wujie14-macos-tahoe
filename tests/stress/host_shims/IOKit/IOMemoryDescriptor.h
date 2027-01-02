/*
 * IOMemoryDescriptor.h — Host-only ref-counted, wire-tracked IOMemoryDescriptor shim.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#ifndef NINPIA_HOST_SHIM_IOMEMORYDESCRIPTOR_H
#define NINPIA_HOST_SHIM_IOMEMORYDESCRIPTOR_H

#include <IOKit/IOLib.h>
#include <mach/vm_param.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <vector>

class IOMemoryDescriptor;

namespace ninpia::host_shim {

struct PhysSeg {
    uint64_t phys;
    uint64_t len;
};

struct MemOracleState {
    std::atomic<uint64_t> nextPhys{0x0000000100000000ull};
    std::atomic<uint64_t> nextDescId{1ull};
    std::atomic<int64_t>  liveDescriptors{0};
    std::atomic<int64_t>  livePrepared{0};
    std::atomic<uint64_t> totalCompletes{0};
    std::atomic<uint64_t> hostImportCompletes{0};

    /* Optional fault injection (atomic, thread-safe) */
    std::atomic<bool>    failNextContigAlloc{false};
    std::atomic<bool>    failNextHostRwPrepare{false};
    std::atomic<bool>    failAllAlloc{false};
    std::atomic<int32_t> failGetPhysSegAfterN{-1}; /* >=0: fail getPhysicalSegment after N successful calls */

    /* PA -> VA map for 4 KiB page-table pages so shadow walker can inspect live HW PTs */
    std::mutex paMu;
    std::unordered_map<uint64_t, uint64_t *> ptPaToVa;

    /* Complete/release observer hooks (installed by tests before spawning workers) */
    std::mutex hookMu;
    std::function<void(IOMemoryDescriptor *)> onCompleteHook;

    static MemOracleState &instance() {
        static MemOracleState inst;
        return inst;
    }

    uint64_t allocPhysRange(uint64_t bytes, uint64_t alignBytes) {
        if (alignBytes < 4096ull) alignBytes = 4096ull;
        uint64_t cur = nextPhys.load(std::memory_order_relaxed);
        for (;;) {
            const uint64_t aligned = (cur + alignBytes - 1ull) & ~(alignBytes - 1ull);
            /* Leave a 4 KiB guard page between independent segments so contiguous checks stay honest */
            const uint64_t next = aligned + bytes + 4096ull;
            if (nextPhys.compare_exchange_weak(cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return aligned;
            }
        }
    }

    void registerPtPage(uint64_t pa, uint64_t *va) {
        std::lock_guard<std::mutex> g(paMu);
        ptPaToVa[pa] = va;
    }

    void unregisterPtPage(uint64_t pa) {
        std::lock_guard<std::mutex> g(paMu);
        ptPaToVa.erase(pa);
    }

    uint64_t *lookupPtVa(uint64_t pa) {
        std::lock_guard<std::mutex> g(paMu);
        auto it = ptPaToVa.find(pa);
        return (it != ptPaToVa.end()) ? it->second : nullptr;
    }

    void setOnCompleteHook(std::function<void(IOMemoryDescriptor *)> fn) {
        std::lock_guard<std::mutex> g(hookMu);
        onCompleteHook = std::move(fn);
    }

    void notifyComplete(IOMemoryDescriptor *md) {
        std::function<void(IOMemoryDescriptor *)> fn;
        {
            std::lock_guard<std::mutex> g(hookMu);
            fn = onCompleteHook;
        }
        if (fn) fn(md);
    }

    void resetHooksAndFaults() {
        setOnCompleteHook(nullptr);
        failNextContigAlloc.store(false, std::memory_order_release);
        failNextHostRwPrepare.store(false, std::memory_order_release);
        failAllAlloc.store(false, std::memory_order_release);
        failGetPhysSegAfterN.store(-1, std::memory_order_release);
    }
};

} /* namespace ninpia::host_shim */

class IOMemoryDescriptor {
public:
    IOMemoryDescriptor(uint64_t length, IOOptionBits options, bool hostImported, bool contiguous, void *backing)
        : descId_(ninpia::host_shim::MemOracleState::instance().nextDescId.fetch_add(1ull, std::memory_order_relaxed)),
          length_(length),
          options_(options),
          hostImported_(hostImported),
          contiguous_(contiguous),
          bytes_(backing) {
        auto &st = ninpia::host_shim::MemOracleState::instance();
        st.liveDescriptors.fetch_add(1, std::memory_order_acq_rel);
        buildSegments(length, contiguous);
    }

    virtual ~IOMemoryDescriptor() {
        if (preparedCount_.load(std::memory_order_acquire) != 0) {
            std::fprintf(stderr, "FATAL: IOMemoryDescriptor id=%llu destroyed while still prepared (%d)!\n",
                         static_cast<unsigned long long>(descId_),
                         preparedCount_.load(std::memory_order_acquire));
            std::abort();
        }
        if (bytes_) {
            std::free(bytes_);
            bytes_ = nullptr;
        }
        ninpia::host_shim::MemOracleState::instance().liveDescriptors.fetch_sub(1, std::memory_order_acq_rel);
    }

    static IOMemoryDescriptor *withAddressRange(uint64_t address, uint64_t length,
                                                IOOptionBits options, task_t task) {
        (void)address;
        if (!task || length == 0ull || (length & 4095ull) != 0ull)
            return nullptr;
        if (ninpia::host_shim::MemOracleState::instance().failAllAlloc.load(std::memory_order_acquire))
            return nullptr;
        return new IOMemoryDescriptor(length, options, /*hostImported=*/true, /*contiguous=*/false, nullptr);
    }

    virtual IOReturn prepare(IOOptionBits options = 0u) {
        (void)options;
        auto &st = ninpia::host_shim::MemOracleState::instance();
        if (hostImported_ && (options_ == kIODirectionInOut)) {
            bool expected = true;
            if (st.failNextHostRwPrepare.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
                return kIOReturnVMError;
            }
        }
        const int32_t prev = preparedCount_.fetch_add(1, std::memory_order_acq_rel);
        if (prev != 0) {
            std::fprintf(stderr, "FATAL: IOMemoryDescriptor id=%llu double prepare (prev=%d)!\n",
                         static_cast<unsigned long long>(descId_), prev);
            std::abort();
        }
        st.livePrepared.fetch_add(1, std::memory_order_acq_rel);
        if (bytes_ && length_ == 4096ull && segs_.size() == 1u) {
            st.registerPtPage(segs_[0].phys, static_cast<uint64_t *>(bytes_));
        }
        return kIOReturnSuccess;
    }

    virtual IOReturn complete(IOOptionBits options = 0u) {
        (void)options;
        auto &st = ninpia::host_shim::MemOracleState::instance();
        const int32_t prev = preparedCount_.fetch_sub(1, std::memory_order_acq_rel);
        if (prev != 1) {
            std::fprintf(stderr, "FATAL: IOMemoryDescriptor id=%llu invalid complete (prev=%d)!\n",
                         static_cast<unsigned long long>(descId_), prev);
            std::abort();
        }
        st.notifyComplete(this);
        if (bytes_ && length_ == 4096ull && segs_.size() == 1u) {
            st.unregisterPtPage(segs_[0].phys);
        }
        st.livePrepared.fetch_sub(1, std::memory_order_acq_rel);
        st.totalCompletes.fetch_add(1ull, std::memory_order_relaxed);
        if (hostImported_) {
            st.hostImportCompletes.fetch_add(1ull, std::memory_order_relaxed);
        }
        return kIOReturnSuccess;
    }

    void retain() {
        const int32_t prev = refCount_.fetch_add(1, std::memory_order_relaxed);
        if (prev < 1) {
            std::fprintf(stderr, "FATAL: IOMemoryDescriptor id=%llu retain after free (prev=%d)!\n",
                         static_cast<unsigned long long>(descId_), prev);
            std::abort();
        }
    }

    void release() {
        const int32_t prev = refCount_.fetch_sub(1, std::memory_order_acq_rel);
        if (prev < 1) {
            std::fprintf(stderr, "FATAL: IOMemoryDescriptor id=%llu double release (prev=%d)!\n",
                         static_cast<unsigned long long>(descId_), prev);
            std::abort();
        }
        if (prev == 1) {
            delete this;
        }
    }

    uint64_t getLength() const { return length_; }

    uint64_t getPhysicalSegment(uint64_t offset, IOByteCount *lengthOfSegment) const {
        if (preparedCount_.load(std::memory_order_acquire) <= 0) {
            std::fprintf(stderr, "FATAL: getPhysicalSegment() called on unwired IOMemoryDescriptor id=%llu!\n",
                         static_cast<unsigned long long>(descId_));
            std::abort();
        }
        auto &st = ninpia::host_shim::MemOracleState::instance();
        int32_t n = st.failGetPhysSegAfterN.load(std::memory_order_acquire);
        while (n >= 0) {
            if (n == 0) {
                if (st.failGetPhysSegAfterN.compare_exchange_weak(n, -1, std::memory_order_acq_rel)) {
                    if (lengthOfSegment) *lengthOfSegment = 0ull;
                    return 0ull;
                }
            } else {
                if (st.failGetPhysSegAfterN.compare_exchange_weak(n, n - 1, std::memory_order_acq_rel)) {
                    break;
                }
            }
        }
        if (offset >= length_) {
            if (lengthOfSegment) *lengthOfSegment = 0ull;
            return 0ull;
        }
        uint64_t cursor = 0ull;
        for (const auto &seg : segs_) {
            if (offset < cursor + seg.len) {
                const uint64_t inSeg = offset - cursor;
                if (lengthOfSegment) *lengthOfSegment = seg.len - inSeg;
                return seg.phys + inSeg;
            }
            cursor += seg.len;
        }
        if (lengthOfSegment) *lengthOfSegment = 0ull;
        return 0ull;
    }

    /* Host test inspection helpers */
    uint64_t hostDescId() const { return descId_; }
    bool     hostIsImported() const { return hostImported_; }
    bool     hostIsContiguous() const { return contiguous_; }
    bool     hostIsPrepared() const { return preparedCount_.load(std::memory_order_acquire) > 0; }
    const std::vector<ninpia::host_shim::PhysSeg> &hostSegments() const { return segs_; }

protected:
    void buildSegments(uint64_t len, bool contig) {
        auto &st = ninpia::host_shim::MemOracleState::instance();
        if (contig || len <= 4096ull) {
            uint64_t align = 4096ull;
            if (len >= (1ull << 20))      align = 1ull << 20;
            else if (len >= (256ull << 10)) align = 256ull << 10;
            else if (len >= (64ull << 10))  align = 64ull << 10;
            segs_.push_back({st.allocPhysRange(len, align), len});
            return;
        }
        /* Deterministic varied scattering so 4K, 64K, and 256K PTE_FRAG + partial-split paths all trigger */
        uint64_t rem = len;
        uint64_t stepIdx = descId_;
        while (rem > 0ull) {
            uint64_t chunk = 4096ull;
            uint64_t align = 4096ull;
            const uint64_t kind = (stepIdx++) % 5u;
            if (kind == 0u && rem >= (256ull << 10)) {
                chunk = 256ull << 10;
                align = 256ull << 10;
            } else if (kind == 1u && rem >= (64ull << 10)) {
                chunk = 64ull << 10;
                align = 64ull << 10;
            } else if (kind == 2u && rem >= (16ull << 10)) {
                chunk = 16ull << 10;
            } else if (kind == 3u && rem >= (12ull << 10)) {
                chunk = 12ull << 10;
            } else {
                chunk = 4096ull;
            }
            if (chunk > rem) chunk = rem;
            segs_.push_back({st.allocPhysRange(chunk, align), chunk});
            rem -= chunk;
        }
    }

    uint64_t descId_;
    uint64_t length_;
    IOOptionBits options_;
    bool hostImported_;
    bool contiguous_;
    void *bytes_;
    std::atomic<int32_t> refCount_{1};
    std::atomic<int32_t> preparedCount_{0};
    std::vector<ninpia::host_shim::PhysSeg> segs_;
};

#endif /* NINPIA_HOST_SHIM_IOMEMORYDESCRIPTOR_H */
