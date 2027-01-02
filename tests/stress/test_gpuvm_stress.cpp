/*
 * test_gpuvm_stress.cpp — Host TSan + ASan/UBSan randomized stress & shadow-oracle suite
 *                         compiled directly against production kexts/NinpiaKMD/NinpiaGpuVm.cpp.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include "host_kmd_mock.hpp"
#include "NinpiaGpuVm.hpp"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

extern "C" uint64_t max_mem = 16ull << 30;

namespace {

using namespace ninpia::kmd;
using namespace ninpia::host_shim;

struct Rng64 {
    uint64_t state;
    explicit Rng64(uint64_t seed) : state(seed ? seed : 0x9E3779B97F4A7C15ull) {}
    uint64_t next() {
        uint64_t x = state;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        state = x;
        return x * 0x2545F4914F6CDD1Dull;
    }
    uint64_t range(uint64_t n) { return (n > 0u) ? (next() % n) : 0ull; }
    bool chance(uint32_t num, uint32_t den) { return (next() % den) < num; }
};

uint64_t getStressSeed() {
    if (const char *env = std::getenv("NINPIA_STRESS_SEED")) {
        char *end = nullptr;
        uint64_t v = std::strtoull(env, &end, 0);
        if (end && end != env && v != 0ull) return v;
    }
    return 0xA1B2C3D4E5F60718ull;
}

#define STRESS_CHECK(cond, fmt, ...)                                                               \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL [%s:%d]: " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__);    \
            std::abort();                                                                          \
        }                                                                                          \
    } while (0)

void assertZeroLeaks(const char *tag, NinpiaKMD &kmd, GpuVmManager &vm) {
    STRESS_CHECK(vm.ptUsedCount() == 0ull, "%s: ptUsedCount=%llu != 0", tag,
                 static_cast<unsigned long long>(vm.ptUsedCount()));
    STRESS_CHECK(vm.gttUsedBytes() == 0ull, "%s: gttUsedBytes=%llu != 0", tag,
                 static_cast<unsigned long long>(vm.gttUsedBytes()));
    STRESS_CHECK(vm.hostImportBytes() == 0ull, "%s: hostImportBytes=%llu != 0", tag,
                 static_cast<unsigned long long>(vm.hostImportBytes()));
    STRESS_CHECK(MemOracleState::instance().liveDescriptors.load(std::memory_order_acquire) == 0,
                 "%s: leaked IOMemoryDescriptors=%lld", tag,
                 static_cast<long long>(MemOracleState::instance().liveDescriptors.load()));
    STRESS_CHECK(MemOracleState::instance().livePrepared.load(std::memory_order_acquire) == 0,
                 "%s: leaked prepared descriptors=%lld", tag,
                 static_cast<long long>(MemOracleState::instance().livePrepared.load()));
    STRESS_CHECK(AllocTracker::instance().liveCount() == 0u, "%s: leaked IOMallocZero blocks=%zu (%zu B)",
                 tag, AllocTracker::instance().liveCount(), AllocTracker::instance().liveBytes());
    STRESS_CHECK(kmd.pm()->awakeRef() == 0, "%s: SmuPmEngine awakeRef=%d != 0", tag, kmd.pm()->awakeRef());
    STRESS_CHECK(!kmd.mmSemHeld(), "%s: MMHUB ENG17 semaphore leaked held!", tag);
}

/* Walk a live 4-level GFX11 page table from rootPhys and return the leaf PTE (0 if unmapped). */
uint64_t walkHwPte(uint64_t rootPhys, uint64_t gpuVa) {
    auto &mo = MemOracleState::instance();
    const uint64_t *pdb2 = mo.lookupPtVa(rootPhys);
    if (!pdb2) return 0ull;
    const uint32_t i2 = static_cast<uint32_t>((gpuVa >> 39) & 0x1FFu);
    const uint64_t e2 = pdb2[i2];
    if (!(e2 & ninpia::regs::kPteValid)) return 0ull;
    const uint64_t *pdb1 = mo.lookupPtVa(e2 & 0x0000FFFFFFFFF000ull);
    STRESS_CHECK(pdb1 != nullptr, "dangling PDB1 PA=0x%llx for VA=0x%llx",
                 static_cast<unsigned long long>(e2 & 0x0000FFFFFFFFF000ull),
                 static_cast<unsigned long long>(gpuVa));
    const uint32_t i1 = static_cast<uint32_t>((gpuVa >> 30) & 0x1FFu);
    const uint64_t e1 = pdb1[i1];
    if (!(e1 & ninpia::regs::kPteValid)) return 0ull;
    const uint64_t *pdb0 = mo.lookupPtVa(e1 & 0x0000FFFFFFFFF000ull);
    STRESS_CHECK(pdb0 != nullptr, "dangling PDB0 PA=0x%llx for VA=0x%llx",
                 static_cast<unsigned long long>(e1 & 0x0000FFFFFFFFF000ull),
                 static_cast<unsigned long long>(gpuVa));
    const uint32_t i0 = static_cast<uint32_t>((gpuVa >> 21) & 0x1FFu);
    const uint64_t e0 = pdb0[i0];
    if (!(e0 & ninpia::regs::kPteValid)) return 0ull;
    const uint64_t *ptb = mo.lookupPtVa(e0 & 0x0000FFFFFFFFF000ull);
    STRESS_CHECK(ptb != nullptr, "dangling PTB PA=0x%llx for VA=0x%llx",
                 static_cast<unsigned long long>(e0 & 0x0000FFFFFFFFF000ull),
                 static_cast<unsigned long long>(gpuVa));
    const uint32_t il = static_cast<uint32_t>((gpuVa >> 12) & 0x1FFu);
    return ptb[il];
}

/* Verify that every leaf PT reachable from rootPhys has valid, uniform PTE_FRAG groups. */
uint64_t auditAllLeafFragGroups(uint64_t rootPhys) {
    auto &mo = MemOracleState::instance();
    const uint64_t *pdb2 = mo.lookupPtVa(rootPhys);
    STRESS_CHECK(pdb2 != nullptr, "root PDB2 PA=0x%llx missing", static_cast<unsigned long long>(rootPhys));
    uint64_t validPages = 0ull;
    for (uint32_t i2 = 0; i2 < 512u; i2++) {
        if (!(pdb2[i2] & ninpia::regs::kPteValid)) continue;
        const uint64_t *pdb1 = mo.lookupPtVa(pdb2[i2] & 0x0000FFFFFFFFF000ull);
        STRESS_CHECK(pdb1 != nullptr, "dangling PDB1 at i2=%u", i2);
        for (uint32_t i1 = 0; i1 < 512u; i1++) {
            if (!(pdb1[i1] & ninpia::regs::kPteValid)) continue;
            const uint64_t *pdb0 = mo.lookupPtVa(pdb1[i1] & 0x0000FFFFFFFFF000ull);
            STRESS_CHECK(pdb0 != nullptr, "dangling PDB0 at i2=%u i1=%u", i2, i1);
            for (uint32_t i0 = 0; i0 < 512u; i0++) {
                if (!(pdb0[i0] & ninpia::regs::kPteValid)) continue;
                const uint64_t *ptb = mo.lookupPtVa(pdb0[i0] & 0x0000FFFFFFFFF000ull);
                STRESS_CHECK(ptb != nullptr, "dangling PTB at i2=%u i1=%u i0=%u", i2, i1, i0);
                for (uint32_t il = 0; il < 512u; il++) {
                    const uint64_t pte = ptb[il];
                    if (!(pte & ninpia::regs::kPteValid)) continue;
                    validPages++;
                    const uint32_t fb = static_cast<uint32_t>((pte >> ninpia::regs::kPteFragShift) & 0x1Fu);
                    if (fb == 0u) continue;
                    STRESS_CHECK(fb == 4u || fb == 6u || fb == 8u, "unexpected frag=%u at il=%u", fb, il);
                    const uint32_t span = 1u << fb;
                    const uint32_t base = il & ~(span - 1u);
                    if (il == base) {
                        const uint64_t basePa = ptb[base] & 0x0000FFFFFFFFF000ull;
                        STRESS_CHECK((basePa & ((static_cast<uint64_t>(span) << 12) - 1ull)) == 0ull,
                                     "unaligned frag=%u basePa=0x%llx", fb,
                                     static_cast<unsigned long long>(basePa));
                        for (uint32_t k = 0; k < span; k++) {
                            const uint64_t sib = ptb[base + k];
                            STRESS_CHECK((sib & ninpia::regs::kPteValid) != 0ull,
                                         "broken PTE_FRAG=%u group: invalid sibling base=%u k=%u", fb, base, k);
                            const uint32_t sfb =
                                static_cast<uint32_t>((sib >> ninpia::regs::kPteFragShift) & 0x1Fu);
                            STRESS_CHECK(sfb == fb,
                                         "mismatched PTE_FRAG sibling base=%u k=%u got=%u want=%u",
                                         base, k, sfb, fb);
                            const uint64_t sibPa = sib & 0x0000FFFFFFFFF000ull;
                            STRESS_CHECK(sibPa == basePa + (static_cast<uint64_t>(k) << 12),
                                         "non-contiguous PTE_FRAG sibling base=%u k=%u", base, k);
                        }
                    }
                }
            }
        }
    }
    return validPages;
}

