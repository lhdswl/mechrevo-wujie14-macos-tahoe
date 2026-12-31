/*
 * ninpia_vcn_zc_policy.h — Pure C VCN 4.0.2 Zero-Copy IOSurface Eligibility Policy.
 * Zero IOKit / CoreVideo / macOS dependencies so host ASan+UBSan unit tests
 * verify every alignment, bounds, overflow, and fallback boundary deterministically.
 */
#ifndef NINPIA_VCN_ZC_POLICY_H
#define NINPIA_VCN_ZC_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Dedicated zero-copy IOSurface VA sub-window inside each client's 1 GiB VA slot:
 *   [base_va + 0 .. base_va + 512 MiB)       : session/work/dpb/target BOs (checked by ninpia_vcn_zc_begin)
 *   [base_va + 512 MiB .. base_va + 1024 MiB): Adaptive LRU cached zero-copy IOSurface slots:
 *     - Compact mode (<= 16 MiB: 1080p NV12/P010, 1440p NV12/P010, 4K 8-bit NV12): 32 x 16 MiB slots
 *       (eliminates Belady thrashing on concurrent multi-stream 1080p/4K NLE timelines!)
 *     - Wide mode (> 16..32 MiB: 4K 10-bit P010 ~25 MiB): 16 x 32 MiB slots
 *     - > 32 MiB surfaces (8K): flush cache & use one-shot mapping inside the 512 MiB window */
#define NINPIA_VCN_ZC_VA_OFFSET         (512ULL << 20)
#define NINPIA_VCN_ZC_WINDOW_SIZE       (512ULL << 20)
#define NINPIA_VCN_ZC_MAX_MAP_SIZE      (256ULL << 20)
#define NINPIA_VCN_ZC_CACHE_MAX_SLOTS   32u
#define NINPIA_VCN_ZC_CACHE_SLOTS_16M   32u
#define NINPIA_VCN_ZC_CACHE_SLOTS_32M   16u
#define NINPIA_VCN_ZC_CACHE_STRIDE_16M  (16ULL << 20)
#define NINPIA_VCN_ZC_CACHE_STRIDE_32M  (32ULL << 20)
/* Legacy aliases preserved for compatibility */
#define NINPIA_VCN_ZC_CACHE_SLOTS       NINPIA_VCN_ZC_CACHE_MAX_SLOTS
#define NINPIA_VCN_ZC_CACHE_SLOT_STRIDE NINPIA_VCN_ZC_CACHE_STRIDE_32M

typedef struct NinpiaVcnZcCacheSlot {
    bool      valid;
    bool      read_only;
    uint32_t  surf_id;
    uintptr_t base_addr;
    uint64_t  map_size;
    uint32_t  bo_handle;
    uint64_t  gpu_va;
    uint64_t  lru_tick;
    void     *surf_ref; /* CFRetain'd IOSurfaceRef while mapped in GPUVM */
} NinpiaVcnZcCacheSlot;

typedef struct NinpiaVcnZcCache {
    NinpiaVcnZcCacheSlot slots[NINPIA_VCN_ZC_CACHE_MAX_SLOTS];
    uint32_t          active_slots; /* 32 (16 MiB stride) or 16 (32 MiB stride); 0 = uninitialized */
    uint64_t          slot_stride;  /* 16 MiB or 32 MiB; 0 = uninitialized */
    uint64_t          tick;
    uint64_t          hits;
    uint64_t          misses;
    uint64_t          evicts;
    uint64_t          mode_switches;
} NinpiaVcnZcCache;

static inline uint32_t ninpia_vcn_zc_cache_cap(const NinpiaVcnZcCache *cache) {
    if (!cache || cache->active_slots == 0u || cache->active_slots > NINPIA_VCN_ZC_CACHE_MAX_SLOTS)
        return NINPIA_VCN_ZC_CACHE_SLOTS_32M;
    return cache->active_slots;
}

