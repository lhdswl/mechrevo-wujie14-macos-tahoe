/*
 * ninpia_mem_policy.h — Pure C/C++ memory footprint, cache TTL, and idle-trim
 * policy for NinpiaMetal (v63+).
 *
 * Kept strictly free of Objective-C / IOKit / Metal headers so every decision
 * rule can be exhaustively verified on the host under ASan + UBSan before
 * linking into NinpiaMTLDriver.bundle.
 */

#ifndef NINPIA_METAL_MEM_POLICY_H
#define NINPIA_METAL_MEM_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Matches <IOSurface/IOSurfaceTypes.h> kIOSurfacePurgeable* values. */
enum ninpia_iosurf_purge_state {
    NINPIA_IOSURF_PURGE_NONVOLATILE = 0,
    NINPIA_IOSURF_PURGE_VOLATILE    = 1,
    NINPIA_IOSURF_PURGE_EMPTY       = 2,
};

enum ninpia_iosurf_evict_reason {
    NINPIA_IOSURF_KEEP           = 0,
    NINPIA_IOSURF_EVICT_DEAD     = 1, /* CFGetRetainCount <= self_count */
    NINPIA_IOSURF_EVICT_VOLATILE = 2, /* Marked kIOSurfacePurgeableVolatile or Empty */
    NINPIA_IOSURF_EVICT_IDLE_TTL = 3, /* Untouched past idle TTL during idle trim */
};

typedef struct ninpia_mem_policy_cfg {
    uint64_t bo_cache_max_bytes;
    uint32_t bo_cache_max_entries;
    uint64_t bo_cache_min_bytes;
    uint64_t bo_cache_max_single;
    uint64_t bo_cache_ttl_ns;

    uint64_t iosurf_max_bytes;
    size_t   iosurf_max_count;
    uint32_t iosurf_pass1_miss_mask;   /* Run Pass 1 every (mask + 1) misses */
    uint64_t iosurf_large_bytes;       /* Threshold separating large vs small TTL */
    uint64_t iosurf_large_idle_ttl_ns;
    uint64_t iosurf_small_idle_ttl_ns;

    uint64_t volatile_idle_ttl_ns;     /* MTLPurgeableStateVolatile auto-purge TTL */
    uint64_t submit_slot_idle_ttl_ns;  /* Idle reclaim TTL for _submitSlots[1..7] */
    uint64_t idle_trim_delay_ns;       /* Coalesced one-shot timer interval */
    uint64_t idle_trim_leeway_ns;      /* Dispatch timer coalescing leeway */
} ninpia_mem_policy_cfg_t;

static inline ninpia_mem_policy_cfg_t ninpia_mem_policy_default(uint64_t phys_ram_bytes,
                                                          bool is_window_server)
{
    ninpia_mem_policy_cfg_t cfg;
    const uint64_t kMiB = 1024ull * 1024ull;
    const uint64_t kSec = 1000000000ull;

    /* Tight per-process BO reuse cache with fast 3s idle expiry:
     * - WindowServer stays strictly bounded at 48 MiB (covers 2880x1800 RGBA16F ~41.5 MiB
     *   without RSS bloat).
     * - On >=14 GiB systems, GPU clients (Chrome Skia Graphite / Electron / VideoFusion)
     *   get 128 MiB / 128 MiB single-entry cap so full-screen 2880x1800 4x MSAA Color (83 MiB)
     *   or Depth32Float_Stencil8 (104 MiB) Private/Memoryless RTs reuse cleanly instead of
     *   thrashing ninpia_bo_alloc + GPUVM PT teardown + TLB flushes, expiring to 0 B after 3s idle. */
    const bool largeRam = (phys_ram_bytes >= (14ull << 30));
    cfg.bo_cache_max_bytes   = is_window_server ? ((largeRam ? 64ull : 48ull) * kMiB)
                                                : ((largeRam ? 128ull : 32ull) * kMiB);
    cfg.bo_cache_max_entries = is_window_server ? (largeRam ? 32u : 24u)
                                                : (largeRam ? 24u : 16u);
    cfg.bo_cache_min_bytes   = 16384ull;
    cfg.bo_cache_max_single  = is_window_server ? ((largeRam ? 48ull : 24ull) * kMiB)
                                                : ((largeRam ? 128ull : 24ull) * kMiB);
    cfg.bo_cache_ttl_ns      = 10ull * kSec;

    /* Honest RAM-scaled IOSurface cache ceiling (no WindowServer 0-byte exemption).
     * v80+: WindowServer stays strictly bounded at 384 MiB on 16 GiB RAM (White-Mac low
     * footprint), while non-WindowServer GPU clients (Chrome Skia Graphite/Dawn ~380 MiB
     * across 115 surfaces, Electron, VideoFusion) receive 512 MiB / 1536 entries on >=14 GiB
     * RAM with relaxed active-session TTLs (8s volatile, 24s large idle) to cut desktop
     * GPUVM PT/TLB churn while keeping instant 0ms dead reap and 0ms memory-pressure drain. */
    if (phys_ram_bytes >= (24ull << 30)) {
        cfg.iosurf_max_bytes = 512ull * kMiB;
        cfg.iosurf_max_count = 1536u;
    } else if (phys_ram_bytes >= (14ull << 30)) {
        cfg.iosurf_max_bytes = is_window_server ? (384ull * kMiB) : (512ull * kMiB);
        cfg.iosurf_max_count = is_window_server ? 1024u : 1536u;
    } else {
        cfg.iosurf_max_bytes = 256ull * kMiB;
        cfg.iosurf_max_count = 768u;
    }

    cfg.iosurf_pass1_miss_mask   = 7u; /* sweep dead/volatile every 8 cache misses */
    cfg.iosurf_large_bytes       = 1ull * kMiB;
    cfg.iosurf_large_idle_ttl_ns = 24ull * kSec;
    cfg.iosurf_small_idle_ttl_ns = 30ull * kSec;

    cfg.volatile_idle_ttl_ns     = 8ull * kSec;
    cfg.submit_slot_idle_ttl_ns  = 6ull * kSec;
    cfg.idle_trim_delay_ns       = 4ull * kSec;
    cfg.idle_trim_leeway_ns      = 1ull * kSec;
    return cfg;
}

