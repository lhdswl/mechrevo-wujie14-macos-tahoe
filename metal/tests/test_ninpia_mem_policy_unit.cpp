/*
 * test_ninpia_mem_policy_unit.cpp — Host ASan+UBSan unit test suite for
 * NinpiaMetal v63 memory footprint, cache TTL, and idle-trim policy.
 */

#include "ninpia_metal/ninpia_mem_policy.h"

#include <assert.h>
#include <stdio.h>

static void test_defaults_and_ram_scaling(void)
{
    const uint64_t kMiB = 1024ull * 1024ull;
    const uint64_t kGiB = 1024ull * 1024ull * 1024ull;

    const ninpia_mem_policy_cfg_t ws16 = ninpia_mem_policy_default(16ull * kGiB, true);
    assert(ws16.bo_cache_max_bytes == 64ull * kMiB);
    assert(ws16.bo_cache_max_entries == 32u);
    assert(ws16.bo_cache_max_single == 48ull * kMiB);
    assert(ws16.iosurf_max_bytes == 384ull * kMiB);
    assert(ws16.iosurf_max_count == 1024u);
    assert(ws16.iosurf_pass1_miss_mask == 7u);

    const ninpia_mem_policy_cfg_t app16 = ninpia_mem_policy_default(16ull * kGiB, false);
    assert(app16.bo_cache_max_bytes == 128ull * kMiB);
    assert(app16.bo_cache_max_entries == 24u);
    assert(app16.bo_cache_max_single == 128ull * kMiB);
    assert(app16.iosurf_max_bytes == 512ull * kMiB);
    assert(app16.iosurf_max_count == 1536u);

    const ninpia_mem_policy_cfg_t app32 = ninpia_mem_policy_default(32ull * kGiB, false);
    assert(app32.bo_cache_max_bytes == 128ull * kMiB);
    assert(app32.bo_cache_max_single == 128ull * kMiB);
    assert(app32.iosurf_max_bytes == 512ull * kMiB);
    assert(app32.iosurf_max_count == 1536u);

    const ninpia_mem_policy_cfg_t app8 = ninpia_mem_policy_default(8ull * kGiB, true);
    assert(app8.bo_cache_max_bytes == 48ull * kMiB);
    assert(app8.bo_cache_max_single == 24ull * kMiB);
    assert(app8.iosurf_max_bytes == 256ull * kMiB);
    assert(app8.iosurf_max_count == 768u);

    const ninpia_mem_policy_cfg_t client8 = ninpia_mem_policy_default(8ull * kGiB, false);
    assert(client8.bo_cache_max_bytes == 32ull * kMiB);
    assert(client8.bo_cache_max_entries == 16u);
    assert(client8.bo_cache_max_single == 24ull * kMiB);
}

static void test_honest_iosurf_byte_accounting(void)
{
    /* Full-screen 2880x1800 BGRA8 = 20,736,000 B, padded allocSz = 20,971,520 B.
     * WindowServer must NEVER count this as 0 bytes! */
    const uint64_t full = ninpia_mem_iosurf_counted_bytes(20971520ull, 2880u, 1800u, 4u, 0u);
    assert(full == 20971520ull);

    /* Single-plane RGBA16F (bpe=8) where allocSz matches pixel area. */
    const uint64_t fp16 = ninpia_mem_iosurf_counted_bytes(41472000ull, 2880u, 1800u, 8u, 1u);
    assert(fp16 == 41472000ull);

    /* Multi-plane NV12 4K: each plane counts only its own w*h*bpe, no 2x double count. */
    const uint64_t y_plane = ninpia_mem_iosurf_counted_bytes(12441600ull, 3840u, 2160u, 1u, 2u);
    const uint64_t uv_plane = ninpia_mem_iosurf_counted_bytes(12441600ull, 1920u, 1080u, 2u, 2u);
    assert(y_plane == 3840ull * 2160ull);
    assert(uv_plane == 1920ull * 1080ull * 2ull);
    assert(y_plane + uv_plane == 12441600ull);

    /* Zero / overflow defensive handling. */
    assert(ninpia_mem_iosurf_counted_bytes(4096ull, 0u, 0u, 4u, 0u) == 4096ull);
    assert(ninpia_mem_iosurf_counted_bytes(0ull, 16u, 16u, 0u, 0u) == 1024ull);
}