static inline uint64_t ninpia_vcn_zc_cache_stride(const NinpiaVcnZcCache *cache) {
    if (!cache || cache->slot_stride == 0ULL)
        return NINPIA_VCN_ZC_CACHE_STRIDE_32M;
    return cache->slot_stride;
}

/* Select adaptive slot stride & capacity for an incoming map_size (returns true if existing slots must be flushed). */
static inline bool ninpia_vcn_zc_cache_select_mode(NinpiaVcnZcCache *cache, uint64_t map_size) {
    if (!cache || map_size == 0ULL || map_size > NINPIA_VCN_ZC_CACHE_STRIDE_32M)
        return false;
    const uint64_t want_stride = (map_size <= NINPIA_VCN_ZC_CACHE_STRIDE_16M)
                                     ? NINPIA_VCN_ZC_CACHE_STRIDE_16M
                                     : NINPIA_VCN_ZC_CACHE_STRIDE_32M;
    const uint32_t want_slots  = (want_stride == NINPIA_VCN_ZC_CACHE_STRIDE_16M)
                                     ? NINPIA_VCN_ZC_CACHE_SLOTS_16M
                                     : NINPIA_VCN_ZC_CACHE_SLOTS_32M;
    if (cache->slot_stride == 0ULL) {
        cache->slot_stride  = want_stride;
        cache->active_slots = want_slots;
        return false;
    }
    /* Only upsize stride (16M -> 32M) when an incoming surface exceeds current stride;
     * stay in 32M mode if already wide so mixed 4K10 + 1080p streams never ping-pong! */
    if (map_size > cache->slot_stride) {
        cache->slot_stride  = want_stride;
        cache->active_slots = want_slots;
        cache->mode_switches++;
        return true;
    }
    return false;
}

static inline uint64_t ninpia_vcn_zc_cache_slot_va_ex(uint64_t base_va, uint32_t slot_idx, uint64_t slot_stride) {
    return base_va + NINPIA_VCN_ZC_VA_OFFSET + (uint64_t)slot_idx * slot_stride;
}

static inline uint64_t ninpia_vcn_zc_cache_slot_va(uint64_t base_va, uint32_t slot_idx) {
    return ninpia_vcn_zc_cache_slot_va_ex(base_va, slot_idx, NINPIA_VCN_ZC_CACHE_STRIDE_32M);
}

/* Returns matching slot index [0..active_slots-1] on hit (updating LRU), else -1. */
static inline int ninpia_vcn_zc_cache_lookup(NinpiaVcnZcCache *cache,
                                          uint32_t surf_id,
                                          uintptr_t base_addr,
                                          uint64_t map_size,
                                          bool read_only) {
    if (!cache || surf_id == 0u || base_addr == 0u || map_size == 0u ||
        map_size > ninpia_vcn_zc_cache_stride(cache)) {
        return -1;
    }
    const uint32_t cap = ninpia_vcn_zc_cache_cap(cache);
    for (uint32_t i = 0u; i < cap; i++) {
        NinpiaVcnZcCacheSlot *s = &cache->slots[i];
        if (s->valid &&
            s->surf_id == surf_id &&
            s->base_addr == base_addr &&
            s->map_size == map_size &&
            s->read_only == read_only) {
            s->lru_tick = ++cache->tick;
            cache->hits++;
            return (int)i;
        }
    }
    cache->misses++;
    return -1;
}

/* Finds any existing slot carrying surf_id (e.g. reused ID with changed perms/size) so it is evicted first. */
static inline int ninpia_vcn_zc_cache_find_id(const NinpiaVcnZcCache *cache, uint32_t surf_id) {
    if (!cache || surf_id == 0u) return -1;
    const uint32_t cap = ninpia_vcn_zc_cache_cap(cache);
    for (uint32_t i = 0u; i < cap; i++) {
        if (cache->slots[i].valid && cache->slots[i].surf_id == surf_id) return (int)i;
    }
    return -1;
}