/* Honest byte accounting for any IOSurface backing (including WindowServer).
 * Single-plane surfaces use max(w*h*bpe, surf_alloc_size) to account for stride
 * padding; multi-plane surfaces use per-plane w*h*bpe to avoid double-counting. */
static inline uint64_t ninpia_mem_iosurf_counted_bytes(uint64_t surf_alloc_size,
                                                    uint64_t width,
                                                    uint64_t height,
                                                    uint32_t bpe,
                                                    size_t plane_count)
{
    const uint64_t eff_bpe = (bpe != 0u) ? (uint64_t)bpe : 4ull;
    uint64_t plane_bytes = 0ull;
    if (width != 0u && height != 0u &&
        width <= UINT64_MAX / eff_bpe &&
        height <= UINT64_MAX / (width * eff_bpe)) {
        plane_bytes = width * height * eff_bpe;
    }
    if (plane_count <= 1u && surf_alloc_size > plane_bytes) {
        return surf_alloc_size;
    }
    return (plane_bytes > 0ull) ? plane_bytes : surf_alloc_size;
}

/* Private DCC render targets receive kernel-zeroed BOs (NINPIAN_PLACED_ZEROED) and
 * never need a permanent CPU mapping (IOKit VA/footprint bloat). */
static inline bool ninpia_mem_dcc_needs_cpu_map(bool is_private, bool dcc_enabled)
{
    return dcc_enabled && !is_private;
}

static inline bool ninpia_mem_bo_cache_bypass_ex(bool is_private,
                                              bool need_zero,
                                              bool need_cpu_map,
                                              bool gpu_zero_ok,
                                              bool has_special_flags,
                                              uint64_t bo_size,
                                              const ninpia_mem_policy_cfg_t *cfg)
{
    if (!cfg || has_special_flags) {
        return true;
    }
    /* Private zeroed allocations (e.g. Private DCC RTs) bypass _boCache ONLY when
     * the caller cannot zero metadata on GPU (v69+: Private DCC textures reuse
     * cached unmapped Private BOs and clear DCC metadata via 1-us CP_DMA fill,
     * eliminating ~33-75/s GPUVM PT teardown & TLB flush churn with 0 CPU map). */
    if (is_private && need_zero && !need_cpu_map && !gpu_zero_ok) {
        return true;
    }
    if (cfg->bo_cache_max_bytes == 0ull || cfg->bo_cache_max_entries == 0u) {
        return true;
    }
    return (bo_size < cfg->bo_cache_min_bytes) || (bo_size > cfg->bo_cache_max_single);
}

static inline bool ninpia_mem_bo_cache_bypass(bool is_private,
                                           bool need_zero,
                                           bool need_cpu_map,
                                           bool has_special_flags,
                                           uint64_t bo_size,
                                           const ninpia_mem_policy_cfg_t *cfg)
{
    return ninpia_mem_bo_cache_bypass_ex(is_private, need_zero, need_cpu_map,
                                      /*gpu_zero_ok=*/false, has_special_flags,
                                      bo_size, cfg);
}