static void test_private_dcc_zero_cpu_map_and_bo_bypass(void)
{
    const uint64_t kMiB = 1024ull * 1024ull;
    const ninpia_mem_policy_cfg_t cfg = ninpia_mem_policy_default(16ull << 30, true);

    /* Private DCC RTs never need permanent CPU mapping. */
    assert(!ninpia_mem_dcc_needs_cpu_map(/*is_private=*/true, /*dcc_enabled=*/true));
    assert(!ninpia_mem_dcc_needs_cpu_map(/*is_private=*/true, /*dcc_enabled=*/false));
    /* Shared/Managed DCC textures still get CPU map. */
    assert(ninpia_mem_dcc_needs_cpu_map(/*is_private=*/false, /*dcc_enabled=*/true));
    assert(!ninpia_mem_dcc_needs_cpu_map(/*is_private=*/false, /*dcc_enabled=*/false));

    /* Private needZero without CPU map bypasses _boCache when gpu_zero_ok=false,
     * but v69 gpu_zero_ok=true (Private DCC RTs cleared on GPU via CP_DMA) hits _boCache! */
    assert(ninpia_mem_bo_cache_bypass(true, true, false, false, 20ull * kMiB, &cfg));
    assert(ninpia_mem_bo_cache_bypass_ex(true, true, false, false, false, 20ull * kMiB, &cfg));
    assert(!ninpia_mem_bo_cache_bypass_ex(true, true, false, true, false, 20ull * kMiB, &cfg));
    /* Even with gpu_zero_ok=true, oversized (>48 MiB on WS 16 GiB) or tiny (<16 KiB) still bypass. */
    assert(ninpia_mem_bo_cache_bypass_ex(true, true, false, true, false, 64ull * kMiB, &cfg));
    assert(ninpia_mem_bo_cache_bypass_ex(true, true, false, true, false, 4096ull, &cfg));
    /* Normal Private or Shared BO within [16 KiB, 48 MiB] uses _boCache; 83 MiB 4x MSAA hits app16 cache. */
    assert(!ninpia_mem_bo_cache_bypass(true, false, false, false, 20ull * kMiB, &cfg));
    assert(!ninpia_mem_bo_cache_bypass(false, true, true, false, 4ull * kMiB, &cfg));
    const ninpia_mem_policy_cfg_t appCfg = ninpia_mem_policy_default(16ull << 30, false);
    assert(!ninpia_mem_bo_cache_bypass(true, false, false, false, 104ull * kMiB, &appCfg));
    assert(ninpia_mem_bo_cache_bypass(true, false, false, false, 140ull * kMiB, &appCfg));
    /* Oversized (>48 MiB on WS) or tiny (<16 KiB) or special flags bypass _boCache. */
    assert(ninpia_mem_bo_cache_bypass(false, false, true, false, 64ull * kMiB, &cfg));
    assert(ninpia_mem_bo_cache_bypass(false, false, true, false, 4096ull, &cfg));
    assert(ninpia_mem_bo_cache_bypass(false, false, true, true, 1ull * kMiB, &cfg));
}

