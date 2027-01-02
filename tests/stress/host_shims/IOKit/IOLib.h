/*
 * IOLib.h — Host-only IOReturn, tracked IOMallocZero/IOFree, and fast delay shims.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#ifndef NINPIA_HOST_SHIM_IOLIB_H
#define NINPIA_HOST_SHIM_IOLIB_H

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <sched.h>
#include <strings.h>
#include <unordered_map>

using IOReturn     = int32_t;
using IOByteCount  = uint64_t;
using IOOptionBits = uint32_t;

static constexpr IOReturn kIOReturnSuccess     = 0;
static constexpr IOReturn kIOReturnBadArgument = -536870206;
static constexpr IOReturn kIOReturnNoMemory    = -536870211;
static constexpr IOReturn kIOReturnNotOpen     = -536870195;
static constexpr IOReturn kIOReturnNoResources = -536870210;
static constexpr IOReturn kIOReturnNotFound    = -536870160;
static constexpr IOReturn kIOReturnVMError     = -536870198;
static constexpr IOReturn kIOReturnBusy        = -536870187;

static constexpr IOOptionBits kIODirectionOut               = 0x00000001u;
static constexpr IOOptionBits kIODirectionInOut             = 0x00000003u;
static constexpr IOOptionBits kIOMemoryPhysicallyContiguous = 0x00000010u;
static constexpr IOOptionBits kIOMemoryKernelUserShared     = 0x00001000u;

namespace ninpia::host_shim {

struct AllocTracker {
    std::mutex mu;
    std::unordered_map<void *, size_t> live;
    size_t totalLiveBytes{0};

    static AllocTracker &instance() {
        static AllocTracker inst;
        return inst;
    }

    void *allocZero(size_t sz) {
        if (sz == 0u) return nullptr;
        void *p = std::calloc(1u, sz);
        if (!p) return nullptr;
        std::lock_guard<std::mutex> g(mu);
        live[p] = sz;
        totalLiveBytes += sz;
        return p;
    }

    void freeChecked(void *p, size_t sz) {
        if (!p) return;
        {
            std::lock_guard<std::mutex> g(mu);
            auto it = live.find(p);
            if (it == live.end()) {
                std::fprintf(stderr, "FATAL: IOFree on unknown/double-freed ptr=%p sz=%zu\n", p, sz);
                std::abort();
            }
            if (it->second != sz) {
                std::fprintf(stderr, "FATAL: IOFree size mismatch ptr=%p alloc=%zu free=%zu\n",
                             p, it->second, sz);
                std::abort();
            }
            totalLiveBytes -= it->second;
            live.erase(it);
        }
        std::free(p);
    }

    size_t liveCount() {
        std::lock_guard<std::mutex> g(mu);
        return live.size();
    }

    size_t liveBytes() {
        std::lock_guard<std::mutex> g(mu);
        return totalLiveBytes;
    }
};

} /* namespace ninpia::host_shim */

static inline void *IOMallocZero(size_t sz) {
    return ninpia::host_shim::AllocTracker::instance().allocZero(sz);
}

static inline void IOFree(void *p, size_t sz) {
    ninpia::host_shim::AllocTracker::instance().freeChecked(p, sz);
}

static inline void IOSleep(uint32_t ms) {
    (void)ms;
    sched_yield();
}

static inline void IODelay(uint32_t us) {
    (void)us;
    sched_yield();
}

#ifndef OSSafeReleaseNULL
#define OSSafeReleaseNULL(inst) do { if (inst) { (inst)->release(); (inst) = nullptr; } } while (0)
#endif

#endif /* NINPIA_HOST_SHIM_IOLIB_H */