/* v66/v76: Bounded best-fit reuse for _boCache.
 * Chrome/Electron/WindowServer create transient RTs and buffers whose sizes vary
 * frame-to-frame (e.g. 600 KiB vs 640 KiB, or 1472..2048x352 4xMSAA Depth/Stencil
 * animation tiles stepping by ~512 KiB). Allowing bounded slack (<= min(req/4, 256 KiB)
 * for CPU-mapped Shared BOs, <= min(req/4, 2 MiB) for unmapped Private/Memoryless BOs)
 * eliminates kernel ninpia_bo_alloc / vmMap / vmUnmap / pt_reclaim churn without inflating
 * CPU-mapped footprint, and all entries still expire to 0 B after 3s idle. */
static inline bool ninpia_mem_bo_cache_size_fits_ex(uint64_t cached_size,
                                                 uint64_t req_size,
                                                 bool is_gpu_only)
{
    if (req_size == 0ull || cached_size < req_size) {
        return false;
    }
    if (cached_size == req_size) {
        return true;
    }
    uint64_t max_slack = req_size / 4ull;
    const uint64_t kCapSlack = is_gpu_only ? (2ull * 1024ull * 1024ull)
                                           : (256ull * 1024ull);
    if (max_slack > kCapSlack) {
        max_slack = kCapSlack;
    }
    return (cached_size - req_size) <= max_slack;
}

static inline bool ninpia_mem_bo_cache_size_fits(uint64_t cached_size, uint64_t req_size)
{
    return ninpia_mem_bo_cache_size_fits_ex(cached_size, req_size, false);
}

static inline bool ninpia_mem_bo_cache_prefer_ex(uint64_t cand_size,
                                              bool cand_vram,
                                              bool cand_has_cpu,
                                              uint64_t best_size,
                                              bool best_vram,
                                              bool best_has_cpu,
                                              bool want_vram,
                                              bool want_cpu)
{
    const bool cand_dom = (cand_vram == want_vram);
    const bool best_dom = (best_vram == want_vram);
    if (cand_dom != best_dom) {
        return cand_dom;
    }
    const bool cand_cpu = (cand_has_cpu == want_cpu);
    const bool best_cpu = (best_has_cpu == want_cpu);
    if (cand_cpu != best_cpu) {
        return cand_cpu;
    }
    return cand_size < best_size;
}

static inline bool ninpia_mem_bo_cache_prefer(uint64_t cand_size,
                                           bool cand_vram,
                                           uint64_t best_size,
                                           bool best_vram,
                                           bool want_vram)
{
    return ninpia_mem_bo_cache_prefer_ex(cand_size, cand_vram, false,
                                      best_size, best_vram, false,
                                      want_vram, false);
}

static inline bool ninpia_mem_age_expired(uint64_t now_ns, uint64_t stamp_ns, uint64_t ttl_ns)
{
    if (ttl_ns == 0ull) {
        return true;
    }
    if (stamp_ns == 0ull || now_ns < stamp_ns) {
        return false;
    }
    return (now_ns - stamp_ns) >= ttl_ns;
}

/* v78: Hot-path IOSurfaceSetPurgeable() IOKit trap throttle.
 * On hot-path miss sweeps (check_idle_ttl == false), querying IOSurfaceSetPurgeable
 * (an IOConnectCallMethod kernel trap) on 50-200 actively-rendered live IOSurfaces
 * stalls Chrome/Electron GPU main threads under _ioSurfLock even though any surface
 * touched within the last 500 ms is live and cannot exceed volatile_idle_ttl_ns (4s).
 * Idle-trim sweeps (check_idle_ttl == true) still query every live surface so idle
 * volatile/empty surfaces always reclaim promptly. */
static inline bool ninpia_mem_iosurf_should_query_purgeable(uint64_t now_ns,
                                                         uint64_t last_use_ns,
                                                         bool is_live,
                                                         bool check_idle_ttl,
                                                         const ninpia_mem_policy_cfg_t *cfg)
{
    if (!is_live) {
        return false;
    }
    if (check_idle_ttl || !cfg) {
        return true;
    }
    const uint64_t kHotSkipNs = 500000000ull; /* 500 ms */
    const uint64_t guard_ns = (cfg->volatile_idle_ttl_ns < kHotSkipNs)
                                  ? cfg->volatile_idle_ttl_ns
                                  : kHotSkipNs;
    if (guard_ns == 0ull || last_use_ns == 0ull || now_ns < last_use_ns) {
        return true;
    }
    return (now_ns - last_use_ns) >= guard_ns;
}