static void test_iosurf_eviction_reasons(void)
{
    const uint64_t kSec = 1000000000ull;
    const uint64_t kMiB = 1024ull * 1024ull;
    const ninpia_mem_policy_cfg_t cfg = ninpia_mem_policy_default(16ull << 30, true);
    const uint64_t t0 = 100ull * kSec;

    /* Active non-volatile surface touched 50ms ago -> KEEP. */
    assert(ninpia_mem_iosurf_evict_reason(t0 + 50000000ull, t0, 20ull * kMiB,
                                       2, 1u, NINPIA_IOSURF_PURGE_NONVOLATILE,
                                       true, &cfg) == NINPIA_IOSURF_KEEP);

    /* Dead surface (CFGetRetainCount <= self_count && !in_use) -> EVICT_DEAD immediately. */
    assert(ninpia_mem_iosurf_evict_reason(t0 + 1000ull, t0, 20ull * kMiB,
                                       1, 1u, NINPIA_IOSURF_PURGE_NONVOLATILE,
                                       false, &cfg) == NINPIA_IOSURF_EVICT_DEAD);
    /* v75: Cross-process active surface (in_use=true, e.g. WindowServer scanout while local
     * GPU process dropped its wrapper ref) -> KEEP until idle TTL or in_use clears! */
    assert(ninpia_mem_iosurf_evict_reason_ex(t0 + 1000ull, t0, 20ull * kMiB,
                                          1, 1u, /*in_use=*/true,
                                          NINPIA_IOSURF_PURGE_NONVOLATILE,
                                          false, &cfg) == NINPIA_IOSURF_KEEP);
    assert(ninpia_mem_iosurf_evict_reason_ex(t0 + 24ull * kSec, t0, 20ull * kMiB,
                                          1, 1u, /*in_use=*/true,
                                          NINPIA_IOSURF_PURGE_NONVOLATILE,
                                          true, &cfg) == NINPIA_IOSURF_EVICT_IDLE_TTL);
    /* Multi-plane dead surface (2 planes held by cache, rc == 2). */
    assert(ninpia_mem_iosurf_evict_reason(t0 + 1000ull, t0, 8ull * kMiB,
                                       2, 2u, NINPIA_IOSURF_PURGE_NONVOLATILE,
                                       false, &cfg) == NINPIA_IOSURF_EVICT_DEAD);

    /* Empty IOSurface (kernel already purged pages) -> EVICT_VOLATILE immediately. */
    assert(ninpia_mem_iosurf_evict_reason(t0 + 1000ull, t0, 17ull * kMiB,
                                       3, 1u, NINPIA_IOSURF_PURGE_EMPTY,
                                       false, &cfg) == NINPIA_IOSURF_EVICT_VOLATILE);
    /* v69: Active Chromium/Electron swapchain marked Volatile 16 ms ago -> KEEP (zero ping-pong),
     * while Volatile surface untouched >= volatile_idle_ttl_ns (4s) -> EVICT_VOLATILE! */
    assert(ninpia_mem_iosurf_evict_reason(t0 + 16000000ull, t0, 17ull * kMiB,
                                       3, 1u, NINPIA_IOSURF_PURGE_VOLATILE,
                                       false, &cfg) == NINPIA_IOSURF_KEEP);
    assert(ninpia_mem_iosurf_evict_reason(t0 + 7999000000ull, t0, 17ull * kMiB,
                                       3, 1u, NINPIA_IOSURF_PURGE_VOLATILE,
                                       true, &cfg) == NINPIA_IOSURF_KEEP);
    assert(ninpia_mem_iosurf_evict_reason(t0 + 8ull * kSec, t0, 17ull * kMiB,
                                       3, 1u, NINPIA_IOSURF_PURGE_VOLATILE,
                                       false, &cfg) == NINPIA_IOSURF_EVICT_VOLATILE);
    assert(ninpia_mem_iosurf_evict_reason(t0 + 8ull * kSec, t0, 17ull * kMiB,
                                       3, 1u, NINPIA_IOSURF_PURGE_VOLATILE,
                                       true, &cfg) == NINPIA_IOSURF_EVICT_VOLATILE);

    /* Large live surface (>=1 MiB) untouched for 24s -> EVICT_IDLE_TTL only when check_idle_ttl=true. */
    assert(ninpia_mem_iosurf_evict_reason(t0 + 23ull * kSec, t0, 13ull * kMiB,
                                       2, 1u, NINPIA_IOSURF_PURGE_NONVOLATILE,
                                       true, &cfg) == NINPIA_IOSURF_KEEP);
    assert(ninpia_mem_iosurf_evict_reason(t0 + 24ull * kSec, t0, 13ull * kMiB,
                                       2, 1u, NINPIA_IOSURF_PURGE_NONVOLATILE,
                                       true, &cfg) == NINPIA_IOSURF_EVICT_IDLE_TTL);
    assert(ninpia_mem_iosurf_evict_reason(t0 + 24ull * kSec, t0, 13ull * kMiB,
                                       2, 1u, NINPIA_IOSURF_PURGE_NONVOLATILE,
                                       false, &cfg) == NINPIA_IOSURF_KEEP);

    /* Small live surface (<1 MiB) uses 30s TTL. */
    assert(ninpia_mem_iosurf_evict_reason(t0 + 25ull * kSec, t0, 65536ull,
                                       2, 1u, NINPIA_IOSURF_PURGE_NONVOLATILE,
                                       true, &cfg) == NINPIA_IOSURF_KEEP);
    assert(ninpia_mem_iosurf_evict_reason(t0 + 30ull * kSec, t0, 65536ull,
                                       2, 1u, NINPIA_IOSURF_PURGE_NONVOLATILE,
                                       true, &cfg) == NINPIA_IOSURF_EVICT_IDLE_TTL);

    /* Clock skew / zero stamp safety. */
    assert(!ninpia_mem_age_expired(t0 - 1ull, t0, 1ull * kSec));
    assert(!ninpia_mem_age_expired(t0 + 100ull * kSec, 0ull, 1ull * kSec));

    /* v78: Hot-path IOSurfaceSetPurgeable() IOKit trap throttle. */
    /* Dead surface never needs purgeable query (reaped as EVICT_DEAD). */
    assert(!ninpia_mem_iosurf_should_query_purgeable(t0 + 10ull * kSec, t0, false, true, &cfg));
    assert(!ninpia_mem_iosurf_should_query_purgeable(t0 + 10ull * kSec, t0, false, false, &cfg));
    /* Actively-rendered live surface (<500ms) skips IOKit trap on hot-path miss sweep. */
    assert(!ninpia_mem_iosurf_should_query_purgeable(t0 + 16000000ull, t0, true, false, &cfg));
    assert(!ninpia_mem_iosurf_should_query_purgeable(t0 + 499000000ull, t0, true, false, &cfg));
    /* Older live surface (>=500ms) or idle-trim sweep (check_idle_ttl=true) ALWAYS queries. */
    assert(ninpia_mem_iosurf_should_query_purgeable(t0 + 500000000ull, t0, true, false, &cfg));
    assert(ninpia_mem_iosurf_should_query_purgeable(t0 + 16000000ull, t0, true, true, &cfg));
    assert(ninpia_mem_iosurf_should_query_purgeable(t0 + 16000000ull, 0ull, true, false, &cfg));
}