/* ---- Suite 1: Single-Client Shadow-Model Bit-Exact Equivalence (12,000 random ops) ---- */
void runShadowEquivalenceSuite(uint64_t seed) {
    max_mem = 16ull << 30;
    MemOracleState::instance().resetHooksAndFaults();
    NinpiaKMD kmd;
    GpuVmManager vm(&kmd);
    STRESS_CHECK(vm.init(), "Suite1: vm.init() failed");
    vm.configureMmhubVm(true);

    const uint32_t cid = vm.createClient();
    STRESS_CHECK(cid != 0u, "Suite1: createClient() failed");

    uint32_t gfxVmid = 0u, mmVmid = 0u;
    uint64_t rootPhys = 0ull, vmGen = 0ull;
    STRESS_CHECK(vm.tryBindClientVmid(cid, false, 0, 0, 0, &gfxVmid, nullptr, &rootPhys, &vmGen) == kIOReturnSuccess,
                 "Suite1: initial GFX VMID bind failed");
    STRESS_CHECK(rootPhys != 0ull && gfxVmid >= GpuVmManager::kFirstVmid, "Suite1: bad rootPhys/gfxVmid");
    STRESS_CHECK(vm.tryBindClientVmid(cid, true, 0, 0, 0, &mmVmid, nullptr) == kIOReturnSuccess,
                 "Suite1: initial MMHUB VMID bind failed");

    struct ShadowBo {
        uint32_t handle{0};
        uint64_t size{0};
        bool     hostImported{false};
        bool     readOnly{false};
        std::vector<uint64_t> pagePas; /* exact PA per 4 KiB page */
        std::vector<std::pair<uint64_t, uint64_t>> trackedRanges;
        bool     hasUntracked{false};
    };
    struct ShadowPage {
        uint64_t pa{0};
        bool     readOnly{false};
        bool     exec{false};
    };

    std::unordered_map<uint32_t, ShadowBo> bos;
    std::unordered_map<uint64_t, ShadowPage> shadowVa;
    uint64_t shadowGttBytes = 0ull;
    uint64_t shadowHostBytes = 0ull;

    /* Candidate VA pool spanning both canonical low and canonical high 48-bit halves */
    static constexpr uint64_t kVaBases[6] = {
        0x0000000100000000ull,
        0x0000000100200000ull,
        0x0000000100400000ull,
        0xFFFF800000000000ull,
        0xFFFF800000200000ull,
        0xFFFF800040000000ull,
    };

    Rng64 rng(seed ^ 0x1111222233334444ull);
    uint32_t opCounts[8]{};
    const uint32_t kTotalOps = 12000u;

    auto verifyShadow = [&](uint32_t step) {
        const uint64_t hwPages = auditAllLeafFragGroups(rootPhys);
        STRESS_CHECK(hwPages == shadowVa.size(),
                     "Suite1 step=%u: hw valid page count=%llu != shadow=%zu",
                     step, static_cast<unsigned long long>(hwPages), shadowVa.size());
        for (const auto &kv : shadowVa) {
            const uint64_t pte = walkHwPte(rootPhys, kv.first);
            STRESS_CHECK((pte & ninpia::regs::kPteValid) != 0ull,
                         "Suite1 step=%u: missing valid PTE at VA=0x%llx",
                         step, static_cast<unsigned long long>(kv.first));
            STRESS_CHECK((pte & 0x0000FFFFFFFFF000ull) == kv.second.pa,
                         "Suite1 step=%u: PA mismatch at VA=0x%llx got=0x%llx want=0x%llx",
                         step, static_cast<unsigned long long>(kv.first),
                         static_cast<unsigned long long>(pte & 0x0000FFFFFFFFF000ull),
                         static_cast<unsigned long long>(kv.second.pa));
            const bool hwWritable = (pte & ninpia::regs::kPteWriteable) != 0ull;
            const bool hwExec = (pte & ninpia::regs::kPteExecutable) != 0ull;
            STRESS_CHECK(hwWritable == !kv.second.readOnly,
                         "Suite1 step=%u: RW mismatch at VA=0x%llx", step,
                         static_cast<unsigned long long>(kv.first));
            STRESS_CHECK(hwExec == kv.second.exec,
                         "Suite1 step=%u: EXEC mismatch at VA=0x%llx", step,
                         static_cast<unsigned long long>(kv.first));
        }
        STRESS_CHECK(vm.gttUsedBytes() == shadowGttBytes,
                     "Suite1 step=%u: gttUsedBytes=%llu != shadow=%llu", step,
                     static_cast<unsigned long long>(vm.gttUsedBytes()),
                     static_cast<unsigned long long>(shadowGttBytes));
        STRESS_CHECK(vm.hostImportBytes() == shadowHostBytes,
                     "Suite1 step=%u: hostImportBytes=%llu != shadow=%llu", step,
                     static_cast<unsigned long long>(vm.hostImportBytes()),
                     static_cast<unsigned long long>(shadowHostBytes));
    };

    auto applyShadowMap = [&](const ShadowBo &bo, uint64_t gpuVa, uint64_t boOff, uint64_t mapSize, bool exec) {
        const uint64_t nPages = mapSize >> 12;
        const uint64_t offPages = boOff >> 12;
        for (uint64_t p = 0; p < nPages; p++) {
            shadowVa[gpuVa + (p << 12)] = {bo.pagePas[offPages + p], bo.readOnly, exec};
        }
    };
    auto applyShadowUnmap = [&](uint64_t gpuVa, uint64_t mapSize) {
        const uint64_t nPages = mapSize >> 12;
        for (uint64_t p = 0; p < nPages; p++) {
            shadowVa.erase(gpuVa + (p << 12));
        }
    };
    auto trackBoMap = [&](ShadowBo &bo, uint64_t gpuVa, uint64_t mapSize) {
        for (auto &r : bo.trackedRanges) {
            if (r.first == gpuVa && r.second == mapSize) return;
        }
        for (auto &r : bo.trackedRanges) {
            if (r.first + r.second == gpuVa) {
                r.second += mapSize;
                return;
            }
        }
        if (bo.trackedRanges.size() < GpuVmManager::kMaxBoMaps) {
            bo.trackedRanges.push_back({gpuVa, mapSize});
        } else {
            bo.hasUntracked = true;
        }
    };

    for (uint32_t step = 0; step < kTotalOps; step++) {
        if ((step % 500u) == 0u) {
            vm.tlbDeferEnabled = rng.chance(3, 4) ? 1 : 0;
        }
        const uint64_t roll = rng.range(100u);

        if (roll < 24u && bos.size() < 48u) {
            /* Alloc normal BO or importHostBo */
            static constexpr uint64_t kSizes[7] = {
                4096ull, 16384ull, 65536ull, 131072ull, 262144ull, 524288ull, 1048576ull
            };
            const uint64_t sz = kSizes[rng.range(7u)];
            const bool doHostImport = rng.chance(1, 3);
            uint32_t h = 0u, placed = 0u;
            uint64_t actSz = 0ull;
            bool readOnly = false;
            IOReturn rc = kIOReturnSuccess;
            if (doHostImport) {
                readOnly = rng.chance(1, 3);
                const uint64_t importFlags = readOnly ? NINPIA_BO_F_READONLY : 0ull;
                if (!readOnly && rng.chance(1, 16)) {
                    /* Exercise RW->RO fallback in importHostBo (pass RW flags=0, fail RW prepare!) */
                    MemOracleState::instance().failNextHostRwPrepare.store(true, std::memory_order_release);
                    readOnly = true;
                }
                rc = vm.importHostBo(cid, kernel_task, 0x10000000ull + (step << 12), sz,
                                     importFlags, &h, &actSz, &placed);
            } else {
                if (rng.chance(1, 12)) {
                    MemOracleState::instance().failNextContigAlloc.store(true, std::memory_order_release);
                }
                rc = vm.allocBo(cid, sz, NINPIA_DOMAIN_GTT, NINPIA_BO_F_CPU_ACCESS, &h, &actSz, &placed);
            }
            STRESS_CHECK(rc == kIOReturnSuccess && h != 0u && actSz == sz,
                         "Suite1 step=%u: alloc/import failed rc=%d", step, rc);
            IOMemoryDescriptor *md = vm.retainBoMemory(cid, h);
            STRESS_CHECK(md != nullptr, "Suite1 step=%u: retainBoMemory failed", step);
            ShadowBo sb;
            sb.handle = h;
            sb.size = actSz;
            sb.hostImported = doHostImport;
            sb.readOnly = readOnly;
            sb.pagePas.resize(actSz >> 12);
            for (uint64_t off = 0; off < actSz; off += 4096ull) {
                IOByteCount segLen = 0;
                const uint64_t pa = md->getPhysicalSegment(off, &segLen);
                STRESS_CHECK(pa != 0ull && segLen >= 4096ull, "Suite1: bad phys segment");
                sb.pagePas[off >> 12] = pa;
            }
            md->release();
            bos[h] = std::move(sb);
            if (doHostImport) shadowHostBytes += actSz;
            else              shadowGttBytes += actSz;
            opCounts[0]++;
        } else if (roll < 56u && !bos.empty()) {
            /* MAP / REPLACE (aligned 64K/256K/1M or unaligned mid-fragment partial overwrite!) */
            auto it = bos.begin();
            std::advance(it, static_cast<long>(rng.range(bos.size())));
            ShadowBo &sb = it->second;
            const uint64_t base = kVaBases[rng.range(6u)];
            const uint64_t pageOff = rng.chance(1, 2)
                                         ? (rng.range(32u) << 16) /* 64K aligned -> triggers PTE_FRAG */
                                         : (rng.range(512u) << 12); /* 4K -> triggers stripLeafFragOverlaps */
            const uint64_t gpuVa = base + pageOff;
            const uint64_t boOff = rng.range(sb.size >> 12) << 12;
            const uint64_t maxMap = sb.size - boOff;
            const uint64_t mapPages = 1ull + rng.range(std::min<uint64_t>(maxMap >> 12, 256ull));
            const uint64_t mapSize = mapPages << 12;
            const bool exec = rng.chance(1, 3);

            NinpiaVmMapIn req{};
            req.handle = sb.handle;
            req.op = rng.chance(1, 5) ? NINPIA_VM_OP_REPLACE : NINPIA_VM_OP_MAP;
            req.flags = NINPIA_VM_F_READABLE | NINPIA_VM_F_WRITEABLE | (exec ? NINPIA_VM_F_EXECUTABLE : 0u);
            req.gpu_va = gpuVa;
            req.bo_offset = boOff;
            req.map_size = mapSize;

            /* Inject mid-mapping getPhysicalSegment failure on an unmapped VA window to genuinely
             * exercise rollbackMapped(mappedBytes > 0) and prove zero leftover PTEs! */
            if (rng.chance(1, 200) && sb.size >= 65536ull && !sb.hostImported) {
                NinpiaVmMapIn rbReq{};
                rbReq.handle = sb.handle;
                rbReq.op = NINPIA_VM_OP_MAP;
                rbReq.flags = NINPIA_VM_F_READABLE | NINPIA_VM_F_WRITEABLE;
                rbReq.gpu_va = 0x0000000500000000ull + (rng.range(64u) << 16);
                rbReq.bo_offset = 0ull;
                rbReq.map_size = 65536ull;
                MemOracleState::instance().failGetPhysSegAfterN.store(2, std::memory_order_release);
                IOReturn rfail = vm.mapVa(cid, rbReq);
                MemOracleState::instance().failGetPhysSegAfterN.store(-1, std::memory_order_release);
                if (rfail == kIOReturnVMError) {
                    /* Verify rollbackMapped left zero stray PTEs in [rbReq.gpu_va .. +64K) */
                    for (uint64_t off = 0ull; off < rbReq.map_size; off += 4096ull) {
                        STRESS_CHECK(walkHwPte(rootPhys, rbReq.gpu_va + off) == 0ull,
                                     "Suite1: rollbackMapped leaked valid PTE at VA=0x%llx!",
                                     static_cast<unsigned long long>(rbReq.gpu_va + off));
                    }
                    opCounts[7]++;
                    continue;
                }
                /* If BO happened to be single-segment contiguous (<2 seg calls), clean it up */
                rbReq.op = NINPIA_VM_OP_UNMAP;
                STRESS_CHECK(vm.mapVa(cid, rbReq) == kIOReturnSuccess, "Suite1: cleanup unmap failed");
                continue;
            }

            IOReturn rc = vm.mapVa(cid, req);
            STRESS_CHECK(rc == kIOReturnSuccess, "Suite1 step=%u: mapVa failed rc=%d", step, rc);
            applyShadowMap(sb, gpuVa, boOff, mapSize, exec);
            trackBoMap(sb, gpuVa, mapSize);
            opCounts[1]++;
        } else if (roll < 74u) {
            /* UNMAP / CLEAR (exact tracked range or partial mid-fragment range) */
            const uint64_t base = kVaBases[rng.range(6u)];
            uint64_t gpuVa = base + (rng.range(512u) << 12);
            uint64_t mapSize = (1ull + rng.range(64u)) << 12;
            uint32_t handle = 0u;
            if (!bos.empty() && rng.chance(1, 2)) {
                auto it = bos.begin();
                std::advance(it, static_cast<long>(rng.range(bos.size())));
                if (!it->second.trackedRanges.empty()) {
                    const size_t ri = static_cast<size_t>(rng.range(it->second.trackedRanges.size()));
                    gpuVa = it->second.trackedRanges[ri].first;
                    mapSize = it->second.trackedRanges[ri].second;
                    handle = it->second.handle;
                    it->second.trackedRanges.erase(it->second.trackedRanges.begin() + static_cast<long>(ri));
                }
            }
            NinpiaVmMapIn req{};
            req.handle = handle;
            req.op = rng.chance(1, 2) ? NINPIA_VM_OP_UNMAP : NINPIA_VM_OP_CLEAR;
            req.gpu_va = gpuVa;
            req.map_size = mapSize;
            IOReturn rc = vm.mapVa(cid, req);
            STRESS_CHECK(rc == kIOReturnSuccess, "Suite1 step=%u: unmap failed rc=%d", step, rc);
            applyShadowUnmap(gpuVa, mapSize);
            opCounts[2]++;
        } else if (roll < 86u && !bos.empty()) {
            /* freeBo (with strict hostImported synchronous complete() verification!) */
            auto it = bos.begin();
            std::advance(it, static_cast<long>(rng.range(bos.size())));
            const ShadowBo sb = it->second;
            const uint64_t hostCompBefore =
                MemOracleState::instance().hostImportCompletes.load(std::memory_order_acquire);
            IOReturn rc = vm.freeBo(cid, sb.handle);
            STRESS_CHECK(rc == kIOReturnSuccess, "Suite1 step=%u: freeBo failed rc=%d", step, rc);
            if (sb.hostImported) {
                const uint64_t hostCompAfter =
                    MemOracleState::instance().hostImportCompletes.load(std::memory_order_acquire);
                STRESS_CHECK(hostCompAfter == hostCompBefore + 1ull,
                             "Suite1 step=%u: hostImported BO h=%u was NOT completed synchronously!",
                             step, sb.handle);
                shadowHostBytes -= sb.size;
            } else {
                shadowGttBytes -= sb.size;
            }
            for (const auto &r : sb.trackedRanges) {
                applyShadowUnmap(r.first, r.second);
            }
            bos.erase(it);
            opCounts[3]++;
        } else if (roll < 92u && bos.size() >= 3u) {
            /* mapVaBatch: either BO_FREE batch or mixed MAP/UNMAP batch */
            if (rng.chance(1, 2)) {
                NinpiaVmBatchIn batch{};
                uint32_t cnt = static_cast<uint32_t>(std::min<size_t>(bos.size(), 1u + rng.range(4u)));
                std::vector<ShadowBo> victims;
                uint64_t expectHostCompletes = 0ull;
                auto it = bos.begin();
                for (uint32_t i = 0; i < cnt; i++, ++it) {
                    batch.ops[i].op = NINPIA_VM_OP_BO_FREE;
                    batch.ops[i].handle = it->second.handle;
                    victims.push_back(it->second);
                    if (it->second.hostImported) expectHostCompletes++;
                }
                batch.count = cnt;
                const uint64_t hostCompBefore =
                    MemOracleState::instance().hostImportCompletes.load(std::memory_order_acquire);
                uint32_t done = 0u, firstErr = 0u;
                IOReturn rc = vm.mapVaBatch(cid, batch, &done, &firstErr);
                STRESS_CHECK(rc == kIOReturnSuccess && done == cnt,
                             "Suite1 step=%u: freeBoBatch failed rc=%d done=%u/%u", step, rc, done, cnt);
                const uint64_t hostCompAfter =
                    MemOracleState::instance().hostImportCompletes.load(std::memory_order_acquire);
                STRESS_CHECK(hostCompAfter == hostCompBefore + expectHostCompletes,
                             "Suite1 step=%u: freeBoBatch deferred a hostImported BO!", step);
                for (const auto &sb : victims) {
                    if (sb.hostImported) shadowHostBytes -= sb.size;
                    else                 shadowGttBytes -= sb.size;
                    for (const auto &r : sb.trackedRanges) applyShadowUnmap(r.first, r.second);
                    bos.erase(sb.handle);
                }
            } else {
                NinpiaVmBatchIn batch{};
                auto it = bos.begin();
                ShadowBo &sb = it->second;
                const uint64_t va0 = kVaBases[rng.range(6u)] + (rng.range(256u) << 12);
                batch.count = 2u;
                batch.ops[0].op = NINPIA_VM_OP_MAP;
                batch.ops[0].handle = sb.handle;
                batch.ops[0].gpu_va = va0;
                batch.ops[0].map_size = 4096ull;
                batch.ops[1].op = NINPIA_VM_OP_UNMAP;
                batch.ops[1].handle = sb.handle;
                batch.ops[1].gpu_va = va0;
                batch.ops[1].map_size = 4096ull;
                uint32_t done = 0u, firstErr = 0u;
                IOReturn rc = vm.mapVaBatch(cid, batch, &done, &firstErr);
                STRESS_CHECK(rc == kIOReturnSuccess && done == 2u, "Suite1: mapVaBatch map+unmap failed");
                applyShadowUnmap(va0, 4096ull);
            }
            opCounts[4]++;
        } else {
            /* Simulated GPU submit + retire across all 3 engines + both hubs */
            const bool isMm = rng.chance(1, 3);
            const uint64_t gRet = kmd.rings()->gfxSeqRetired();
            const uint64_t cRet = kmd.rings()->compSeqRetired();
            const uint64_t vRet = kmd.rings()->vcnSeqRetired();
            uint32_t vmid = 0u;
            GpuVmManager::PtRetireList defRel{};
            IOReturn rc = vm.tryBindClientVmid(cid, isMm, gRet, cRet, vRet, &vmid, nullptr, nullptr, nullptr, &defRel);
            STRESS_CHECK(rc == kIOReturnSuccess, "Suite1: tryBindClientVmid failed rc=%d", rc);
            vm.flushTlbIfDirty(cid, vmid, isMm, gRet, cRet, vRet, &defRel);
            const uint8_t qk = isMm ? 2u : (rng.chance(1, 3) ? 1u : 0u);
            const uint64_t seq = kmd.rings()->nextSeq(qk);
            vm.recordClientSeq(cid, seq,
                               qk == 2u ? GpuVmManager::kSeqVcn
                                        : (qk == 1u ? GpuVmManager::kSeqCompute : GpuVmManager::kSeqGfx));
            vm.releaseRetireList(defRel);
            if (rng.chance(2, 3)) {
                kmd.rings()->retireAll();
            }
            opCounts[5]++;
        }

        if ((step % 400u) == 399u) {
            verifyShadow(step);
            opCounts[6]++;
        }
    }

    kmd.rings()->retireAll();
    verifyShadow(kTotalOps);
    vm.destroyClient(cid);
    vm.teardown();
    assertZeroLeaks("Suite1", kmd, vm);
    std::printf("  [PASS] Suite 1: Shadow-Oracle Equivalence (%u ops: alloc=%u map=%u unmap=%u free=%u batch=%u sub=%u faultRb=%u checks=%u, fragPages=%llu)\n",
                kTotalOps, opCounts[0], opCounts[1], opCounts[2], opCounts[3],
                opCounts[4], opCounts[5], opCounts[7], opCounts[6],
                static_cast<unsigned long long>(vm.fragPagesStamped()));
}

