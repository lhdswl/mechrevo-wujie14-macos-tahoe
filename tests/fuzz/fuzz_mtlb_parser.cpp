// SPDX-License-Identifier: MIT
// Copyright (c) 2026 ninpia Contributors
//
// fuzz_mtlb_parser.cpp — libFuzzer + ASan+UBSan target for Apple Metal library
// container parser (MTLB, FAT32 universal containers, legacy no-MDSZ MTLB,
// LLVM bitcode wrapper/raw unwrapping, and two-part SHA-256 differential check).

#include "air_to_nir/mtlb_parser.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

static void verify_archive_bounds(const uint8_t *data, size_t size,
                                  const nm::air::MtlbArchive &arch) {
    if (arch.slice_offset > size || arch.slice_size > size - arch.slice_offset) {
        std::abort();
    }
    const uintptr_t base = reinterpret_cast<uintptr_t>(data);
    const uintptr_t end = base + size;
    for (const auto &fn : arch.functions) {
        if (fn.wrapper_ptr != nullptr) {
            const uintptr_t p = reinterpret_cast<uintptr_t>(fn.wrapper_ptr);
            if (p < base || p > end || fn.wrapper_size > static_cast<size_t>(end - p)) {
                std::abort();
            }
        }
        if (fn.has_bitcode) {
            if (fn.bitcode_ptr == nullptr || fn.bitcode_size < 4u) {
                std::abort();
            }
            const uintptr_t p = reinterpret_cast<uintptr_t>(fn.bitcode_ptr);
            if (p < base || p > end || fn.bitcode_size > static_cast<size_t>(end - p)) {
                std::abort();
            }
            if (fn.wrapper_ptr != nullptr) {
                const uintptr_t wp = reinterpret_cast<uintptr_t>(fn.wrapper_ptr);
                const uintptr_t wend = wp + fn.wrapper_size;
                if (p < wp || p > wend || fn.bitcode_size > static_cast<size_t>(wend - p)) {
                    std::abort();
                }
            }
        }
    }
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    std::string err;

    // 1. Direct slice locator
    size_t slice_off = 0u, slice_sz = 0u;
    if (nm::air::locate_mtlb_slice(data, size, slice_off, slice_sz, err)) {
        if (slice_off > size || slice_sz > size - slice_off) {
            std::abort();
        }
    }

    // 2. Direct bitcode unwrap
    const uint8_t *bc_ptr = nullptr;
    size_t bc_sz = 0u;
    if (nm::air::unwrap_bitcode(data, size, bc_ptr, bc_sz, err)) {
        const uintptr_t base = reinterpret_cast<uintptr_t>(data);
        const uintptr_t p = reinterpret_cast<uintptr_t>(bc_ptr);
        if (bc_ptr == nullptr || bc_sz < 4u || p < base || p > base + size ||
            bc_sz > static_cast<size_t>((base + size) - p)) {
            std::abort();
        }
    }

    // 3. Full MTLB parse (verify_sha256 = false)
    nm::air::MtlbArchive arch;
    if (nm::air::parse_mtlb(data, size, /*verify_sha256=*/false, arch, err)) {
        verify_archive_bounds(data, size, arch);
        if (!arch.functions.empty()) {
            const auto *f0 = arch.find_function(arch.functions[0].name);
            if (f0 == nullptr) std::abort();
            (void)arch.find_function("__ninpia_nonexistent_fn__");
            (void)arch.find_function("*");
        }
    }

    // 4. Full MTLB parse (verify_sha256 = true)
    nm::air::MtlbArchive arch_sha;
    if (nm::air::parse_mtlb(data, size, /*verify_sha256=*/true, arch_sha, err)) {
        verify_archive_bounds(data, size, arch_sha);
    }

    // 5. Differential SHA-256 check (1-part vs 2-part split) on compact inputs
    if (size > 0u && size <= 4096u) {
        const size_t split = static_cast<size_t>(data[0]) % (size + 1u);
        uint8_t d1[32] = {}, d2[32] = {};
        nm::air::sha256_bytes(data, size, d1);
        if (!nm::air::sha256_bytes_two_part(data, split, data + split, size - split, d2)) {
            std::abort();
        }
        if (std::memcmp(d1, d2, 32u) != 0) {
            std::abort();
        }
    }

    return 0;
}