static void test_submit_slots_and_timer_quiescence(void)
{
    const uint64_t kSec = 1000000000ull;
    const ninpia_mem_policy_cfg_t cfg = ninpia_mem_policy_default(16ull << 30, false);
    const uint64_t t0 = 50ull * kSec;

    /* Slot 0 is ALWAYS kept hot. */
    assert(!ninpia_mem_submit_slot_evictable(0u, 0ull, true, t0 + 100ull * kSec, t0,
                                          cfg.submit_slot_idle_ttl_ns));
    /* In-flight slot (pending_seq != 0) is NEVER evicted. */
    assert(!ninpia_mem_submit_slot_evictable(1u, 42ull, true, t0 + 100ull * kSec, t0,
                                          cfg.submit_slot_idle_ttl_ns));
    /* Unallocated slot is not evicted. */
    assert(!ninpia_mem_submit_slot_evictable(2u, 0ull, false, t0 + 100ull * kSec, t0,
                                          cfg.submit_slot_idle_ttl_ns));
    /* Extra idle slot 1..7 evicted once >= 6s old. */
    assert(!ninpia_mem_submit_slot_evictable(1u, 0ull, true, t0 + 5ull * kSec, t0,
                                          cfg.submit_slot_idle_ttl_ns));
    assert(ninpia_mem_submit_slot_evictable(1u, 0ull, true, t0 + 6ull * kSec, t0,
                                         cfg.submit_slot_idle_ttl_ns));

    /* Demand-armed timer disarms to 0 wakeups ONLY when all caches are empty. */
    assert(!ninpia_mem_should_rearm_idle_trim(0u, 0u, 0u, 0u, false));
    assert(ninpia_mem_should_rearm_idle_trim(1u, 0u, 0u, 0u, false));
    assert(ninpia_mem_should_rearm_idle_trim(0u, 1u, 0u, 0u, false));
    assert(ninpia_mem_should_rearm_idle_trim(0u, 0u, 1u, 0u, false));
    assert(ninpia_mem_should_rearm_idle_trim(0u, 0u, 0u, 1u, false));
    assert(ninpia_mem_should_rearm_idle_trim(0u, 0u, 0u, 0u, true));
}

