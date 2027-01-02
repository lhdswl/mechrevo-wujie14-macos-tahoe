/*
 * IOBufferMemoryDescriptor.h — Host-only page-aligned IOBufferMemoryDescriptor shim.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#ifndef NINPIA_HOST_SHIM_IOBUFFERMEMORYDESCRIPTOR_H
#define NINPIA_HOST_SHIM_IOBUFFERMEMORYDESCRIPTOR_H

#include <IOKit/IOMemoryDescriptor.h>
#include <cstdlib>
#include <cstring>

class IOBufferMemoryDescriptor : public IOMemoryDescriptor {
public:
    IOBufferMemoryDescriptor(uint64_t capacity, IOOptionBits options, bool contig, void *backing)
        : IOMemoryDescriptor(capacity, options, /*hostImported=*/false, contig, backing) {}

    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(task_t task, IOOptionBits options,
                                                            uint64_t capacity, uint64_t physicalMask) {
        (void)task;
        (void)physicalMask;
        auto &st = ninpia::host_shim::MemOracleState::instance();
        if (st.failAllAlloc.load(std::memory_order_acquire))
            return nullptr;
        const bool contig = (options & kIOMemoryPhysicallyContiguous) != 0u;
        if (contig && capacity > 4096ull) {
            bool expected = true;
            if (st.failNextContigAlloc.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
                return nullptr;
            }
        }
        return allocInternal(capacity, options, contig);
    }

    static IOBufferMemoryDescriptor *withOptions(IOOptionBits options, uint64_t capacity,
                                                 uint64_t alignment = 0ull) {
        (void)alignment;
        if (ninpia::host_shim::MemOracleState::instance().failAllAlloc.load(std::memory_order_acquire))
            return nullptr;
        const bool contig = (options & kIOMemoryPhysicallyContiguous) != 0u;
        return allocInternal(capacity, options, contig);
    }

    void *getBytesNoCopy() const { return bytes_; }

private:
    static IOBufferMemoryDescriptor *allocInternal(uint64_t capacity, IOOptionBits options, bool contig) {
        if (capacity == 0ull) return nullptr;
        const uint64_t allocLen = (capacity + 4095ull) & ~4095ull;
        void *mem = nullptr;
        if (posix_memalign(&mem, 4096u, static_cast<size_t>(allocLen)) != 0 || !mem)
            return nullptr;
        std::memset(mem, 0, static_cast<size_t>(allocLen));
        return new IOBufferMemoryDescriptor(allocLen, options, contig, mem);
    }
};

#endif /* NINPIA_HOST_SHIM_IOBUFFERMEMORYDESCRIPTOR_H */