/* Picks the first empty slot, or else the least-recently-used slot for eviction. */
static inline uint32_t ninpia_vcn_zc_cache_pick_victim(const NinpiaVcnZcCache *cache) {
    const uint32_t cap = ninpia_vcn_zc_cache_cap(cache);
    uint32_t victim = 0u;
    uint64_t oldest = UINT64_MAX;
    for (uint32_t i = 0u; i < cap; i++) {
        if (!cache->slots[i].valid) return i;
        if (cache->slots[i].lru_tick < oldest) {
            oldest = cache->slots[i].lru_tick;
            victim = i;
        }
    }
    return victim;
}

typedef struct NinpiaVcnZcLayout {
    bool     eligible;
    uint32_t luma_off;
    uint32_t chroma_off;
    uint32_t pitch_bytes;
    uint32_t pitch_px;
    uint32_t surf_size;
    uint64_t map_size;
} NinpiaVcnZcLayout;

static inline bool ninpia_vcn_zc_mul_ovf(uint64_t a, uint64_t b, uint64_t *out) {
    if (a != 0u && b > UINT64_MAX / a) return true;
    *out = a * b;
    return false;
}

static inline bool ninpia_vcn_zc_add_ovf(uint64_t a, uint64_t b, uint64_t *out) {
    if (a > UINT64_MAX - b) return true;
    *out = a + b;
    return false;
}

/* Validate whether a locked 2-plane linear NV12/P010 IOSurface can be directly targeted
 * by VCN 4.0.2 hardware decode (write) or encode (read) via MMHUB BO_IMPORT_HOST.
 *
 * Verified live VCN 4.0.2 GFX11/Phoenix linear hardware invariants:
 *   - Host base pointer is 4 KiB page-aligned (for NINPIAN_SEL_BOIMPORTHOST)
 *   - Both planes share identical 256-byte-aligned row pitch (y_bpr == uv_bpr, bpr % 256 == 0)
 *   - Even width & height; physical luma plane MUST reserve at least align16(height) rows
 *     before uv_off (e.g., 1080p with ExtendedPixelsBottom=8 -> 1088 rows, or mod-16 heights
 *     like 4K 2160 / 1440p / 720p) and physical chroma plane MUST fit align16(height)/2 rows
 *     inside alloc_size so VCN macroblock writes never spill into chroma or past the BO.
 *     (Encoders additionally require height % 16 == 0 in ninpia_vcn_zc_begin so edge rows are
 *     explicitly replicated rather than reading caller padding.)
 *   - Plane byte offsets (y_off, uv_off) MUST be 256-byte aligned by default (RENCODE hardware
 *     asserts UVD_STATUS=0x46 on 32B-only offsets; Tier-0 static-DPB H.264/HEVC decoders allow
 *     32B offsets when allow_sub256_off=true, empirically verified 0-byte diff)
 *   - Total mapped size <= 256 MiB and strictly covers [0 .. uv_off + uv_bpr * (align16(h)/2))
 */