/* ---- Suite 2: PT Pool Watermark, Retroactive Sweep & Bug-B Overflow Tail-Flush Torture ---- */
void runPtPressureAndSweepSuite(uint64_t seed) {
    (void)seed;
    max_mem = 16ull << 30;
    MemOracleState::instance().resetHooksAndFaults();
    NinpiaKMD kmd;
    GpuVmManager vm(&kmd);
    STRESS_CHECK(vm.init(), "Suite2: vm.init() failed");
    STRESS_CHECK(vm.ptCapCount() == 16384ull, "Suite2: expected 16384 PT cap on 16 GiB RAM");

    uint32_t cids[4]{};
    uint32_t bos[4]{};
    uint64_t roots[4]{};
    for (uint32_t i = 0; i < 4u; i++) {
        cids[i] = vm.createClient();
        STRESS_CHECK(cids[i] != 0u, "Suite2: createClient %u failed", i);
        uint32_t vmid = 0u;
        STRESS_CHECK(vm.tryBindClientVmid(cids[i], false, 0, 0, 0, &vmid, nullptr, &roots[i]) == kIOReturnSuccess,
                     "Suite2: bind client %u failed", i);
        STRESS_CHECK(vm.allocBo(cids[i], 4096ull, NINPIA_DOMAIN_GTT, 0ull, &bos[i], nullptr, nullptr) == kIOReturnSuccess,
                     "Suite2: allocBo %u failed", i);
    }

    /* Phase 2A: Map 12,000 sparse 2 MiB-strided 4 KiB pages across clients 0..2 (below watermark 12,288),
     * then unmap 90% of them -> builds ~10,800 zombie empty leaf PTs below watermark! */
    const uint32_t kZombiePerClient = 4000u;
    for (uint32_t c = 0; c < 3u; c++) {
        for (uint32_t i = 0; i < kZombiePerClient; i++) {
            NinpiaVmMapIn req{};
            req.handle = bos[c];
            req.op = NINPIA_VM_OP_MAP;
            req.flags = NINPIA_VM_F_READABLE | NINPIA_VM_F_WRITEABLE;
            req.gpu_va = 0x0000000100000000ull + (static_cast<uint64_t>(i) << 21);
            req.map_size = 4096ull;
            STRESS_CHECK(vm.mapVa(cids[c], req) == kIOReturnSuccess, "Suite2: zombie map failed");
        }
        /* Unmap 90% while below watermark (leaving every 10th page mapped to verify zero collateral damage!) */
        for (uint32_t i = 0; i < kZombiePerClient; i++) {
            if ((i % 10u) == 0u) continue;
            NinpiaVmMapIn req{};
            req.handle = bos[c];
            req.op = NINPIA_VM_OP_UNMAP;
            req.gpu_va = 0x0000000100000000ull + (static_cast<uint64_t>(i) << 21);
            req.map_size = 4096ull;
            STRESS_CHECK(vm.mapVa(cids[c], req, /*skipPreWait=*/true) == kIOReturnSuccess, "Suite2: zombie unmap failed");
        }
    }

    /* Flush & retire clients 0..2 so their pendingRetire lists are empty & eligible for sweepEmptyPtsLocked */
    kmd.rings()->retireAll();
    for (uint32_t c = 0; c < 3u; c++) {
        uint32_t vmid = 0u;
        STRESS_CHECK(vm.tryBindClientVmid(cids[c], false, 999999ull, 999999ull, 999999ull, &vmid, nullptr) == kIOReturnSuccess,
                     "Suite2: rebind failed");
        vm.flushTlbIfDirty(cids[c], vmid, false, 999999ull, 999999ull, 999999ull);
    }

    /* Phase 2B: Push client 3 past watermark (12,288) and past 16,384 cumulative leaf PTs -> forces
     * proactive sweepEmptyPtsLocked(8) AND cache reuse! */
    const uint32_t kPushLeafs = 6000u;
    for (uint32_t i = 0; i < kPushLeafs; i++) {
        NinpiaVmMapIn req{};
        req.handle = bos[3];
        req.op = NINPIA_VM_OP_MAP;
        req.flags = NINPIA_VM_F_READABLE | NINPIA_VM_F_WRITEABLE;
        req.gpu_va = 0x0000000200000000ull + (static_cast<uint64_t>(i) << 21);
        req.map_size = 4096ull;
        STRESS_CHECK(vm.mapVa(cids[3], req) == kIOReturnSuccess,
                     "Suite2: push map failed at i=%u ptUsed=%llu ptSwept=%llu",
                     i, static_cast<unsigned long long>(vm.ptUsedCount()),
                     static_cast<unsigned long long>(vm.ptSweptCount()));
        if ((i % 64u) == 63u) {
            /* Drain swept PTs on clients 0..2 into fPtFreeCache so cache hits are exercised */
            for (uint32_t c = 0; c < 3u; c++) {
                uint32_t vmid = 0u;
                (void)vm.tryBindClientVmid(cids[c], false, 999999ull, 999999ull, 999999ull, &vmid, nullptr);
                vm.flushTlbIfDirty(cids[c], vmid, false, 999999ull, 999999ull, 999999ull);
            }
        }
    }
    STRESS_CHECK(vm.ptSweptCount() > 0ull, "Suite2: expected sweepEmptyPtsLocked to sweep zombie PTs!");
    STRESS_CHECK(vm.ptReclaimed() > 0ull, "Suite2: expected ptReclaimed > 0");
    STRESS_CHECK(vm.ptCacheHits() > 0ull, "Suite2: expected ptCacheHits > 0");

    /* Verify every surviving 1-in-10 page on clients 0..2 is STILL intact after sweeping! */
    for (uint32_t c = 0; c < 3u; c++) {
        for (uint32_t i = 0; i < kZombiePerClient; i += 10u) {
            const uint64_t va = 0x0000000100000000ull + (static_cast<uint64_t>(i) << 21);
            const uint64_t pte = walkHwPte(roots[c], va);
            STRESS_CHECK((pte & ninpia::regs::kPteValid) != 0ull,
                         "Suite2: sweeper corrupted live PTE on client %u i=%u!", c, i);
        }
    }

    /* Phase 2C (Bug B Direct Probe): With tlbDeferEnabled=0 and fPtUsed >= fPtReclaimWatermark,
     * execute a single contiguous OP_UNMAP spanning 300 leaf PTs (600 MiB) on client 3.
     * That MUST overflow PtRetireList::kCap (128) at least twice AND MUST ALSO flush the final
     * tail batch after the last overflow! */
    vm.tlbDeferEnabled = 0;
    uint32_t c3Vmid = 0u;
    STRESS_CHECK(vm.tryBindClientVmid(cids[3], false, 999999ull, 999999ull, 999999ull, &c3Vmid, nullptr) == kIOReturnSuccess,
                 "Suite2: bind c3 failed");
    vm.flushTlbIfDirty(cids[3], c3Vmid, false, 999999ull, 999999ull, 999999ull);
    const uint64_t flushesBefore = kmd.gfxFlushCompleted(c3Vmid);
    {
        NinpiaVmMapIn req{};
        req.handle = 0u;
        req.op = NINPIA_VM_OP_UNMAP;
        req.gpu_va = 0x0000000200000000ull;
        req.map_size = 300ull << 21; /* 300 leaf PTs = 600 MiB -> overflows kCap=128 twice + 44 tail PTs */
        STRESS_CHECK(vm.mapVa(cids[3], req, /*skipPreWait=*/true) == kIOReturnSuccess,
                     "Suite2: Bug-B overflow unmap failed");
    }
    const uint64_t flushesAfter = kmd.gfxFlushCompleted(c3Vmid);
    /* Expect >= 3 flushes: 2 overflow flushes (128 + 128 PTs) PLUS 1 tail flush for remaining 44 PTs! */
    STRESS_CHECK(flushesAfter - flushesBefore >= 3ull,
                 "Suite2 (Bug B): expected >= 3 ENG17 flushes for 300-PT overflow unmap with tlbDefer=0, got %llu!",
                 static_cast<unsigned long long>(flushesAfter - flushesBefore));

    const uint64_t swept = vm.ptSweptCount();
    const uint64_t reclaimed = vm.ptReclaimed();
    const uint64_t cacheHits = vm.ptCacheHits();
    for (uint32_t i = 0; i < 4u; i++) vm.destroyClient(cids[i]);
    vm.teardown();
    assertZeroLeaks("Suite2-16G", kmd, vm);

    /* Phase 2D: Verify 32 GiB RAM PT pool scaling (32,768 PTs, hash 65,536) */
    max_mem = 32ull << 30;
    {
        GpuVmManager vm32(&kmd);
        STRESS_CHECK(vm32.init(), "Suite2: 32G vm.init() failed");
        STRESS_CHECK(vm32.ptCapCount() == 32768ull, "Suite2: expected 32768 PT cap on 32 GiB RAM");
        vm32.teardown();
        assertZeroLeaks("Suite2-32G", kmd, vm32);
    }
    max_mem = 16ull << 30;

    std::printf("  [PASS] Suite 2: PT Watermark/Sweep & Bug-B Overflow Flush (swept=%llu reclaimed=%llu cacheHits=%llu tailFlushes=%llu, 32G=32768)\n",
                static_cast<unsigned long long>(swept),
                static_cast<unsigned long long>(reclaimed),
                static_cast<unsigned long long>(cacheHits),
                static_cast<unsigned long long>(flushesAfter - flushesBefore));
}