static inline int ninpia_mem_iosurf_evict_reason_ex(uint64_t now_ns,
                                                 uint64_t last_use_ns,
                                                 uint64_t bytes,
                                                 int64_t retain_count,
                                                 uint32_t self_count,
                                                 bool in_use,
                                                 int purgeable_state,
                                                 bool check_idle_ttl,
                                                 const ninpia_mem_policy_cfg_t *cfg)
{
    const int64_t mine = (self_count > 0u) ? (int64_t)self_count : 1ll;
    /* v75: When another process (WindowServer / Chromium compositor) holds an active
     * IOSurface use-count (IOSurfaceIsInUse == true), the surface is NOT dead even if
     * the local GPU process temporarily dropped its IOSurfaceRef wrapper between frames.
     * Genuinely dead local surfaces (retain_count <= mine && !in_use) still reap at 0ms. */
    if (retain_count <= mine && !in_use) {
        return NINPIA_IOSURF_EVICT_DEAD;
    }
    if (purgeable_state == NINPIA_IOSURF_PURGE_EMPTY) {
        return NINPIA_IOSURF_EVICT_VOLATILE;
    }
    if (purgeable_state == NINPIA_IOSURF_PURGE_VOLATILE) {
        /* v69: Chromium/Electron/WebKit mark returned swapchain IOSurfaces Volatile
         * for ~16 ms between frames and NonVolatile on the very next frame. Reap
         * Volatile entries once untouched >= volatile_idle_ttl_ns (4s) instead of
         * 0 ms so active 60/120 Hz swapchains never ping-pong unwire/re-import,
         * while idle volatile surfaces still release wired RAM promptly. */
        if (!cfg || ninpia_mem_age_expired(now_ns, last_use_ns, cfg->volatile_idle_ttl_ns)) {
            return NINPIA_IOSURF_EVICT_VOLATILE;
        }
        return NINPIA_IOSURF_KEEP;
    }
    if (check_idle_ttl && cfg) {
        const uint64_t ttl = (bytes >= cfg->iosurf_large_bytes)
                                 ? cfg->iosurf_large_idle_ttl_ns
                                 : cfg->iosurf_small_idle_ttl_ns;
        if (ninpia_mem_age_expired(now_ns, last_use_ns, ttl)) {
            return NINPIA_IOSURF_EVICT_IDLE_TTL;
        }
    }
    return NINPIA_IOSURF_KEEP;
}

static inline int ninpia_mem_iosurf_evict_reason(uint64_t now_ns,
                                              uint64_t last_use_ns,
                                              uint64_t bytes,
                                              int64_t retain_count,
                                              uint32_t self_count,
                                              int purgeable_state,
                                              bool check_idle_ttl,
                                              const ninpia_mem_policy_cfg_t *cfg)
{
    return ninpia_mem_iosurf_evict_reason_ex(now_ns, last_use_ns, bytes, retain_count,
                                          self_count, /*in_use=*/false, purgeable_state,
                                          check_idle_ttl, cfg);
}

static inline bool ninpia_mem_submit_slot_evictable(uint32_t slot_idx,
                                                 uint64_t pending_seq,
                                                 bool has_bos,
                                                 uint64_t now_ns,
                                                 uint64_t last_used_ns,
                                                 uint64_t ttl_ns)
{
    /* Always keep slot 0 hot for zero-latency first submission. */
    if (slot_idx == 0u || !has_bos || pending_seq != 0ull) {
        return false;
    }
    return ninpia_mem_age_expired(now_ns, last_used_ns, ttl_ns);
}

/* Demand-armed quiescence check: once all caches/volatile resources/extra slots
 * are drained, disarm the timer completely (0.0 wakeups/sec while idle). */
static inline bool ninpia_mem_should_rearm_idle_trim(uint32_t bo_cache_count,
                                                  size_t iosurf_keep_count,
                                                  size_t volatile_count,
                                                  uint32_t extra_submit_slots_live,
                                                  bool has_idle_slabs)
{
    return (bo_cache_count > 0u) ||
           (iosurf_keep_count > 0u) ||
           (volatile_count > 0u) ||
           (extra_submit_slots_live > 0u) ||
           has_idle_slabs;
}

#ifdef __cplusplus
}
#endif

#endif /* NINPIA_METAL_MEM_POLICY_H */