static inline NinpiaVcnZcLayout ninpia_vcn_zc_check_layout(uintptr_t base_addr,
                                                     size_t alloc_size,
                                                     uintptr_t y_addr,
                                                     size_t y_bpr,
                                                     size_t y_h,
                                                     uintptr_t uv_addr,
                                                     size_t uv_bpr,
                                                     size_t uv_h,
                                                     uint32_t width,
                                                     uint32_t height,
                                                     uint32_t bpp,
                                                     bool allow_zc,
                                                     bool allow_sub256_off) {
    NinpiaVcnZcLayout out;
    out.eligible    = false;
    out.luma_off    = 0u;
    out.chroma_off  = 0u;
    out.pitch_bytes = 0u;
    out.pitch_px    = 0u;
    out.surf_size   = 0u;
    out.map_size    = 0u;

    if (!allow_zc) return out;
    if (base_addr == 0u || (base_addr & 4095u) != 0u) return out;
    if (alloc_size == 0u || alloc_size > (size_t)NINPIA_VCN_ZC_MAX_MAP_SIZE) return out;
    if (bpp != 1u && bpp != 2u) return out;
    if (width < 64u || height < 64u || width > 8192u || height > 4320u) return out;
    if ((width & 1u) != 0u || (height & 1u) != 0u) return out;

    /* Pointers must lie strictly inside [base_addr, base_addr + alloc_size). */
    if (y_addr < base_addr || uv_addr <= y_addr) return out;
    const uint64_t y_off64  = (uint64_t)(y_addr - base_addr);
    const uint64_t uv_off64 = (uint64_t)(uv_addr - base_addr);
    if (y_off64 >= (uint64_t)alloc_size || uv_off64 >= (uint64_t)alloc_size) return out;
    const uint64_t off_mask = allow_sub256_off ? 31ull : 255ull;
    if ((y_off64 & off_mask) != 0u || (uv_off64 & off_mask) != 0u) return out;

    /* Pitch alignment & logical plane dimensions */
    const uint64_t min_row_bytes = (uint64_t)width * (uint64_t)bpp;
    if (y_bpr != uv_bpr || y_bpr < min_row_bytes || (y_bpr & 255u) != 0u) return out;
    if (y_bpr > (uint64_t)UINT32_MAX || (y_bpr % bpp) != 0u) return out;

    const uint64_t need_uv_h = (uint64_t)((height + 1u) >> 1);
    if (y_h < height || uv_h < need_uv_h) return out;

    /* Physical macroblock-aligned (16-row) plane non-overlap & allocation bounds (overflow-checked).
     * CoreVideo reports logical y_h (e.g. 1080) even when ExtendedPixelsBottom=8 reserves 1088 rows
     * before uv_off and 544 chroma rows before alloc_size, so validate physical offsets directly. */
    const uint64_t mb_h      = ((uint64_t)height + 15ull) & ~15ull;
    const uint64_t mb_uv_h   = mb_h >> 1;
    uint64_t y_bytes = 0u, uv_bytes = 0u, y_end = 0u, uv_end = 0u;
    if (ninpia_vcn_zc_mul_ovf((uint64_t)y_bpr, mb_h, &y_bytes) ||
        ninpia_vcn_zc_mul_ovf((uint64_t)uv_bpr, mb_uv_h, &uv_bytes) ||
        ninpia_vcn_zc_add_ovf(y_off64, y_bytes, &y_end) ||
        ninpia_vcn_zc_add_ovf(uv_off64, uv_bytes, &uv_end)) {
        return out;
    }
    if (y_end > uv_off64) return out;
    if (uv_end > (uint64_t)alloc_size) return out;
    if (uv_off64 > UINT32_MAX || alloc_size > UINT32_MAX) return out;

    const uint64_t map_sz = ((uint64_t)alloc_size + 4095ull) & ~4095ull;
    if (map_sz == 0u || map_sz > NINPIA_VCN_ZC_MAX_MAP_SIZE) return out;

    out.eligible    = true;
    out.luma_off    = (uint32_t)y_off64;
    out.chroma_off  = (uint32_t)uv_off64;
    out.pitch_bytes = (uint32_t)y_bpr;
    out.pitch_px    = (uint32_t)(y_bpr / bpp);
    out.surf_size   = (uint32_t)alloc_size;
    out.map_size    = map_sz;
    return out;
}

/* ---- VCN 4.0.2 Encoder RC/VBV Bitrate & Quality Policy (Phase 3C) ---- */
typedef struct NinpiaVcnRcPlan {
    uint32_t rc_method;     /* 0 = CQP (NONE), 4 = PEAK_CONSTRAINED_VBR */
    uint32_t target_bps;
    uint32_t peak_bps;
    uint32_t vbv_size;
    uint32_t avg_bits;
    uint32_t peak_bits;
    uint32_t max_au_size;
    uint32_t qp_min;
    uint32_t qp_max;
    uint32_t preset_mode;   /* 0 = SPEED, 1 = BALANCE, 2 = QUALITY */
} NinpiaVcnRcPlan;