/* ---- Suite 3: Deterministic Bug-A Concurrency Rendezvous Probe (Lock-Drop ENG17 Window) ---- */
void runTargetedBugARaceSuite() {
    max_mem = 16ull << 30;
    MemOracleState::instance().resetHooksAndFaults();
    NinpiaKMD kmd;
    GpuVmManager vm(&kmd);
    STRESS_CHECK(vm.init(), "Suite3: vm.init() failed");
    vm.tlbDeferEnabled = 1;

    const uint32_t cid = vm.createClient();
    uint32_t vmid = 0u;
    STRESS_CHECK(vm.tryBindClientVmid(cid, false, 0, 0, 0, &vmid, nullptr) == kIOReturnSuccess, "Suite3: bind failed");

    /* Subtest 3A: hostImported BO unmapped with deferred TLB, then freeBo() races with
     * flushTlbIfDirty() paused right inside ENG17 HW flush (after releasing fLock). */
    uint32_t hBo = 0u;
    STRESS_CHECK(vm.importHostBo(cid, kernel_task, 0x20000000ull, 65536ull, 0ull, &hBo, nullptr, nullptr) == kIOReturnSuccess,
                 "Suite3A: importHostBo failed");
    IOMemoryDescriptor *hMd = vm.retainBoMemory(cid, hBo);
    const uint64_t targetId = hMd->hostDescId();
    hMd->release();

    NinpiaVmMapIn mreq{};
    mreq.handle = hBo;
    mreq.op = NINPIA_VM_OP_MAP;
    mreq.flags = NINPIA_VM_F_READABLE | NINPIA_VM_F_WRITEABLE;
    mreq.gpu_va = 0xFFFF800010000000ull;
    mreq.map_size = 65536ull;
    STRESS_CHECK(vm.mapVa(cid, mreq) == kIOReturnSuccess, "Suite3A: map failed");

    /* Explicit OP_UNMAP clears bo.maps[] (mapCount==0) while setting c.tlbDirty=true */
    mreq.op = NINPIA_VM_OP_UNMAP;
    STRESS_CHECK(vm.mapVa(cid, mreq) == kIOReturnSuccess, "Suite3A: unmap failed");

    const uint64_t flushEpochBefore = kmd.gfxFlushCompleted(vmid);
    std::atomic<bool> prematureComplete{false};
    MemOracleState::instance().setOnCompleteHook([&](IOMemoryDescriptor *md) {
        if (md->hostDescId() == targetId) {
            if (kmd.gfxFlushCompleted(vmid) <= flushEpochBefore) {
                prematureComplete.store(true, std::memory_order_release);
            }
        }
    });

    /* Park Thread 1 inside ENG17 HW flush after it clears c.tlbDirty under fLock */
    kmd.armHoldNextGfxFlush();
    std::thread tFlush([&]() {
        vm.flushTlbIfDirty(cid, vmid, false, 0, 0, 0);
    });
    while (!kmd.isGfxFlushHeld()) {
        sched_yield();
    }

    /* Thread 2 calls freeBo(hBo) while Thread 1's ENG17 flush has NOT completed yet! */
    std::atomic<bool> freeDone{false};
    std::thread tFree([&]() {
        IOReturn rc = vm.freeBo(cid, hBo);
        STRESS_CHECK(rc == kIOReturnSuccess, "Suite3A: freeBo failed rc=%d", rc);
        freeDone.store(true, std::memory_order_release);
    });

    /* Give Thread 2 ample time to race past fLock if unguarded */
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const bool completedWhileHeld = freeDone.load(std::memory_order_acquire) ||
                                    prematureComplete.load(std::memory_order_acquire);

    /* Release Thread 1 so both threads finish cleanly */
    kmd.releaseHeldGfxFlush();
    tFlush.join();
    tFree.join();
    MemOracleState::instance().resetHooksAndFaults();

    STRESS_CHECK(!completedWhileHeld && !prematureComplete.load(std::memory_order_acquire),
                 "Suite3A (Bug A): hostImported BO completed BEFORE in-flight GFXHUB ENG17 flush finished!");

    /* Subtest 3B: pendingRetire BO must NOT be unwired by a 2nd concurrent flushTlbIfDirty
     * while Thread 1's ENG17 flush that set pendingRetire.tlbFlushed is still in flight! */
    uint32_t kBo = 0u;
    STRESS_CHECK(vm.allocBo(cid, 65536ull, NINPIA_DOMAIN_GTT, 0ull, &kBo, nullptr, nullptr) == kIOReturnSuccess,
                 "Suite3B: allocBo failed");
    IOMemoryDescriptor *kMd = vm.retainBoMemory(cid, kBo);
    const uint64_t kTargetId = kMd->hostDescId();
    kMd->release();

    mreq.handle = kBo;
    mreq.op = NINPIA_VM_OP_MAP;
    mreq.gpu_va = 0xFFFF800010100000ull;
    STRESS_CHECK(vm.mapVa(cid, mreq) == kIOReturnSuccess, "Suite3B: map failed");
    const uint64_t s1 = kmd.rings()->nextSeq(0u);
    vm.recordClientSeq(cid, s1, GpuVmManager::kSeqGfx);
    /* freeBo defers kBo into pendingRetire with retireGfxSeq = s1, tlbDirty = true */
    kmd.rings()->setAutoRetireInWait(true);
    STRESS_CHECK(vm.freeBo(cid, kBo) == kIOReturnSuccess, "Suite3B: freeBo failed");
    /* Advance sequence so pendingRetire IS ready for Thread 2, while Thread 1 runs with gfxRet < s1 */
    const uint64_t flushEpoch3B = kmd.gfxFlushCompleted(vmid);
    std::atomic<bool> prematureRetire3B{false};
    MemOracleState::instance().setOnCompleteHook([&](IOMemoryDescriptor *md) {
        if (md->hostDescId() == kTargetId) {
            if (kmd.gfxFlushCompleted(vmid) <= flushEpoch3B) {
                prematureRetire3B.store(true, std::memory_order_release);
            }
        }
    });

    kmd.armHoldNextGfxFlush();
    std::thread tFlush1([&]() {
        /* Passes gfxRet=0 (< s1) so Thread 1 flushes TLB (marking tlbFlushed) without draining yet */
        vm.flushTlbIfDirty(cid, vmid, false, 0ull, 0ull, 0ull);
    });
    while (!kmd.isGfxFlushHeld()) {
        sched_yield();
    }
    /* Now Thread 2 calls flushTlbIfDirty with gfxRet >= s1 (retireReady=true) while Thread 1 is STILL in ENG17! */
    std::thread tFlush2([&]() {
        vm.flushTlbIfDirty(cid, vmid, false, s1, s1, s1);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const bool retiredWhileHeld = prematureRetire3B.load(std::memory_order_acquire);
    kmd.releaseHeldGfxFlush();
    tFlush1.join();
    tFlush2.join();
    MemOracleState::instance().resetHooksAndFaults();

    STRESS_CHECK(!retiredWhileHeld && !prematureRetire3B.load(std::memory_order_acquire),
                 "Suite3B (Bug A): pendingRetire BO unwired BEFORE in-flight ENG17 flush completed!");

    /* Subtest 3C (P1-3): MMHUB lock-drop ENG17 race (armHoldNextMmFlush) on freeBoBatch! */
    vm.configureMmhubVm(true);
    uint32_t mmVmid = 0u;
    STRESS_CHECK(vm.tryBindClientVmid(cid, true, 999999ull, 999999ull, 999999ull, &mmVmid, nullptr) == kIOReturnSuccess,
                 "Suite3C: MMHUB bind failed");
    uint32_t mmHostBo = 0u;
    STRESS_CHECK(vm.importHostBo(cid, kernel_task, 0x22000000ull, 65536ull, 0ull, &mmHostBo, nullptr, nullptr) == kIOReturnSuccess,
                 "Suite3C: importHostBo failed");
    IOMemoryDescriptor *mmMd = vm.retainBoMemory(cid, mmHostBo);
    const uint64_t mmTargetId = mmMd->hostDescId();
    mmMd->release();
    mreq.handle = mmHostBo;
    mreq.op = NINPIA_VM_OP_MAP;
    mreq.gpu_va = 0xFFFF800010200000ull;
    STRESS_CHECK(vm.mapVa(cid, mreq) == kIOReturnSuccess, "Suite3C: map failed");
    mreq.op = NINPIA_VM_OP_UNMAP;
    STRESS_CHECK(vm.mapVa(cid, mreq) == kIOReturnSuccess, "Suite3C: unmap failed");
    /* Flush GFXHUB first so ONLY MMHUB remains dirty -> Thread 1 parks inside MMHUB ENG17 */
    vm.flushTlbIfDirty(cid, vmid, false, 999999ull, 999999ull, 999999ull);

    const uint64_t mmEpochBefore = kmd.mmFlushCompleted(mmVmid);
    std::atomic<bool> prematureMm3C{false};
    MemOracleState::instance().setOnCompleteHook([&](IOMemoryDescriptor *md) {
        if (md->hostDescId() == mmTargetId && kmd.mmFlushCompleted(mmVmid) <= mmEpochBefore) {
            prematureMm3C.store(true, std::memory_order_release);
        }
    });
    kmd.armHoldNextMmFlush();
    std::thread tMmFlush([&]() {
        vm.flushTlbIfDirty(cid, mmVmid, true, 999999ull, 999999ull, 999999ull);
    });
    while (!kmd.isMmFlushHeld()) sched_yield();
    std::atomic<bool> batchDone{false};
    std::thread tBatchFree([&]() {
        const uint32_t hs[1] = {mmHostBo};
        STRESS_CHECK(vm.freeBoBatch(cid, hs, 1u) == kIOReturnSuccess, "Suite3C: freeBoBatch failed");
        batchDone.store(true, std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const bool mmCompletedEarly = batchDone.load(std::memory_order_acquire) ||
                                  prematureMm3C.load(std::memory_order_acquire);
    kmd.releaseHeldMmFlush();
    tMmFlush.join();
    tBatchFree.join();
    MemOracleState::instance().resetHooksAndFaults();
    STRESS_CHECK(!mmCompletedEarly && !prematureMm3C.load(std::memory_order_acquire),
                 "Suite3C: freeBoBatch unwired hostImported BO BEFORE in-flight MMHUB ENG17 finished!");

    /* Subtest 3D (P0-1): rebindActiveGfxVmidsAfterWake(hadVcnOff=false) MUST flush MMHUB TLB
     * before unwiring fWakeRetire BOs when client is bound to both GFXHUB & MMHUB! */
    uint32_t wakeBo = 0u;
    STRESS_CHECK(vm.allocBo(cid, 65536ull, NINPIA_DOMAIN_GTT, 0ull, &wakeBo, nullptr, nullptr) == kIOReturnSuccess,
                 "Suite3D: allocBo failed");
    IOMemoryDescriptor *wakeMd = vm.retainBoMemory(cid, wakeBo);
    const uint64_t wakeTargetId = wakeMd->hostDescId();
    wakeMd->release();
    mreq.handle = wakeBo;
    mreq.op = NINPIA_VM_OP_MAP;
    mreq.gpu_va = 0xFFFF800010300000ull;
    STRESS_CHECK(vm.mapVa(cid, mreq) == kIOReturnSuccess, "Suite3D: map failed");
    /* freeBo defers wakeBo into pendingRetire with mmTlbDirty=true, mmTlbFlushed=false */
    STRESS_CHECK(vm.freeBo(cid, wakeBo) == kIOReturnSuccess, "Suite3D: freeBo failed");
    const uint64_t mmBeforeWake = kmd.mmFlushCompleted(mmVmid);
    std::atomic<bool> wakeUnwiredEarly{false};
    std::atomic<bool> wakeSawComplete{false};
    MemOracleState::instance().setOnCompleteHook([&](IOMemoryDescriptor *md) {
        if (md->hostDescId() == wakeTargetId) {
            wakeSawComplete.store(true, std::memory_order_release);
            if (kmd.mmFlushCompleted(mmVmid) <= mmBeforeWake) {
                wakeUnwiredEarly.store(true, std::memory_order_release);
            }
        }
    });
    (void)vm.rebindActiveGfxVmidsAfterWake(/*hadVcnOff=*/false, /*forceRebind=*/false);
    MemOracleState::instance().resetHooksAndFaults();
    STRESS_CHECK(wakeSawComplete.load(std::memory_order_acquire) &&
                 !wakeUnwiredEarly.load(std::memory_order_acquire) &&
                 kmd.mmFlushCompleted(mmVmid) > mmBeforeWake,
                 "Suite3D (P0-1): rebindActiveGfxVmidsAfterWake(hadVcnOff=false) unwired pendingRetire WITHOUT MMHUB TLB flush!");

    /* Subtest 3E (P0-2): clientId ABA reuse (destroyClient + createClient recycling same cid) while
     * freeBoBatch is parked inside waitClientSeqs -> MUST NOT free the new client's BO handle! */
    const uint32_t abaCid = vm.createClient();
    STRESS_CHECK(abaCid != 0u, "Suite3E: createClient failed");
    uint32_t oldBo = 0u;
    STRESS_CHECK(vm.allocBo(abaCid, 4096ull, NINPIA_DOMAIN_GTT, 0ull, &oldBo, nullptr, nullptr) == kIOReturnSuccess,
                 "Suite3E: alloc oldBo failed");
    mreq.handle = oldBo;
    mreq.op = NINPIA_VM_OP_MAP;
    mreq.gpu_va = 0xFFFF800010400000ull;
    mreq.map_size = 4096ull;
    STRESS_CHECK(vm.mapVa(abaCid, mreq) == kIOReturnSuccess, "Suite3E: map oldBo failed");
    const uint64_t abaSeq = kmd.rings()->nextSeq(0u);
    vm.recordClientSeq(abaCid, abaSeq, GpuVmManager::kSeqGfx);

    kmd.rings()->armHoldNextWait();
    std::thread tAbaFree([&]() {
        const uint32_t hs[1] = {oldBo};
        (void)vm.freeBoBatch(abaCid, hs, 1u);
    });
    while (!kmd.rings()->isWaitHeld()) sched_yield();

    /* Destroy old client and IMMEDIATELY create a new client that recycles slot `abaCid` and handle `1`! */
    kmd.rings()->retireAll();
    vm.destroyClient(abaCid);
    const uint32_t recycledCid = vm.createClient();
    STRESS_CHECK(recycledCid == abaCid, "Suite3E: expected recycled slot %u, got %u", abaCid, recycledCid);
    uint32_t newBo = 0u;
    STRESS_CHECK(vm.allocBo(recycledCid, 8192ull, NINPIA_DOMAIN_GTT, 0ull, &newBo, nullptr, nullptr) == kIOReturnSuccess,
                 "Suite3E: alloc newBo failed");
    STRESS_CHECK(newBo == oldBo, "Suite3E: expected recycled BO handle %u == %u", newBo, oldBo);

    /* Release the stale freeBoBatch thread -> MUST see clientEpoch mismatch and leave newBo untouched! */
    kmd.rings()->releaseHeldWait();
    tAbaFree.join();
    IOMemoryDescriptor *stillLive = vm.retainBoMemory(recycledCid, newBo);
    STRESS_CHECK(stillLive != nullptr && stillLive->getLength() == 8192ull,
                 "Suite3E (P0-2): stale freeBoBatch corrupted/freed newly created client's BO after clientId ABA reuse!");
    stillLive->release();
    vm.destroyClient(recycledCid);

    vm.configureMmhubVm(false);
    vm.destroyClient(cid);
    vm.teardown();
    assertZeroLeaks("Suite3", kmd, vm);
    std::printf("  [PASS] Suite 3: Deterministic Concurrency Rendezvous (3A GFX-hostImport, 3B GFX-retire, 3C MMHUB-batch, 3D wake-MMHUB, 3E clientId-ABA)\n");
}

/* ---- Suite 4: 10-Thread Concurrent TSan + ASan/UBSan Hammer ---- */
void runConcurrentTsanHammerSuite(uint64_t seed) {
    max_mem = 16ull << 30;
    MemOracleState::instance().resetHooksAndFaults();
    NinpiaKMD kmd;
    kmd.setYieldInTlbFlush(true);
    kmd.rings()->setAutoRetireInWait(false);
    GpuVmManager vm(&kmd);
    STRESS_CHECK(vm.init(), "Suite4: vm.init() failed");
    vm.configureMmhubVm(true);

    /* 12 long-lived clients competing for 8 GFXHUB VMIDs + 15 MMHUB VMIDs -> heavy VMID eviction! */
    static constexpr uint32_t kNumClients = 12u;
    uint32_t clients[kNumClients]{};
    for (uint32_t i = 0; i < kNumClients; i++) {
        clients[i] = vm.createClient();
        STRESS_CHECK(clients[i] != 0u, "Suite4: createClient %u failed", i);
    }

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> totalOps{0ull};
    std::atomic<uint64_t> totalSubmits{0ull};
    std::atomic<uint64_t> totalBusyRetries{0ull};
    std::atomic<uint64_t> totalChurns{0ull};
    std::atomic<uint64_t> totalWakeCycles{0ull};

    /* Per-client handle ring shared across the 4 BO/VM worker threads to force same-client concurrency */
    struct SharedClientHandles {
        std::mutex mu;
        std::vector<uint32_t> handles;
    };
    SharedClientHandles sharedH[kNumClients];

    /* Sleep/wake gate (serializes simulated setPowerState with submitters, just like NinpiaKMD) */
    std::mutex powerMu;

    /* 1. GPU retirement thread: caps retirement to emitted sequence heads and intentionally lags
     * 8..16 seqs behind during burst windows so all 8 GFXHUB VMIDs saturate (kIOReturnBusy > 0)
     * and canReleaseRetiredMemory3() exercises both false and true phases! */
    std::thread tGpuRetire([&]() {
        Rng64 rng(seed ^ 0xF00DCAFE12345678ull);
        uint32_t tick = 0u;
        while (!stop.load(std::memory_order_acquire)) {
            if ((tick++ % 5u) != 0u) {
                /* Hold back 12 GFX / 8 Comp / 6 VCN seqs so 8 GFXHUB VMIDs stay actively occupied */
                kmd.rings()->advanceRetiredCapped(12ull, 8ull, 6ull);
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            } else {
                /* Periodic drain so waiters & pendingRetire advance smoothly */
                kmd.rings()->advanceRetiredCapped(0ull, 0ull, 0ull);
            }
            (void)rng;
            sched_yield();
        }
        kmd.rings()->retireAll();
    });

    /* 2. Four concurrent BO/VM worker threads hammering shared clients */
    const uint32_t kItersPerWorker = 1000u;
    std::vector<std::thread> workers;
    for (uint32_t tid = 0; tid < 4u; tid++) {
        workers.emplace_back([&, tid]() {
            Rng64 rng(seed ^ (0x100000001B3ull * (tid + 1u)));
            for (uint32_t iter = 0; iter < kItersPerWorker; iter++) {
                const uint32_t idx = static_cast<uint32_t>(rng.range(kNumClients));
                const uint32_t cid = clients[idx];
                const uint64_t action = rng.range(100u);

                if (action < 30u) {
                    const uint64_t sz = (1ull << (12u + rng.range(6u))); /* 4 KiB .. 128 KiB */
                    uint32_t h = 0u;
                    IOReturn rc = rng.chance(1, 3)
                                      ? vm.importHostBo(cid, kernel_task, 0x30000000ull + (iter << 12),
                                                        sz, rng.chance(1, 3) ? NINPIA_BO_F_READONLY : 0ull,
                                                        &h, nullptr, nullptr)
                                      : vm.allocBo(cid, sz, NINPIA_DOMAIN_GTT, 0ull, &h, nullptr, nullptr);
                    if (rc == kIOReturnSuccess && h != 0u) {
                        uint32_t old = 0u;
                        {
                            std::unique_lock<std::mutex> g(sharedH[idx].mu);
                            if (sharedH[idx].handles.size() < 48u) {
                                sharedH[idx].handles.push_back(h);
                            } else {
                                old = sharedH[idx].handles.front();
                                sharedH[idx].handles.erase(sharedH[idx].handles.begin());
                                sharedH[idx].handles.push_back(h);
                            }
                        }
                        if (old != 0u) {
                            (void)vm.freeBo(cid, old);
                        }
                    }
                } else if (action < 60u) {
                    uint32_t h = 0u;
                    {
                        std::lock_guard<std::mutex> g(sharedH[idx].mu);
                        if (!sharedH[idx].handles.empty()) {
                            h = sharedH[idx].handles[rng.range(sharedH[idx].handles.size())];
                        }
                    }
                    if (h != 0u) {
                        NinpiaVmMapIn req{};
                        req.handle = h;
                        req.op = rng.chance(1, 4) ? NINPIA_VM_OP_REPLACE : NINPIA_VM_OP_MAP;
                        req.flags = NINPIA_VM_F_READABLE | NINPIA_VM_F_WRITEABLE |
                                    (rng.chance(1, 3) ? NINPIA_VM_F_EXECUTABLE : 0u);
                        const uint64_t hi = rng.chance(1, 2) ? 0xFFFF800000000000ull : 0x0000000100000000ull;
                        req.gpu_va = hi + ((rng.range(256u)) << 12);
                        req.map_size = 4096ull;
                        (void)vm.mapVa(cid, req);
                    }
                } else if (action < 75u) {
                    NinpiaVmMapIn req{};
                    req.op = NINPIA_VM_OP_UNMAP;
                    const uint64_t hi = rng.chance(1, 2) ? 0xFFFF800000000000ull : 0x0000000100000000ull;
                    req.gpu_va = hi + ((rng.range(256u)) << 12);
                    req.map_size = (1ull + rng.range(8u)) << 12;
                    (void)vm.mapVa(cid, req);
                } else if (action < 92u) {
                    uint32_t batchH[4]{};
                    uint32_t n = 0u;
                    {
                        std::lock_guard<std::mutex> g(sharedH[idx].mu);
                        const uint32_t want = rng.chance(1, 2) ? 1u : 3u;
                        while (n < want && !sharedH[idx].handles.empty()) {
                            const size_t pos = static_cast<size_t>(rng.range(sharedH[idx].handles.size()));
                            batchH[n++] = sharedH[idx].handles[pos];
                            sharedH[idx].handles.erase(sharedH[idx].handles.begin() + static_cast<long>(pos));
                        }
                    }
                    if (n == 1u) {
                        (void)vm.freeBo(cid, batchH[0]);
                    } else if (n > 1u) {
                        (void)vm.freeBoBatch(cid, batchH, n);
                    }
                } else {
                    /* Concurrent retainBoMemory + release */
                    uint32_t h = 0u;
                    {
                        std::lock_guard<std::mutex> g(sharedH[idx].mu);
                        if (!sharedH[idx].handles.empty())
                            h = sharedH[idx].handles[rng.range(sharedH[idx].handles.size())];
                    }
                    if (h != 0u) {
                        if (IOMemoryDescriptor *md = vm.retainBoMemory(cid, h)) {
                            (void)md->getLength();
                            md->release();
                        }
                    }
                }
                totalOps.fetch_add(1ull, std::memory_order_relaxed);
            }
        });
    }

    /* 3. Two submitter threads (GC & VCN) driving VMID eviction + dual-hub TLB flush + pendingRetire drain */
    std::vector<std::thread> submitters;
    for (uint32_t sid = 0; sid < 2u; sid++) {
        submitters.emplace_back([&, sid]() {
            Rng64 rng(seed ^ (0x5555AAAA00000001ull + sid));
            const bool isMm = (sid == 1u);
            while (!stop.load(std::memory_order_acquire)) {
                const uint32_t cid = clients[rng.range(kNumClients)];
                GpuVmManager::PtRetireList defRel{};
                {
                    std::lock_guard<std::mutex> pg(powerMu);
                    if (kmd.isSleeping()) continue;
                    std::lock_guard<std::mutex> sg(isMm ? kmd.rings()->vcnSubmitMutex()
                                                        : kmd.rings()->gcSubmitMutex());
                    const uint64_t gRet = kmd.rings()->gfxSeqRetired();
                    const uint64_t cRet = kmd.rings()->compSeqRetired();
                    const uint64_t vRet = kmd.rings()->vcnSeqRetired();
                    uint32_t vmid = 0u;
                    uint64_t waitSeq = 0ull;
                    IOReturn rc = vm.tryBindClientVmid(cid, isMm, gRet, cRet, vRet, &vmid, &waitSeq,
                                                       nullptr, nullptr, &defRel);
                    if (rc == kIOReturnBusy) {
                        totalBusyRetries.fetch_add(1ull, std::memory_order_relaxed);
                    } else if (rc == kIOReturnSuccess) {
                        vm.flushTlbIfDirty(cid, vmid, isMm, gRet, cRet, vRet, &defRel);
                        const uint8_t qk = isMm ? 2u : (rng.chance(1, 3) ? 1u : 0u);
                        const uint64_t seq = kmd.rings()->nextSeq(qk);
                        vm.recordClientSeq(cid, seq,
                                           qk == 2u ? GpuVmManager::kSeqVcn
                                                    : (qk == 1u ? GpuVmManager::kSeqCompute
                                                                : GpuVmManager::kSeqGfx));
                        totalSubmits.fetch_add(1ull, std::memory_order_relaxed);
                    }
                }
                vm.releaseRetireList(defRel);
                sched_yield();
            }
        });
    }

    /* 4. Dynamic client churn thread (createClient -> map -> submit -> destroyClient) */
    std::thread tChurn([&]() {
        Rng64 rng(seed ^ 0xCAFEBABE00001234ull);
        while (!stop.load(std::memory_order_acquire)) {
            const uint32_t c = vm.createClient();
            if (c == 0u) { sched_yield(); continue; }
            uint32_t h = 0u;
            if (vm.allocBo(c, 16384ull, NINPIA_DOMAIN_GTT, 0ull, &h, nullptr, nullptr) == kIOReturnSuccess) {
                NinpiaVmMapIn req{};
                req.handle = h;
                req.op = NINPIA_VM_OP_MAP;
                req.flags = NINPIA_VM_F_READABLE | NINPIA_VM_F_WRITEABLE;
                req.gpu_va = 0xFFFF800020000000ull + (rng.range(64u) << 16);
                req.map_size = 16384ull;
                (void)vm.mapVa(c, req);
                {
                    std::lock_guard<std::mutex> pg(powerMu);
                    if (!kmd.isSleeping()) {
                        std::lock_guard<std::mutex> sg(kmd.rings()->gcSubmitMutex());
                        uint32_t vmid = 0u;
                        if (vm.tryBindClientVmid(c, false, kmd.rings()->gfxSeqRetired(),
                                                 kmd.rings()->compSeqRetired(), kmd.rings()->vcnSeqRetired(),
                                                 &vmid, nullptr) == kIOReturnSuccess) {
                            const uint64_t seq = kmd.rings()->nextSeq(0u);
                            vm.recordClientSeq(c, seq, GpuVmManager::kSeqGfx);
                        }
                    }
                }
            }
            vm.destroyClient(c);
            totalChurns.fetch_add(1ull, std::memory_order_relaxed);
            sched_yield();
        }
    });

    /* 5. Sleep/wake & MMHUB toggle thread (exercises rebindActiveGfxVmidsAfterWake & waitHwIdle) */
    std::thread tPower([&]() {
        uint32_t cyc = 0u;
        while (!stop.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(12));
            if (stop.load(std::memory_order_acquire)) break;
            std::lock_guard<std::mutex> pg(powerMu);
            kmd.setSleeping(true);
            vm.waitHwIdle(50u);
            kmd.rings()->retireAll();
            /* Simulate register drift on VMID 8 during S0i3 */
            kmd.corruptReg(ninpia::regs::kGcVmCtx0Cntl + 8u, 0x00555407u);
            const bool hadVcnOff = ((cyc++ & 1u) == 0u);
            (void)vm.rebindActiveGfxVmidsAfterWake(hadVcnOff, /*forceRebind=*/false);
            kmd.setSleeping(false);
            if (hadVcnOff) {
                vm.configureMmhubVm(true);
            }
            totalWakeCycles.fetch_add(1ull, std::memory_order_relaxed);
        }
    });

    /* 6. Concurrent diagnostic sysctl reader + runtime tunable writer thread (P0-6 TSan check!) */
    std::thread tDiag([&]() {
        uint64_t sink = 0ull;
        uint32_t iter = 0u;
        while (!stop.load(std::memory_order_acquire)) {
            sink += vm.gttUsedBytes() + vm.hostImportBytes() + vm.ptUsedCount() +
                    vm.ptSweptCount() + vm.tlbFlushes() + vm.tlbDeferred() +
                    vm.tlbCoalesced() + vm.ptReclaimed() + vm.ptCacheHits() +
                    vm.fragPagesStamped() + (vm.mmhubEnabled() ? 1ull : 0ull);
            if ((iter++ & 31u) == 0u) {
                __atomic_store_n(&vm.tlbDeferEnabled, (iter & 32u) ? 1 : 0, __ATOMIC_RELAXED);
                __atomic_store_n(&vm.vmFragEnabled, (iter & 64u) ? 1 : 0, __ATOMIC_RELAXED);
                __atomic_store_n(&vm.boContigEnabled, (iter & 128u) ? 1 : 0, __ATOMIC_RELAXED);
                __atomic_store_n(&vm.boContigMaxKb, (iter & 64u) ? 256 : 128, __ATOMIC_RELAXED);
                __atomic_store_n(&vm.umaBudgetMb, 0, __ATOMIC_RELAXED);
            }
            sched_yield();
        }
        (void)sink;
    });

    for (auto &w : workers) w.join();
    stop.store(true, std::memory_order_release);
    for (auto &s : submitters) s.join();
    tChurn.join();
    tPower.join();
    tDiag.join();
    tGpuRetire.join();

    kmd.setSleeping(false);
    kmd.rings()->setAutoRetireInWait(true);
    kmd.rings()->retireAll();
    vm.configureMmhubVm(false);
    for (uint32_t i = 0; i < kNumClients; i++) {
        vm.destroyClient(clients[i]);
    }
    vm.teardown();
    assertZeroLeaks("Suite4", kmd, vm);
    STRESS_CHECK(totalSubmits.load() > 50ull && totalBusyRetries.load() > 0ull &&
                 totalChurns.load() > 0ull && totalWakeCycles.load() > 0ull,
                 "Suite4 low concurrency coverage: submits=%llu busyRetries=%llu churns=%llu wakes=%llu",
                 static_cast<unsigned long long>(totalSubmits.load()),
                 static_cast<unsigned long long>(totalBusyRetries.load()),
                 static_cast<unsigned long long>(totalChurns.load()),
                 static_cast<unsigned long long>(totalWakeCycles.load()));

    std::printf("  [PASS] Suite 4: 10-Thread Concurrent Hammer (ops=%llu submits=%llu busyRetries=%llu churns=%llu wakes=%llu)\n",
                static_cast<unsigned long long>(totalOps.load()),
                static_cast<unsigned long long>(totalSubmits.load()),
                static_cast<unsigned long long>(totalBusyRetries.load()),
                static_cast<unsigned long long>(totalChurns.load()),
                static_cast<unsigned long long>(totalWakeCycles.load()));
}

} /* namespace */

int main(int argc, char **argv) {
    const uint64_t seed = getStressSeed();
    int onlySuite = 0;
    if (argc >= 3 && std::strcmp(argv[1], "--suite") == 0) {
        onlySuite = std::atoi(argv[2]);
    }
    std::printf("=== test_gpuvm_stress (seed=0x%016llx) ===\n", static_cast<unsigned long long>(seed));
    if (onlySuite == 0 || onlySuite == 1) runShadowEquivalenceSuite(seed);
    if (onlySuite == 0 || onlySuite == 2) runPtPressureAndSweepSuite(seed);
    if (onlySuite == 0 || onlySuite == 3) runTargetedBugARaceSuite();
    if (onlySuite == 0 || onlySuite == 4) runConcurrentTsanHammerSuite(seed);
    std::printf("PASS: test_gpuvm_stress (all requested suites + zero-leak oracle passed)\n");
    return 0;
}