static void test_bo_cache_bounded_best_fit(void)
{
    const uint64_t kKiB = 1024ull;
    const uint64_t kMiB = 1024ull * 1024ull;

    /* Exact match always fits; smaller never fits. */
    assert(ninpia_mem_bo_cache_size_fits(600ull * kKiB, 600ull * kKiB));
    assert(!ninpia_mem_bo_cache_size_fits(596ull * kKiB, 600ull * kKiB));
    assert(!ninpia_mem_bo_cache_size_fits(600ull * kKiB, 0ull));

    /* Small/medium: up to +25% slack allowed, >25% rejected. */
    assert(ninpia_mem_bo_cache_size_fits(750ull * kKiB, 600ull * kKiB));   /* +150 KiB == 25% */
    assert(!ninpia_mem_bo_cache_size_fits(756ull * kKiB, 600ull * kKiB));  /* +156 KiB > 25% */

    /* Large: Shared slack hard-capped at +256 KiB regardless of 25%. */
    assert(ninpia_mem_bo_cache_size_fits(4ull * kMiB + 256ull * kKiB, 4ull * kMiB));
    assert(!ninpia_mem_bo_cache_size_fits(4ull * kMiB + 260ull * kKiB, 4ull * kMiB));

    /* v76: GPU-only Private/Memoryless proportional slack up to 2 MiB absorbs Chrome
     * 1472..2048x352 4xMSAA Depth/Stencil animation steps (~512 KiB..1.4 MiB) while
     * keeping Shared BOs tightly bounded at 256 KiB and small GPU-only BOs at req/4. */
    assert(ninpia_mem_bo_cache_size_fits_ex(14500ull * kKiB, 13100ull * kKiB, true));
    assert(!ninpia_mem_bo_cache_size_fits_ex(14500ull * kKiB, 13100ull * kKiB, false));
    assert(ninpia_mem_bo_cache_size_fits_ex(16ull * kMiB + 2ull * kMiB, 16ull * kMiB, true));
    assert(!ninpia_mem_bo_cache_size_fits_ex(16ull * kMiB + 2ull * kMiB + 4096ull, 16ull * kMiB, true));
    assert(!ninpia_mem_bo_cache_size_fits_ex(512ull * kKiB + 132ull * kKiB, 512ull * kKiB, true));

    /* Preference: matching VRAM/GTT domain beats size; within same domain cpu-map match beats mismatch, then smaller wins. */
    assert(ninpia_mem_bo_cache_prefer(640ull * kKiB, true, 600ull * kKiB, false, true));
    assert(!ninpia_mem_bo_cache_prefer(600ull * kKiB, false, 640ull * kKiB, true, true));
    assert(ninpia_mem_bo_cache_prefer(600ull * kKiB, true, 640ull * kKiB, true, true));
    assert(!ninpia_mem_bo_cache_prefer(640ull * kKiB, true, 600ull * kKiB, true, true));
    /* Private (want_cpu=false) prefers unmapped GTT BO over CPU-mapped GTT BO even if slightly larger. */
    assert(ninpia_mem_bo_cache_prefer_ex(640ull * kKiB, false, false, 600ull * kKiB, false, true, false, false));
    assert(!ninpia_mem_bo_cache_prefer_ex(600ull * kKiB, false, true, 640ull * kKiB, false, false, false, false));
}

int main(void)
{
    test_defaults_and_ram_scaling();
    test_honest_iosurf_byte_accounting();
    test_private_dcc_zero_cpu_map_and_bo_bypass();
    test_iosurf_eviction_reasons();
    test_submit_slots_and_timer_quiescence();
    test_bo_cache_bounded_best_fit();
    printf("PASS: test_ninpia_mem_policy_unit (6/6 policy invariants verified)\n");
    return 0;
}