static inline uint32_t ninpia_vcn_default_bitrate_for_res(uint32_t width, uint32_t height) {
    const uint64_t px = (uint64_t)width * (uint64_t)height;
    if (px <= 1280ULL * 720ULL)  return  6000000u; /* 720p:  6 Mbps */
    if (px <= 1920ULL * 1080ULL) return 12000000u; /* 1080p: 12 Mbps */
    if (px <= 2560ULL * 1440ULL) return 20000000u; /* 1440p: 20 Mbps */
    return 35000000u;                              /* 4K+:   35 Mbps */
}

/* Compute safe, overflow-free VCN 4.0.2 VBR/CQP RC & VBV parameters.
 * is_av1=true clamps VBR QP to [20..210] (AV1 1..255 scale); is_av1=false uses [12..48] (H264/HEVC). */
static inline NinpiaVcnRcPlan ninpia_vcn_compute_rc_plan(uint32_t width, uint32_t height,
                                                   uint32_t req_bitrate, uint32_t req_peak_bitrate,
                                                   uint32_t req_fps, bool real_time, bool is_av1) {
    NinpiaVcnRcPlan p;
    const uint32_t fps = (req_fps >= 1u && req_fps <= 240u) ? req_fps : 30u;
    const bool is_vbr = (req_bitrate > 0u);
    uint64_t tgt = is_vbr ? (uint64_t)req_bitrate : (uint64_t)ninpia_vcn_default_bitrate_for_res(width, height);
    if (tgt < 100000ULL)    tgt = 100000ULL;
    if (tgt > 200000000ULL) tgt = 200000000ULL;

    uint64_t peak = (req_peak_bitrate > 0u) ? (uint64_t)req_peak_bitrate : ((tgt * 3ULL) / 2ULL);
    if (peak < tgt)          peak = tgt;
    if (peak > 240000000ULL) peak = 240000000ULL;

    /* VBV buffer: 1.0s at peak bitrate (clamped to [0.5s target, 80 Mbits]) for clean VBR adherence */
    uint64_t vbv = peak;
    if (vbv < (tgt / 2ULL)) vbv = tgt / 2ULL;
    if (vbv > 80000000ULL)  vbv = 80000000ULL;

    uint64_t avg_b = tgt / (uint64_t)fps;
    uint64_t pk_b  = peak / (uint64_t)fps;
    if (avg_b < 1024ULL) avg_b = 1024ULL;
    if (pk_b < avg_b)    pk_b  = avg_b;

    /* Soft max AU size in VBR mode (2.5x peak frame budget, capped to 24 Mbits) prevents VBV blowup */
    uint64_t max_au = 0ULL;
    if (is_vbr) {
        max_au = (pk_b * 5ULL) / 2ULL;
        if (max_au > 24000000ULL) max_au = 24000000ULL;
    }

    p.rc_method   = is_vbr ? 4u : 0u; /* 4 = PEAK_CONSTRAINED_VBR, 0 = CQP (NONE) */
    p.target_bps  = (uint32_t)tgt;
    p.peak_bps    = (uint32_t)peak;
    p.vbv_size    = (uint32_t)vbv;
    p.avg_bits    = (uint32_t)avg_b;
    p.peak_bits   = (uint32_t)pk_b;
    p.max_au_size = (uint32_t)max_au;
    p.qp_min      = is_av1 ? (is_vbr ? 20u : 1u)   : (is_vbr ? 12u : 0u);
    p.qp_max      = is_av1 ? (is_vbr ? 210u : 255u) : (is_vbr ? 48u : 51u);
    p.preset_mode = real_time ? 0u : 1u; /* SPEED for real-time capture, BALANCE for offline NLE export */
    return p;
}

#ifdef __cplusplus
}
#endif

#endif /* NINPIA_VCN_ZC_POLICY_H */
