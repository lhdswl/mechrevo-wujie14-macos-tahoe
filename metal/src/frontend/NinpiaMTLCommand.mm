/*
 * NinpiaMTLCommand.mm — Command Queue, Command Buffer, and Compute / Render / Blit
 *                    Encoders for NinpiaMetal (GFX11.0.3 / Phoenix).
 *
 * ZERO Vulkan. ZERO NinpiaMTL. ZERO legacy_translator. ZERO legacy_llvm.
 * Direct PM4 emission -> NinpiaKMD.kext ('N48N') via ninpia_transport.
 */

#import "NinpiaMTLInternal.h"
#import <objc/message.h>
#include "ninpia_builtin_blit_metallibs.h"
#include "ninpia_htile_expand_metallib.h"
#include <ninpia_metal/ninpia_cb_coalesce_policy.h>
#include <ninpia_metal/ninpia_waitq_policy.h>

#include <errno.h>
#include <math.h>
#include <os/log.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <deque>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

static bool ninpia_is_windowserver() {
    static bool sIsWs = false;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *prog = getprogname();
        sIsWs = (prog != nullptr && strcmp(prog, "WindowServer") == 0);
    });
    return sIsWs;
}

struct NinpiaWsPendingSurf {
    uint32_t count = 0u;
    bool isDisplaySwapchain = false;
};

static pthread_mutex_t g_ws_surf_lock = PTHREAD_MUTEX_INITIALIZER;
static std::unordered_map<uint32_t, NinpiaWsPendingSurf> g_ws_pending_surf_counts;

static bool ninpia_ws_kernel_waits(ninpia_dev_t *dev) {
    if (!dev || !ninpia_is_windowserver()) return false;
    const char *envWait = getenv("NINPIA_WS_WAIT_COMPLETION");
    if (envWait && envWait[0] != '\0' && strcmp(envWait, "0") != 0) return false;
    static uint64_t sLastCheckNs = 0ull;
    static bool sCachedOn = false;
    const uint64_t nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    pthread_mutex_lock(&g_ws_surf_lock);
    if (sLastCheckNs != 0ull && (nowNs - sLastCheckNs) < 1000000000ull) {
        const bool cached = sCachedOn;
        pthread_mutex_unlock(&g_ws_surf_lock);
        return cached;
    }
    uint32_t st = NINPIA_SURF_MARK_DISABLED;
    const int rc = ninpia_surf_gpu_mark(dev, 0u, false, &st);
    const bool on = (rc == 0 && st == NINPIA_SURF_MARK_OK);
    sCachedOn = on;
    sLastCheckNs = nowNs ? nowNs : 1ull;
    pthread_mutex_unlock(&g_ws_surf_lock);
    return on;
}

static bool ninpia_ws_surf_mark_pending(ninpia_dev_t *dev, const std::vector<uint32_t> &sids) {
    if (!dev || sids.empty()) return false;
    bool allDisplaySwap = true;
    bool markedAny = false;
    pthread_mutex_lock(&g_ws_surf_lock);
    for (uint32_t sid : sids) {
        if (sid == 0u) continue;
        markedAny = true;
        NinpiaWsPendingSurf &entry = g_ws_pending_surf_counts[sid];
        if (entry.count == 0u) {
            uint32_t st = NINPIA_SURF_MARK_OK;
            const int rc = ninpia_surf_gpu_mark(dev, sid, true, &st);
            entry.isDisplaySwapchain = (rc == 0 && st == NINPIA_SURF_MARK_DISPLAY_SWAPCHAIN);
        }
        if (!entry.isDisplaySwapchain) {
            allDisplaySwap = false;
        }
        entry.count++;
    }
    pthread_mutex_unlock(&g_ws_surf_lock);
    return markedAny && allDisplaySwap;
}

static void ninpia_ws_surf_unmark_pending(ninpia_dev_t *dev, const std::vector<uint32_t> &sids) {
    if (!dev || sids.empty()) return;
    pthread_mutex_lock(&g_ws_surf_lock);
    for (uint32_t sid : sids) {
        if (sid == 0u) continue;
        auto it = g_ws_pending_surf_counts.find(sid);
        if (it == g_ws_pending_surf_counts.end()) continue;
        if (it->second.count <= 1u) {
            g_ws_pending_surf_counts.erase(it);
            (void)ninpia_surf_gpu_mark(dev, sid, false, nullptr);
        } else {
            it->second.count--;
        }
    }
    pthread_mutex_unlock(&g_ws_surf_lock);
}

constexpr uint32_t kRingBoBytes = 2u * 1024u * 1024u; /* 2 MiB persistent ring BO */
constexpr uint32_t kIbBoBytes   = 512u * 1024u;        /* 512 KiB persistent IB BO */
constexpr uint32_t kIbSlotDw    = 8192u;               /* 32 KiB per slot (16 slots/BO) */

inline uint32_t fui(float f) {
    uint32_t u = 0u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

/* IEEE-754 float32 -> binary16 (round-to-nearest-even). */
inline uint16_t float_to_f16(float f) {
    const uint32_t bits = fui(f);
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const uint32_t exp  = (bits >> 23) & 0xFFu;
    const uint32_t frac = bits & 0x007FFFFFu;

    if (exp == 0xFFu) {
        if (frac == 0u) {
            return static_cast<uint16_t>(sign | 0x7C00u); /* +/- Inf */
        }
        const uint32_t qnan = (frac >> 13) | 0x0200u;
        return static_cast<uint16_t>(sign | 0x7C00u | (qnan & 0x03FFu));
    }

    const int32_t unbiased = static_cast<int32_t>(exp) - 127;
    if (unbiased > 15) {
        return static_cast<uint16_t>(sign | 0x7C00u); /* overflow -> Inf */
    }
    if (unbiased < -24) {
        return static_cast<uint16_t>(sign); /* underflow -> +/- 0 */
    }
    if (unbiased < -14) {
        /* Subnormal fp16 */
        const uint32_t mant = 0x00800000u | frac;
        const uint32_t shift = static_cast<uint32_t>(-14 - unbiased) + 13u;
        uint32_t res = mant >> shift;
        const uint32_t rem = mant & ((1u << shift) - 1u);
        const uint32_t half = 1u << (shift - 1u);
        if (rem > half || (rem == half && (res & 1u) != 0u)) {
            res += 1u;
        }
        return static_cast<uint16_t>(sign | res);
    }

    uint32_t h_exp = static_cast<uint32_t>(unbiased + 15);
    uint32_t h_frac = frac >> 13;
    const uint32_t rem = frac & 0x1FFFu;
    if (rem > 0x1000u || (rem == 0x1000u && (h_frac & 1u) != 0u)) {
        h_frac += 1u;
        if (h_frac == 0x0400u) {
            h_frac = 0u;
            h_exp += 1u;
            if (h_exp >= 31u) {
                return static_cast<uint16_t>(sign | 0x7C00u);
            }
        }
    }
    return static_cast<uint16_t>(sign | (h_exp << 10) | (h_frac & 0x03FFu));
}

inline bool add_u64_checked(uint64_t a, uint64_t b, uint64_t *out) {
    if (b > UINT64_MAX - a) return false;
    *out = a + b;
    return true;
}

inline bool mul_u64_checked(uint64_t a, uint64_t b, uint64_t *out) {
    if (a != 0u && b > UINT64_MAX / a) return false;
    *out = a * b;
    return true;
}

inline uint64_t ninpia_monotonic_ns() {
    struct timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0ull;
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
           static_cast<uint64_t>(ts.tv_nsec);
}

inline double ninpia_monotonic_sec() {
    return static_cast<double>(ninpia_monotonic_ns()) * 1e-9;
}

inline bool map_primitive_type(MTLPrimitiveType mtlType,
                               uint32_t *outPrim,
                               uint32_t *outNumVerts) {
    switch (mtlType) {
    case MTLPrimitiveTypePoint:
        *outPrim = GFX11_PRIM_POINTLIST;
        if (outNumVerts) *outNumVerts = 1u;
        return true;
    case MTLPrimitiveTypeLine:
        *outPrim = GFX11_PRIM_LINELIST;
        if (outNumVerts) *outNumVerts = 2u;
        return true;
    case MTLPrimitiveTypeLineStrip:
        *outPrim = GFX11_PRIM_LINESTRIP;
        if (outNumVerts) *outNumVerts = 2u;
        return true;
    case MTLPrimitiveTypeTriangle:
        *outPrim = GFX11_PRIM_TRILIST;
        if (outNumVerts) *outNumVerts = 3u;
        return true;
    case MTLPrimitiveTypeTriangleStrip:
        *outPrim = GFX11_PRIM_TRISTRIP;
        if (outNumVerts) *outNumVerts = 3u;
        return true;
    default:
        return false;
    }
}

/* GFX11 GE Attribute Ring setup moved to pm4_emit_gfx11_attr_ring_eop() in gfx11_gfx.c
 * (with mandatory BOTTOM_OF_PIPE_TS EOP idle wait before writing 0x31110..0x3111C). */

int emit_custom_viewport(pm4_cmdbuf_t *cb, const MTLViewport &vp) {
    /* Allow negative width/height (e.g. OpenGL->Metal Y-flip: originY=y+h, height=-h)
     * and sanitize non-finite znear/zfar to Metal defaults [0, 1]. */
    if (!isfinite(vp.originX) || !isfinite(vp.originY) ||
        !isfinite(vp.width) || !isfinite(vp.height)) {
        return -EINVAL;
    }
    const double zn = isfinite(vp.znear) ? vp.znear : 0.0;
    const double zf = isfinite(vp.zfar) ? vp.zfar : 1.0;
    const float half_w = static_cast<float>(vp.width * 0.5);
    const float half_h = static_cast<float>(vp.height * 0.5);
    const float x_off  = static_cast<float>(vp.originX + vp.width * 0.5);
    const float y_off  = static_cast<float>(vp.originY + vp.height * 0.5);
    const float z_scale = static_cast<float>(zf - zn);
    const float z_off   = static_cast<float>(zn);
    const float z_min   = static_cast<float>(zn < zf ? zn : zf);
    const float z_max   = static_cast<float>(zn > zf ? zn : zf);

    /* Metal NDC y=+1 is top (originY), y=-1 is bottom (originY + height) -> flip_y = true. */
    const uint32_t vport[6] = {
        fui(half_w),
        fui(x_off),
        fui(-half_h),
        fui(y_off),
        fui(z_scale),
        fui(z_off),
    };
    const uint32_t zrange[2] = { fui(z_min), fui(z_max) };
    int rc = pm4_emit_set_context_reg(cb, GFX11_REG_PA_CL_VPORT_XSCALE, vport, 6u);
    if (rc == 0) {
        rc = pm4_emit_set_context_reg(cb, GFX11_REG_PA_SC_VPORT_ZMIN_0, zrange, 2u);
    }
    return rc;
}

int emit_custom_scissor(pm4_cmdbuf_t *cb, const MTLScissorRect &sc,
                        uint32_t rt_w, uint32_t rt_h) {
    const uint32_t tl_x = (sc.x < rt_w) ? static_cast<uint32_t>(sc.x) : rt_w;
    const uint32_t tl_y = (sc.y < rt_h) ? static_cast<uint32_t>(sc.y) : rt_h;
    const uint32_t rem_w = rt_w - tl_x;
    const uint32_t rem_h = rt_h - tl_y;
    const uint32_t br_x = (sc.width >= rem_w) ? rt_w : (tl_x + static_cast<uint32_t>(sc.width));
    const uint32_t br_y = (sc.height >= rem_h) ? rt_h : (tl_y + static_cast<uint32_t>(sc.height));
    const uint32_t regs[2] = {
        GFX11_SCISSOR_WINDOW_OFFSET_DISABLE |
            GFX11_SCISSOR_TL_X(tl_x) |
            GFX11_SCISSOR_TL_Y(tl_y),
        GFX11_SCISSOR_BR_X(br_x) |
            GFX11_SCISSOR_BR_Y(br_y),
    };
    return pm4_emit_set_context_reg(cb, GFX11_REG_PA_SC_VPORT_SCISSOR_0_TL, regs, 2u);
}

int emit_raster_mode_cntl(pm4_cmdbuf_t *cb, MTLCullMode cull, MTLWinding winding,
                          MTLTriangleFillMode fillMode, bool depthBiasEnable) {
    uint32_t val = GFX11_SU_SC_PROVOKING_VTX_LAST;
    if (cull == MTLCullModeFront) {
        val |= GFX11_SU_SC_CULL_FRONT;
    } else if (cull == MTLCullModeBack) {
        val |= GFX11_SU_SC_CULL_BACK;
    }
    if (winding == MTLWindingClockwise) {
        val |= GFX11_SU_SC_FACE_CW;
    }
    if (fillMode == MTLTriangleFillModeLines) {
        val |= GFX11_SU_SC_POLY_MODE(1u) |
               GFX11_SU_SC_POLYMODE_FRONT_PTYPE(GFX11_POLYMODE_PTYPE_LINES) |
               GFX11_SU_SC_POLYMODE_BACK_PTYPE(GFX11_POLYMODE_PTYPE_LINES);
    }
    if (depthBiasEnable) {
        val |= GFX11_SU_SC_POLY_OFFSET_FRONT_ENABLE |
               GFX11_SU_SC_POLY_OFFSET_BACK_ENABLE;
    }
    return pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SU_SC_MODE_CNTL, val);
}

int emit_depth_bias(pm4_cmdbuf_t *cb, float depthBias, float slopeScale, float clampVal,
                    NinpiaMTLTexture *dTex) {
    /* Mesa radv_cmd_buffer.c:4290-4320 */
    uint32_t dbFmtCntl = 0u;
    if (dTex) {
        if (dTex->_pixelFormat == MTLPixelFormatDepth16Unorm) {
            dbFmtCntl = GFX11_POLY_OFFSET_DB_NEG_NUM_BITS(static_cast<uint32_t>(-16));
        } else {
            dbFmtCntl = GFX11_POLY_OFFSET_DB_NEG_NUM_BITS(static_cast<uint32_t>(-23)) |
                        GFX11_POLY_OFFSET_DB_IS_FLOAT_FMT;
        }
    }
    const uint32_t slopeBits = fui(slopeScale * 16.0f);
    const uint32_t biasBits = fui(depthBias);
    const uint32_t clampBits = fui(clampVal);
    const uint32_t poly5[5] = { clampBits, slopeBits, biasBits, slopeBits, biasBits };
    int rc = pm4_emit_set_context_reg(cb, GFX11_REG_PA_SU_POLY_OFFSET_CLAMP, poly5, 5u);
    if (rc != 0) return rc;
    return pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SU_POLY_OFFSET_DB_FMT_CNTL, dbFmtCntl);
}

struct NinpiaSamplerLodClamp {
    BOOL has;
    float minLod;
    float maxLod;
};

static inline uint32_t ninpia_encode_lod_u4_8_cmd(float v) {
    if (!(v > 0.0f)) return 0u;
    if (v >= 15.0f) return 15u * 256u;
    return static_cast<uint32_t>(v * 256.0f + 0.5f);
}

static inline void ninpia_mask32_set(uint32_t &m, uint32_t idx, bool present) {
    const uint32_t bit = 1u << idx;
    if (present) m |= bit; else m &= ~bit;
}

static inline void ninpia_mask16_set(uint16_t &m, uint32_t idx, bool present) {
    const uint16_t bit = static_cast<uint16_t>(1u << idx);
    if (present) m |= bit; else m &= static_cast<uint16_t>(~bit);
}

static inline void ninpia_texmask128_set(uint64_t m[2], uint32_t idx, bool present) {
    const uint64_t bit = 1ull << (idx & 63u);
    if (present) m[idx >> 6] |= bit; else m[idx >> 6] &= ~bit;
}

static inline bool ninpia_texmask128_any(const uint64_t m[2]) {
    return (m[0] | m[1]) != 0ull;
}

static inline uint8_t ninpia_mtl_swizzle_to_sq_sel(MTLTextureSwizzle s, uint8_t defSel) {
    switch (s) {
    case MTLTextureSwizzleZero:  return GFX11_SQ_SEL_0;
    case MTLTextureSwizzleOne:   return GFX11_SQ_SEL_1;
    case MTLTextureSwizzleRed:   return GFX11_SQ_SEL_X;
    case MTLTextureSwizzleGreen: return GFX11_SQ_SEL_Y;
    case MTLTextureSwizzleBlue:  return GFX11_SQ_SEL_Z;
    case MTLTextureSwizzleAlpha: return GFX11_SQ_SEL_W;
    default:                     return defSel;
    }
}

static inline uint32_t ninpia_float_to_uf11(float v) {
    if (!(v > 0.0f)) return 0u;
    const uint32_t f = fui(v);
    const uint32_t exp = (f >> 23) & 0xFFu;
    const uint32_t mant = f & 0x7FFFFFu;
    if (exp == 0xFFu) return mant ? 0x7FFu : 0x7C0u;
    const int32_t e = static_cast<int32_t>(exp) - 127 + 15;
    if (e >= 31) return 0x7BFu;
    if (e <= 0) {
        if (e < -6) return 0u;
        const uint32_t m = (0x800000u | mant) >> static_cast<uint32_t>(18 - e);
        return m & 0x3Fu;
    }
    return (static_cast<uint32_t>(e) << 6) | (mant >> 17);
}

static inline uint32_t ninpia_float_to_uf10(float v) {
    if (!(v > 0.0f)) return 0u;
    const uint32_t f = fui(v);
    const uint32_t exp = (f >> 23) & 0xFFu;
    const uint32_t mant = f & 0x7FFFFFu;
    if (exp == 0xFFu) return mant ? 0x3FFu : 0x3E0u;
    const int32_t e = static_cast<int32_t>(exp) - 127 + 15;
    if (e >= 31) return 0x3DFu;
    if (e <= 0) {
        if (e < -5) return 0u;
        const uint32_t m = (0x800000u | mant) >> static_cast<uint32_t>(19 - e);
        return m & 0x1Fu;
    }
    return (static_cast<uint32_t>(e) << 5) | (mant >> 18);
}

static inline uint32_t ninpia_pack_r11g11b10f(double r, double g, double b) {
    return ninpia_float_to_uf11(static_cast<float>(r)) |
           (ninpia_float_to_uf11(static_cast<float>(g)) << 11) |
           (ninpia_float_to_uf10(static_cast<float>(b)) << 22);
}

/* Scoped execution context borrowing one slot from the device's 8-slot
 * in-flight submission ring. MUST ONLY be constructed, used, and destroyed
 * while holding mtlDev->_gpuSubmitLock. */
struct NinpiaDebugCfg {
    int multi_ib = 1;
    int no_pws_flush = 1; /* v39: default non-PWS per-process EOP memory fence (avoids global PWS counter/GFXOFF stalls) */
    int dump_ib_on_hang = 1; /* 0=off, 1=zero-copy metadata ring (copies IB dwords only on hang), 2=deep-copy every submit */
    int rp_coalesce = 1; /* M13C (v52): coalesce consecutive NinpiaRenderBatches into a shared open GFX IB */
    int draw_dedup = 1; /* M13D (v53): deduplicate VGT_MULTI_PRIM_IB_RESET_INDX/PRIM_TYPE/INDEX_TYPE/NUM_INSTANCES */
    int blit_coalesce = 1; /* M13D (v53): coalesce consecutive NinpiaBlitBatches + dedup blit compute state */
    int hot_gl2 = 0; /* Full GL2 writeback/invalidate by default (opt-in: NINPIA_HOT_GL2=1); prevents 16px dirty-GL2 stripes in WindowServer & WallpaperImageExtension while scoring 35,227 GB7 Metal */
};

static const NinpiaDebugCfg &ninpia_debug_cfg(void) {
    static NinpiaDebugCfg s_cfg{};
    static std::atomic<int> s_init{0};
    if (s_init.load(std::memory_order_acquire) == 2) {
        return s_cfg;
    }
    int expected = 0;
    if (s_init.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
        NinpiaDebugCfg c{};
        /* Default hot_gl2 = 0 globally across all processes (WindowServer, WallpaperImageExtension,
         * WebKit.GPU, CoreImage, apps) so 2560x1440 / 10-bit IOSurfaces never expose un-flushed
         * GL2 lines; explicit metal-debug.cfg or NINPIA_HOT_GL2=1 still overrides for A/B. */
        /* Optional runtime hot-bisect config file (read once per process, zero per-frame I/O). */
        if (FILE *fp = fopen("/Users/Shared/ninpia/metal-debug.cfg", "r")) {
            char line[256];
            while (fgets(line, sizeof(line), fp)) {
                char *p = line;
                while (*p == ' ' || *p == '\t') ++p;
                if (*p == '\0' || *p == '#' || *p == '\n' || *p == '\r') continue;
                char *eq = strchr(p, '=');
                if (!eq) continue;
                *eq = '\0';
                const int val = atoi(eq + 1);
                if (strcmp(p, "multi_ib") == 0) {
                    c.multi_ib = (val != 0) ? 1 : 0;
                } else if (strcmp(p, "no_pws_flush") == 0) {
                    c.no_pws_flush = (val != 0) ? 1 : 0;
                } else if (strcmp(p, "dump_ib_on_hang") == 0) {
                    c.dump_ib_on_hang = (val < 0) ? 0 : (val > 2 ? 2 : val);
                } else if (strcmp(p, "rp_coalesce") == 0) {
                    c.rp_coalesce = (val != 0) ? 1 : 0;
                } else if (strcmp(p, "draw_dedup") == 0) {
                    c.draw_dedup = (val != 0) ? 1 : 0;
                } else if (strcmp(p, "blit_coalesce") == 0) {
                    c.blit_coalesce = (val != 0) ? 1 : 0;
                } else if (strcmp(p, "hot_gl2") == 0) {
                    c.hot_gl2 = (val != 0) ? 1 : 0;
                }
            }
            fclose(fp);
        }
        /* Environment variables always override config file for per-process A/B testing. */
        if (const char *e = getenv("NINPIA_MULTI_IB_BATCH")) {
            c.multi_ib = (strcmp(e, "0") == 0) ? 0 : 1;
        }
        if (const char *e = getenv("NINPIA_GFX_FLUSH_NO_PWS")) {
            c.no_pws_flush = (strcmp(e, "0") != 0 && e[0] != '\0') ? 1 : 0;
        }
        if (const char *e = getenv("NINPIA_HANG_DUMP_IB")) {
            const int v = atoi(e);
            c.dump_ib_on_hang = (v < 0) ? 0 : (v > 2 ? 2 : v);
        }
        if (const char *e = getenv("NINPIA_RP_COALESCE")) {
            c.rp_coalesce = (strcmp(e, "0") == 0) ? 0 : 1;
        }
        if (const char *e = getenv("NINPIA_NO_RP_COALESCE")) {
            if (strcmp(e, "0") != 0 && e[0] != '\0') {
                c.rp_coalesce = 0;
            }
        }
        if (const char *e = getenv("NINPIA_DRAW_DEDUP")) {
            c.draw_dedup = (strcmp(e, "0") == 0) ? 0 : 1;
        }
        if (const char *e = getenv("NINPIA_NO_DRAW_DEDUP")) {
            if (strcmp(e, "0") != 0 && e[0] != '\0') {
                c.draw_dedup = 0;
            }
        }
        if (const char *e = getenv("NINPIA_BLIT_COALESCE")) {
            c.blit_coalesce = (strcmp(e, "0") == 0) ? 0 : 1;
        }
        if (const char *e = getenv("NINPIA_NO_BLIT_COALESCE")) {
            if (strcmp(e, "0") != 0 && e[0] != '\0') {
                c.blit_coalesce = 0;
            }
        }
        if (const char *e = getenv("NINPIA_HOT_GL2")) {
            c.hot_gl2 = (strcmp(e, "0") == 0) ? 0 : 1;
        }
        if (const char *e = getenv("NINPIA_NO_HOT_GL2")) {
            if (strcmp(e, "0") != 0 && e[0] != '\0') {
                c.hot_gl2 = 0;
            }
        }
        s_cfg = c;
        s_init.store(2, std::memory_order_release);
    } else {
        while (s_init.load(std::memory_order_acquire) != 2) {
            sched_yield();
        }
    }
    return s_cfg;
}

static inline bool ninpia_multi_ib_batch_enabled(void) {
    return ninpia_debug_cfg().multi_ib != 0;
}

static inline bool ninpia_no_pws_flush_enabled(void) {
    return ninpia_debug_cfg().no_pws_flush != 0;
}

static inline bool ninpia_rp_coalesce_enabled(void) {
    return ninpia_debug_cfg().rp_coalesce != 0;
}

static inline bool ninpia_draw_dedup_enabled(void) {
    return ninpia_debug_cfg().draw_dedup != 0;
}

static inline bool ninpia_blit_coalesce_enabled(void) {
    return ninpia_debug_cfg().blit_coalesce != 0;
}

static inline bool ninpia_hot_gl2_enabled(void) {
    return ninpia_debug_cfg().hot_gl2 != 0;
}

static inline bool ninpia_force_leading_acquire_enabled(void) {
    static const bool sForce = []() {
        const char *e = getenv("NINPIA_FORCE_LEADING_ACQUIRE");
        return (e && e[0] == '1' && e[1] == '\0');
    }();
    return sForce;
}

/* v61: Zero-snprintf compact render IB tag metadata (formatted lazily ONLY on GPU hang dump). */
struct NinpiaRenderTagMeta {
    uint16_t rt_w = 0u;
    uint16_t rt_h = 0u;
    uint16_t rt0_fmt = 0u;
    uint16_t pass_count = 0u;
    uint32_t draw_count = 0u;
    uint8_t num_mrts = 0u;
    uint8_t samples = 0u;
    uint8_t rt0_ios = 0u;
    uint8_t valid = 0u;
};

struct NinpiaTrackedIb {
    uint64_t va = 0ull;
    uint32_t len_dw = 0u;
    uint32_t ip_type = 0u;
    const uint32_t *cpu_ptr = nullptr;
    char tag[256]{};
    NinpiaRenderTagMeta rmeta{};
};

struct NinpiaHistIb {
    uint64_t va = 0ull;
    uint32_t len_dw = 0u;
    uint32_t ip_type = 0u;
    const uint32_t *live_cpu_ptr = nullptr; /* pinned in-flight IB BO pointer (valid until seq retires) */
    char tag[256]{};
    NinpiaRenderTagMeta rmeta{};
    std::vector<uint32_t> dwords;
};

static inline const char *ninpia_format_hist_ib_tag(const NinpiaHistIb &hi, char *buf, size_t cap) {
    if (hi.tag[0] != '\0') {
        return hi.tag;
    }
    if (hi.rmeta.valid && buf && cap > 0u) {
        snprintf(buf, cap,
                 "render[rps=%u draws=%u] %ux%u fmt=%u ios=%u mrt=%u samp=%u",
                 static_cast<unsigned>(hi.rmeta.pass_count),
                 static_cast<unsigned>(hi.rmeta.draw_count),
                 static_cast<unsigned>(hi.rmeta.rt_w),
                 static_cast<unsigned>(hi.rmeta.rt_h),
                 static_cast<unsigned>(hi.rmeta.rt0_fmt),
                 static_cast<unsigned>(hi.rmeta.rt0_ios),
                 static_cast<unsigned>(hi.rmeta.num_mrts),
                 static_cast<unsigned>(hi.rmeta.samples));
        return buf;
    }
    return "-";
}

struct NinpiaHistSubmit {
    const void *mtl_dev = nullptr;
    uint64_t seq = 0ull;
    uint64_t ring_va = 0ull;
    uint64_t ring_sz = 0ull;
    uint64_t ib_bo_va = 0ull;
    uint64_t ib_bo_sz = 0ull;
    uint32_t slot_idx = 0u;
    uint32_t ip_type = 0u;
    uint32_t ib_count = 0u;
    bool dumped = false;
    NinpiaHistIb ibs[NINPIAN_MAX_IBS];
};

static constexpr uint32_t kNinpiaHangHistCap = 16u;
static pthread_mutex_t g_hangHistLock = PTHREAD_MUTEX_INITIALIZER;
static NinpiaHistSubmit g_hangHist[kNinpiaHangHistCap];
static uint32_t g_hangHistHead = 0u;

static void ninpia_record_submit_history(NinpiaMTLDevice *mtlDev,
                                      uint64_t seq,
                                      uint32_t ip_type,
                                      uint32_t slot_idx,
                                      const ninpia_bo_t *ring_bo,
                                      const ninpia_bo_t *ib_bo,
                                      const NinpiaTrackedIb *ibs,
                                      uint32_t count) {
    const int dump_mode = ninpia_debug_cfg().dump_ib_on_hang;
    if (dump_mode <= 0 || !mtlDev || seq == 0u || !ibs || count == 0u) {
        return;
    }
    const bool deep_copy = (dump_mode >= 2);
    const uint32_t n = (count < NINPIAN_MAX_IBS) ? count : NINPIAN_MAX_IBS;
    pthread_mutex_lock(&g_hangHistLock);
    NinpiaHistSubmit &dst = g_hangHist[g_hangHistHead % kNinpiaHangHistCap];
    g_hangHistHead++;
    dst.mtl_dev = (__bridge const void *)mtlDev;
    dst.seq = seq;
    dst.ring_va = ring_bo ? ring_bo->gpu_va : 0ull;
    dst.ring_sz = ring_bo ? ring_bo->size : 0ull;
    dst.ib_bo_va = ib_bo ? ib_bo->gpu_va : 0ull;
    dst.ib_bo_sz = ib_bo ? ib_bo->size : 0ull;
    dst.slot_idx = slot_idx;
    dst.ip_type = ip_type;
    dst.ib_count = n;
    dst.dumped = false;
    for (uint32_t i = 0u; i < n; ++i) {
        NinpiaHistIb &hi = dst.ibs[i];
        hi.va = ibs[i].va;
        hi.len_dw = ibs[i].len_dw;
        hi.ip_type = ibs[i].ip_type;
        hi.live_cpu_ptr = ibs[i].cpu_ptr;
        if (ibs[i].tag[0]) {
            const size_t tlen = strnlen(ibs[i].tag, sizeof(hi.tag) - 1u);
            memcpy(hi.tag, ibs[i].tag, tlen);
            hi.tag[tlen] = '\0';
        } else {
            hi.tag[0] = '\0';
        }
        hi.rmeta = ibs[i].rmeta;
        if (deep_copy && ibs[i].cpu_ptr && ibs[i].len_dw > 0u) {
            const uint32_t cap = (ibs[i].len_dw <= 8192u) ? ibs[i].len_dw : 8192u;
            hi.dwords.assign(ibs[i].cpu_ptr, ibs[i].cpu_ptr + cap);
        } else if (!hi.dwords.empty()) {
            hi.dwords.clear();
        }
    }
    pthread_mutex_unlock(&g_hangHistLock);
}

static void ninpia_dump_hist_submit_to_stream(FILE *fp,
                                           uint32_t rank,
                                           const NinpiaHistSubmit &sub,
                                           bool full_dwords) {
    if (!fp) return;
    fprintf(fp,
            "  SUB[%u]: seq=%llu ip=%u slot=%u n_ibs=%u ring=0x%llx+%llu ib_bo=0x%llx+%llu\n",
            rank,
            static_cast<unsigned long long>(sub.seq),
            sub.ip_type,
            sub.slot_idx,
            sub.ib_count,
            static_cast<unsigned long long>(sub.ring_va),
            static_cast<unsigned long long>(sub.ring_sz),
            static_cast<unsigned long long>(sub.ib_bo_va),
            static_cast<unsigned long long>(sub.ib_bo_sz));
    for (uint32_t i = 0u; i < sub.ib_count; ++i) {
        const NinpiaHistIb &hi = sub.ibs[i];
        char tagBuf[160];
        const char *tagStr = ninpia_format_hist_ib_tag(hi, tagBuf, sizeof(tagBuf));
        fprintf(fp, "    IB[%u]: va=0x%llx dw=%u ip=%u tag=[%s]\n",
                i,
                static_cast<unsigned long long>(hi.va),
                hi.len_dw,
                hi.ip_type,
                tagStr);
        const uint32_t ndw = static_cast<uint32_t>(hi.dwords.size());
        if (ndw == 0u) continue;
        const uint32_t start = full_dwords ? 0u : ((ndw > 32u) ? (ndw - 32u) : 0u);
        for (uint32_t d = start; d < ndw; d += 16u) {
            fprintf(fp, "      +%04u:", d);
            for (uint32_t j = 0u; j < 16u && (d + j) < ndw; ++j) {
                fprintf(fp, " %08x", hi.dwords[d + j]);
            }
            fprintf(fp, "\n");
        }
    }
    fflush(fp);
}

static void ninpia_dump_hang_history(NinpiaMTLDevice *mtlDev,
                                  uint64_t wait_seq,
                                  uint64_t retired_seq,
                                  int wait_rc,
                                  const char *where) {
    if (!ninpia_debug_cfg().dump_ib_on_hang || !mtlDev) {
        return;
    }
    static std::atomic<uint32_t> s_total_dumped_subs{0u};
    if (s_total_dumped_subs.load(std::memory_order_relaxed) >= 6u) {
        return;
    }

    std::vector<NinpiaHistSubmit> to_dump;
    uint64_t prev_seq = 0ull;
    char prev_tag[256]{};
    uint32_t unretired_total = 0u;

    pthread_mutex_lock(&g_hangHistLock);
    std::vector<uint32_t> cand_idx;
    for (uint32_t i = 0u; i < kNinpiaHangHistCap; ++i) {
        const NinpiaHistSubmit &r = g_hangHist[i];
        if (r.mtl_dev != (__bridge const void *)mtlDev || r.seq == 0u) continue;
        if (r.seq <= retired_seq) {
            if (r.seq > prev_seq) {
                prev_seq = r.seq;
                char tagBuf[160];
                const char *ts = (r.ib_count > 0u) ? ninpia_format_hist_ib_tag(r.ibs[0], tagBuf, sizeof(tagBuf)) : "-";
                snprintf(prev_tag, sizeof(prev_tag), "%s", ts);
            }
        } else {
            unretired_total++;
            if (!r.dumped) {
                cand_idx.push_back(i);
            }
        }
    }
    std::sort(cand_idx.begin(), cand_idx.end(), [](uint32_t a, uint32_t b) {
        return g_hangHist[a].seq < g_hangHist[b].seq;
    });
    const size_t take = (cand_idx.size() < 2u) ? cand_idx.size() : 2u;
    for (size_t k = 0u; k < take; ++k) {
        NinpiaHistSubmit &r = g_hangHist[cand_idx[k]];
        r.dumped = true;
        NinpiaHistSubmit snap = r;
        /* Zero-copy mode (dump_ib_on_hang=1): materialize IB dwords on demand from the pinned
         * in-flight IB BO only when a 3.5s hang actually fires (zero hot-path memcpy overhead).
         * Verify the slot still owns this exact ib_bo VA before dereferencing live_cpu_ptr. */
        const ninpia_bo_t *slot_ib = (snap.slot_idx < kNinpiaSubmitRingSlots)
                                      ? mtlDev->_submitSlots[snap.slot_idx].ib_bo
                                      : nullptr;
        const bool ib_bo_live = (slot_ib != nullptr &&
                                 slot_ib->gpu_va == snap.ib_bo_va &&
                                 slot_ib->cpu_ptr != nullptr);
        for (uint32_t i = 0u; i < snap.ib_count; ++i) {
            NinpiaHistIb &hi = snap.ibs[i];
            if (hi.dwords.empty() && ib_bo_live && hi.live_cpu_ptr && hi.len_dw > 0u) {
                const uint32_t cap = (hi.len_dw <= 8192u) ? hi.len_dw : 8192u;
                hi.dwords.assign(hi.live_cpu_ptr, hi.live_cpu_ptr + cap);
            }
        }
        to_dump.push_back(std::move(snap));
    }
    pthread_mutex_unlock(&g_hangHistLock);

    if (to_dump.empty()) {
        return;
    }
    if (s_total_dumped_subs.fetch_add(static_cast<uint32_t>(to_dump.size()),
                                      std::memory_order_relaxed) >= 6u) {
        return;
    }

    const NinpiaDebugCfg &cfg = ninpia_debug_cfg();
    const char *proc = getprogname() ? getprogname() : "?";
    const int pid = static_cast<int>(getpid());

    auto write_file = [&](const char *path) {
        if (!path || !path[0]) return;
        if (FILE *fp = fopen(path, "a")) {
            struct timespec ts{};
            clock_gettime(CLOCK_REALTIME, &ts);
            fprintf(fp,
                    "\n=== NINPIA_HANG_V40 ts=%lld.%03ld pid=%d proc=%s where=%s wait_seq=%llu retired=%llu rc=%d multi_ib=%d no_pws=%d prev_seq=%llu prev_tag=[%s] unretired=%u ===\n",
                    static_cast<long long>(ts.tv_sec),
                    ts.tv_nsec / 1000000L,
                    pid, proc, where ? where : "?",
                    static_cast<unsigned long long>(wait_seq),
                    static_cast<unsigned long long>(retired_seq),
                    wait_rc, cfg.multi_ib, cfg.no_pws_flush,
                    static_cast<unsigned long long>(prev_seq),
                    prev_tag[0] ? prev_tag : "-",
                    unretired_total);
            for (size_t k = 0u; k < to_dump.size(); ++k) {
                ninpia_dump_hist_submit_to_stream(fp, static_cast<uint32_t>(k), to_dump[k], (k == 0u));
            }
            fclose(fp);
        }
    };
    if (mtlDev->_cacheDir && mtlDev->_cacheDir.length > 0u) {
        NSString *p = [mtlDev->_cacheDir stringByAppendingPathComponent:@"hang-ib-dump.log"];
        write_file([p UTF8String]);
    }
    if (geteuid() == 0) {
        write_file("/Users/Shared/ninpia/hang-ib-dump.log");
    }

    /* Sandbox-proof unified log blackbox (WindowServer.sb blocks filesystem writes outside its container). */
    os_log_error(OS_LOG_DEFAULT,
                 "NINPIA_HANG_V40 pid=%d proc=%{public}s where=%{public}s wait_seq=%llu retired=%llu rc=%d multi_ib=%d no_pws=%d prev_seq=%llu prev_tag=[%{public}s] unretired=%u",
                 pid, proc, where ? where : "?",
                 static_cast<unsigned long long>(wait_seq),
                 static_cast<unsigned long long>(retired_seq),
                 wait_rc, cfg.multi_ib, cfg.no_pws_flush,
                 static_cast<unsigned long long>(prev_seq),
                 prev_tag[0] ? prev_tag : "-",
                 unretired_total);

    uint32_t log_lines = 0u;
    for (size_t k = 0u; k < to_dump.size(); ++k) {
        const NinpiaHistSubmit &sub = to_dump[k];
        const bool full_dwords = (k == 0u);
        os_log_error(OS_LOG_DEFAULT,
                     "NINPIA_HANG_V40_SUB[%u] seq=%llu ip=%u slot=%u n_ibs=%u ring=0x%llx+%llu ib_bo=0x%llx+%llu",
                     static_cast<uint32_t>(k),
                     static_cast<unsigned long long>(sub.seq),
                     sub.ip_type, sub.slot_idx, sub.ib_count,
                     static_cast<unsigned long long>(sub.ring_va),
                     static_cast<unsigned long long>(sub.ring_sz),
                     static_cast<unsigned long long>(sub.ib_bo_va),
                     static_cast<unsigned long long>(sub.ib_bo_sz));
        for (uint32_t i = 0u; i < sub.ib_count; ++i) {
            const NinpiaHistIb &hi = sub.ibs[i];
            char tagBuf[160];
            const char *tagStr = ninpia_format_hist_ib_tag(hi, tagBuf, sizeof(tagBuf));
            os_log_error(OS_LOG_DEFAULT,
                         "NINPIA_HANG_V40_IB[%u.%u] seq=%llu va=0x%llx dw=%u ip=%u tag=[%{public}s]",
                         static_cast<uint32_t>(k), i,
                         static_cast<unsigned long long>(sub.seq),
                         static_cast<unsigned long long>(hi.va),
                         hi.len_dw, hi.ip_type,
                         tagStr);
            const uint32_t ndw = static_cast<uint32_t>(hi.dwords.size());
            if (ndw == 0u) continue;
            const uint32_t max_emit = full_dwords ? ((ndw <= 4096u) ? ndw : 4096u) : ndw;
            const uint32_t start = full_dwords ? 0u : ((max_emit > 16u) ? (max_emit - 16u) : 0u);
            for (uint32_t d = start; d < max_emit; d += 16u) {
                char line[256];
                int pos = snprintf(line, sizeof(line),
                                   "NINPIA_HANG_V40_DW[%u.%u] s=%llu +%04u:",
                                   static_cast<uint32_t>(k), i,
                                   static_cast<unsigned long long>(sub.seq), d);
                for (uint32_t j = 0u;
                     j < 16u && (d + j) < max_emit && pos > 0 && static_cast<size_t>(pos) < sizeof(line) - 10u;
                     ++j) {
                    pos += snprintf(line + pos, sizeof(line) - static_cast<size_t>(pos),
                                    " %08x", hi.dwords[d + j]);
                }
                os_log_error(OS_LOG_DEFAULT, "%{public}s", line);
                if ((++log_lines & 7u) == 0u) {
                    usleep(250);
                }
            }
        }
    }
    os_log_error(OS_LOG_DEFAULT,
                 "NINPIA_HANG_V40_DONE pid=%d proc=%{public}s first_seq=%llu lines=%u",
                 pid, proc,
                 static_cast<unsigned long long>(to_dump[0].seq),
                 log_lines);
}

static int ninpia_wait_seq_blackbox(NinpiaMTLDevice *mtlDev,
                                 ninpia_dev_t *dev,
                                 uint64_t seq,
                                 uint64_t total_ns,
                                 uint64_t *retired_out,
                                 const char *where) {
    uint64_t retired = 0ull;
    const uint64_t early_ns = 3500000000ull; /* 3.5s early snapshot before user force-reboots */
    const uint64_t first_ns = (total_ns > early_ns) ? early_ns : total_ns;
    int wrc = ninpia_wait_seq(dev, seq, first_ns, &retired);
    if (wrc != 0) {
        ninpia_dump_hang_history(mtlDev, seq, retired, wrc, where);
        if (total_ns > first_ns) {
            wrc = ninpia_wait_seq(dev, seq, total_ns - first_ns, &retired);
            if (wrc != 0) {
                ninpia_dump_hang_history(mtlDev, seq, retired, wrc, where);
            }
        }
    }
    if (retired_out) {
        *retired_out = retired;
    }
    return wrc;
}

struct NinpiaExecCtx {
    NinpiaMTLDevice *mtlDev = nullptr;
    ninpia_dev_t *dev = nullptr;
    ninpia_submit_slot_t *slot = nullptr;
    uint32_t slot_idx = 0u;
    ninpia_bo_t *ring_bo = nullptr;
    ninpia_bo_t *ib_bo = nullptr;
    bool ring_borrowed = false;
    bool ib_borrowed = false;
    std::vector<ninpia_bo_t *> extra_bos;
    ninpia_ring_alloc_t ring{};
    uint32_t ib_slot = 0u;
    uint32_t max_ib_slots = 0u;
    uint64_t open_ib_mask = 0ull;
    uint64_t queued_ib_mask = 0ull;
    uint64_t inflight_ib_mask = 0ull;
    uint64_t last_seq = 0u;
    ninpia_ib_t queued_ibs[NINPIAN_MAX_IBS]{};
    NinpiaTrackedIb queued_meta[NINPIAN_MAX_IBS]{};
    NinpiaTrackedIb submitted_meta[NINPIAN_MAX_IBS]{};
    uint32_t queued_ib_count = 0u;
    uint32_t submitted_ib_count = 0u;
    uint32_t queued_ip_type = 0u;
    uint32_t max_queued_ibs = 1u;
    uint32_t mem_fence_seq = 0u;
    uint64_t ib_begin_gen = 0ull;
    char cur_ib_tag[256]{};
    NinpiaRenderTagMeta cur_ib_meta{};
    /* v69: Strong refs keeping recycled Private DCC textures alive until GPU fence retires. */
    NSMutableArray<NinpiaMTLTexture *> *dcc_clear_keep = nil;
    NSUInteger dcc_clear_open_start = 0u;
    bool draining_dcc = false;

    bool has_pending_work() const {
        return queued_ib_count > 0u || last_seq != 0u;
    }

    int emit_gfx_flush_cb_db(pm4_cmdbuf_t *cb) {
        if (!ninpia_no_pws_flush_enabled()) {
            return pm4_emit_gfx_flush_cb_db(cb);
        }
        void *fcpu = nullptr;
        uint64_t fva = 0ull;
        int arc = alloc_ring(4u, 4u, &fcpu, &fva);
        if (arc != 0) {
            return -arc;
        }
        *static_cast<uint32_t *>(fcpu) = 0u;
        const uint32_t fval = ++mem_fence_seq;
        return pm4_emit_gfx_flush_cb_db_mem(cb, ninpia_va_canonical(fva), fval ? fval : 1u);
    }

    int emit_gfx_flush_cb_db_hot_gl2(pm4_cmdbuf_t *cb) {
        if (!ninpia_hot_gl2_enabled()) {
            return emit_gfx_flush_cb_db(cb);
        }
        if (!ninpia_no_pws_flush_enabled()) {
            return pm4_emit_gfx_flush_cb_db_hot_gl2(cb);
        }
        void *fcpu = nullptr;
        uint64_t fva = 0ull;
        int arc = alloc_ring(4u, 4u, &fcpu, &fva);
        if (arc != 0) {
            return -arc;
        }
        *static_cast<uint32_t *>(fcpu) = 0u;
        const uint32_t fval = ++mem_fence_seq;
        return pm4_emit_gfx_flush_cb_db_mem_hot_gl2(cb, ninpia_va_canonical(fva), fval ? fval : 1u);
    }

    int emit_leading_acquire_if_needed(pm4_cmdbuf_t *cb, uint32_t gcr_cntl) {
        if (ninpia_force_leading_acquire_enabled() || !ninpia_hot_gl2_enabled() || queued_ib_count > 0u) {
            return pm4_emit_acquire_mem_gfx11(cb, gcr_cntl);
        }
        return 0;
    }

    int emit_gfx_attr_ring(pm4_cmdbuf_t *cb, uint64_t attr_va, uint32_t attr_size) {
        void *fcpu = nullptr;
        uint64_t fva = 0ull;
        int arc = alloc_ring(4u, 4u, &fcpu, &fva);
        if (arc != 0) {
            return -arc;
        }
        *static_cast<uint32_t *>(fcpu) = 0u;
        const uint32_t fval = ++mem_fence_seq;
        int erc = pm4_emit_gfx11_attr_ring_eop(cb, attr_va, attr_size,
                                               ninpia_va_canonical(fva), fval ? fval : 1u);
        if (erc == 0) {
            /* M13D: Populate persistent 4-SGPR-aligned attribute-ring SRD in USER_DATA_GS_8..11
             * (s[16:19]) once per IB, eliminating per-VS-wave s_load_b128 and 5.1 KiB VS rtbl tail. */
            uint32_t attr_srd[4] = {};
            ninpia_mtl_make_attr_ring_srd(attr_srd, attr_va, attr_size);
            erc = pm4_emit_set_sh_reg(cb, GFX11_REG_SPI_SHADER_USER_DATA_GS_0 + 8u * 4u, attr_srd, 4u);
        }
        return erc;
    }

    void update_max_queued_ibs() {
        if (!ninpia_multi_ib_batch_enabled()) {
            max_queued_ibs = 1u;
            return;
        }
        uint32_t limit = NINPIAN_MAX_IBS;
        const struct phxn_info *kinfo = dev ? ninpia_dev_info(dev) : nullptr;
        if (kinfo && kinfo->max_ibs > 0u && kinfo->max_ibs < limit) {
            limit = kinfo->max_ibs;
        }
        if (max_ib_slots > 0u && max_ib_slots < limit) {
            limit = max_ib_slots;
        }
        max_queued_ibs = (limit > 0u) ? limit : 1u;
    }

    explicit NinpiaExecCtx(NinpiaMTLDevice *md) : mtlDev(md), dev(md ? md->_dev : nullptr) {}

    ~NinpiaExecCtx() {
        if (has_transient_bos() && (last_seq != 0u || queued_ib_count > 0u)) {
            if (wait_pending_slot() != 0) {
                quarantine_current_locked();
            }
        }
        std::vector<ninpia_bo_t *> freeList;
        freeList.reserve(extra_bos.size() + 2u);
        for (ninpia_bo_t *b : extra_bos) {
            if (b) freeList.push_back(b);
        }
        extra_bos.clear();
        if (ib_bo && !ib_borrowed) {
            freeList.push_back(ib_bo);
        }
        ib_bo = nullptr;
        if (ring_bo && !ring_borrowed) {
            freeList.push_back(ring_bo);
        }
        ring_bo = nullptr;
        if (!freeList.empty()) {
            ninpia_bo_free_batch(dev, freeList.data(), static_cast<uint32_t>(freeList.size()));
        }
    }

    bool ib_va_to_borrowed_slot(uint64_t va, uint32_t *out_slot) const {
        if (!ib_borrowed || !ib_bo || max_ib_slots == 0u) return false;
        const uint64_t base = ib_bo->gpu_va;
        const uint64_t stride = static_cast<uint64_t>(kIbSlotDw) * 4ull;
        if (va < base) return false;
        const uint64_t off = va - base;
        if (off >= ib_bo->size || (off % stride) != 0ull) return false;
        const uint32_t s = static_cast<uint32_t>(off / stride);
        if (s >= max_ib_slots || s >= 64u) return false;
        if (out_slot) *out_slot = s;
        return true;
    }

    NinpiaExecCtx(const NinpiaExecCtx &) = delete;
    NinpiaExecCtx &operator=(const NinpiaExecCtx &) = delete;

    void quarantine_current_locked() {
        if (slot) {
            if (slot->ring_bo) {
                ninpia_bo_t *sr = slot->ring_bo;
                slot->ring_bo = nullptr;
                [mtlDev ninpiaQuarantineBo:sr];
                if (ring_bo == sr) {
                    ring_bo = nullptr;
                    ring_borrowed = false;
                }
            }
            if (slot->ib_bo) {
                ninpia_bo_t *si = slot->ib_bo;
                slot->ib_bo = nullptr;
                slot->ib_next_slot = 0u;
                [mtlDev ninpiaQuarantineBo:si];
                if (ib_bo == si) {
                    ib_bo = nullptr;
                    ib_borrowed = false;
                }
            }
            slot->pending_seq.store(0u, std::memory_order_release);
        }
        if (ring_bo) {
            [mtlDev ninpiaQuarantineBo:ring_bo];
            ring_bo = nullptr;
            ring_borrowed = false;
        }
        if (ib_bo) {
            [mtlDev ninpiaQuarantineBo:ib_bo];
            ib_bo = nullptr;
            ib_borrowed = false;
        }
        for (ninpia_bo_t *b : extra_bos) {
            [mtlDev ninpiaQuarantineBo:b];
        }
        extra_bos.clear();
        last_seq = 0u;
        open_ib_mask = 0ull;
        queued_ib_mask = 0ull;
        inflight_ib_mask = 0ull;
        queued_ib_count = 0u;
        submitted_ib_count = 0u;
        queued_ip_type = 0u;
    }

    int init() {
        if (!mtlDev || !dev) return EINVAL;
        int rc = 0;

        uint32_t idx = UINT32_MAX;
        for (uint32_t i = 0u; i < kNinpiaSubmitRingSlots; ++i) {
            ninpia_submit_slot_t *cand = &mtlDev->_submitSlots[i];
            if (cand->ring_bo != nullptr &&
                cand->pending_seq.load(std::memory_order_acquire) == 0u) {
                idx = i;
                break;
            }
        }
        if (idx == UINT32_MAX) {
            for (uint32_t i = 0u; i < kNinpiaSubmitRingSlots; ++i) {
                ninpia_submit_slot_t *cand = &mtlDev->_submitSlots[i];
                if (cand->ring_bo == nullptr &&
                    cand->pending_seq.load(std::memory_order_acquire) == 0u) {
                    idx = i;
                    break;
                }
            }
        }
        if (idx == UINT32_MAX) {
            /* All 8 submit slots are in flight: pick the oldest pending sequence
             * (smallest non-zero pending_seq) to minimize stall latency. */
            uint64_t min_seq = UINT64_MAX;
            idx = mtlDev->_submitRingNext % kNinpiaSubmitRingSlots;
            for (uint32_t i = 0u; i < kNinpiaSubmitRingSlots; ++i) {
                const uint64_t ps =
                    mtlDev->_submitSlots[i].pending_seq.load(std::memory_order_acquire);
                if (ps != 0u && ps < min_seq) {
                    min_seq = ps;
                    idx = i;
                }
            }
            mtlDev->_submitRingNext = (idx + 1u) % kNinpiaSubmitRingSlots;
        }
        slot_idx = idx;
        slot = &mtlDev->_submitSlots[idx];

        const uint64_t pseq = slot->pending_seq.load(std::memory_order_acquire);
        if (pseq != 0u) {
            uint64_t retired = 0u;
            int wrc = ninpia_wait_seq_blackbox(mtlDev, dev, pseq, 10000000000ull, &retired, "init");
            if (wrc != 0) {
                if (slot->ring_bo) {
                    [mtlDev ninpiaQuarantineBo:slot->ring_bo];
                    slot->ring_bo = nullptr;
                }
                if (slot->ib_bo) {
                    [mtlDev ninpiaQuarantineBo:slot->ib_bo];
                    slot->ib_bo = nullptr;
                }
                slot->ib_next_slot = 0u;
                slot->pending_seq.store(0u, std::memory_order_release);
            } else {
                uint64_t expected = pseq;
                slot->pending_seq.compare_exchange_strong(expected, 0u, std::memory_order_acq_rel);
            }
        }

        const uint64_t gtt = NINPIA_AMDGPU_GEM_DOMAIN_GTT;
        const uint64_t cpu_acc = NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED;
        if (!slot->ring_bo) {
            rc = ninpia_bo_alloc(dev, kRingBoBytes, 4096u, gtt, cpu_acc,
                              NINPIA_BO_CPU_MAP, 0u, &slot->ring_bo);
            if (rc == ENOMEM || rc == ENOSPC) {
                [mtlDev ninpiaDrainCachesForBoPressure];
                rc = ninpia_bo_alloc(dev, kRingBoBytes, 4096u, gtt, cpu_acc,
                                  NINPIA_BO_CPU_MAP, 0u, &slot->ring_bo);
            }
            if (rc != 0) return rc;
        }
        ring_bo = slot->ring_bo;
        ring_borrowed = true;

        rc = ninpia_ring_init(&ring, ring_bo->cpu_ptr, ring_bo->gpu_va, ring_bo->size);
        if (rc != 0) return rc;

        if (!slot->ib_bo) {
            rc = ninpia_bo_alloc(dev, kIbBoBytes, 4096u, gtt, cpu_acc,
                              NINPIA_BO_CPU_MAP | NINPIA_BO_EXEC, 0u, &slot->ib_bo);
            if (rc == ENOMEM || rc == ENOSPC) {
                [mtlDev ninpiaDrainCachesForBoPressure];
                rc = ninpia_bo_alloc(dev, kIbBoBytes, 4096u, gtt, cpu_acc,
                                  NINPIA_BO_CPU_MAP | NINPIA_BO_EXEC, 0u, &slot->ib_bo);
            }
            if (rc != 0) return rc;
            slot->ib_next_slot = 0u;
        }
        slot->last_used_ns.store(ninpia_uptime_ns(), std::memory_order_relaxed);
        if (slot_idx >= 1u) {
            [mtlDev ninpiaArmIdleTrimIfNeeded];
        }
        ib_bo = slot->ib_bo;
        ib_borrowed = true;

        ib_slot = 0u;
        open_ib_mask = 0ull;
        queued_ib_mask = 0ull;
        inflight_ib_mask = 0ull;
        last_seq = 0u;
        queued_ib_count = 0u;
        submitted_ib_count = 0u;
        queued_ip_type = 0u;
        cur_ib_tag[0] = '\0';
        cur_ib_meta = NinpiaRenderTagMeta{};
        max_ib_slots = static_cast<uint32_t>(
            ib_bo->size / (static_cast<size_t>(kIbSlotDw) * 4u));
        if (max_ib_slots == 0u) return EINVAL;
        update_max_queued_ibs();
        return 0;
    }

    int flush_queued(uint64_t *out_seq) {
        if (queued_ib_count == 0u) {
            if (out_seq) *out_seq = last_seq;
            return 0;
        }
        const uint32_t count = queued_ib_count;
        const uint32_t ip = queued_ip_type;
        for (uint32_t i = 0u; i < count; ++i) {
            submitted_meta[i] = queued_meta[i];
        }
        submitted_ib_count = count;
        queued_ib_count = 0u;
        queued_ip_type = 0u;

        __asm__ __volatile__("sfence" ::: "memory");

        uint32_t usedIp = ip;
        uint64_t seq = 0u;
        int rc = ninpia_submit_ibs(dev, usedIp, queued_ibs, count, &seq);
        if (rc == EAGAIN && usedIp == NINPIA_AMDGPU_HW_IP_COMPUTE) {
            /* Comp0 may have been taken offline by KMD after True S0i3 wake:
             * disable async compute for this device and transparently re-submit
             * the exact same MEC-safe IBs onto universal Gfx0 with zero app error. */
            if (mtlDev) {
                mtlDev->_compQueueDisabled.store(true, std::memory_order_release);
            }
            usedIp = NINPIA_AMDGPU_HW_IP_GFX;
            rc = ninpia_submit_ibs(dev, usedIp, queued_ibs, count, &seq);
        }
        if (rc != 0) {
            queued_ib_mask = 0ull;
            return rc;
        }
        inflight_ib_mask |= queued_ib_mask;
        queued_ib_mask = 0ull;
        ninpia_record_submit_history(mtlDev, seq, usedIp, slot_idx, ring_bo, ib_bo,
                                  submitted_meta, count);
        if (slot) {
            slot->last_used_ns.store(ninpia_uptime_ns(), std::memory_order_relaxed);
            uint64_t cur = slot->pending_seq.load(std::memory_order_relaxed);
            while (seq > cur &&
                   !slot->pending_seq.compare_exchange_weak(cur, seq,
                                                            std::memory_order_release,
                                                            std::memory_order_relaxed)) {
            }
        }
        if (seq > last_seq) {
            last_seq = seq;
        }
        if (out_seq) *out_seq = seq;
        return 0;
    }

    int wait_pending_slot() {
        if (queued_ib_count > 0u) {
            int frc = flush_queued(nullptr);
            if (frc != 0) return frc;
        }
        const uint64_t seq = last_seq ? last_seq
                                      : (slot ? slot->pending_seq.load(std::memory_order_acquire) : 0u);
        if (seq == 0u) return 0;
        uint64_t retired = 0u;
        int wrc = ninpia_wait_seq_blackbox(mtlDev, dev, seq, 10000000000ull, &retired, "wait_slot");
        if (wrc != 0) {
            quarantine_current_locked();
            return wrc;
        }
        if (slot) {
            uint64_t cur = slot->pending_seq.load(std::memory_order_acquire);
            while (cur != 0u && cur <= seq &&
                   !slot->pending_seq.compare_exchange_weak(cur, 0u,
                                                            std::memory_order_acq_rel,
                                                            std::memory_order_acquire)) {
            }
        }
        last_seq = 0u;
        queued_ib_mask = 0ull;
        inflight_ib_mask = 0ull;
        return 0;
    }

    int drain_all_slots() {
        int first_err = 0;
        if (queued_ib_count > 0u) {
            first_err = flush_queued(nullptr);
        }
        for (uint32_t i = 0u; i < kNinpiaSubmitRingSlots; ++i) {
            ninpia_submit_slot_t *s = &mtlDev->_submitSlots[i];
            const uint64_t pseq = s->pending_seq.load(std::memory_order_acquire);
            if (pseq == 0u) continue;
            uint64_t retired = 0u;
            int wrc = ninpia_wait_seq_blackbox(mtlDev, dev, pseq, 10000000000ull, &retired, "drain_all");
            if (wrc != 0) {
                if (first_err == 0) first_err = wrc;
                if (s->ring_bo) {
                    ninpia_bo_t *sr = s->ring_bo;
                    s->ring_bo = nullptr;
                    [mtlDev ninpiaQuarantineBo:sr];
                    if (ring_bo == sr) {
                        ring_bo = nullptr;
                        ring_borrowed = false;
                    }
                }
                if (s->ib_bo) {
                    ninpia_bo_t *si = s->ib_bo;
                    s->ib_bo = nullptr;
                    s->ib_next_slot = 0u;
                    [mtlDev ninpiaQuarantineBo:si];
                    if (ib_bo == si) {
                        ib_bo = nullptr;
                        ib_borrowed = false;
                        open_ib_mask = 0ull;
                    }
                }
            }
            s->pending_seq.store(0u, std::memory_order_release);
        }
        last_seq = 0u;
        queued_ib_mask = 0ull;
        inflight_ib_mask = 0ull;
        return first_err;
    }

    bool has_transient_bos() const {
        return !extra_bos.empty() ||
               (ring_bo && !ring_borrowed) ||
               (ib_bo && !ib_borrowed);
    }

    int alloc_ring(size_t bytes, size_t align, void **out_cpu, uint64_t *out_va) {
        int rc = ninpia_ring_alloc(&ring, bytes, align, out_cpu, out_va);
        if (rc != ENOSPC) return rc;

        /* Overflow cleanly into a fresh transient GTT ring BO (never push borrowed BO).
         * Keep prior transient BOs alive in extra_bos until ~NinpiaExecCtx / commit drains
         * the slot; avoid mid-IB GPU stalls (and preserve open_ib_mask if a drain runs). */
        uint64_t need = 0u;
        if (!add_u64_checked(static_cast<uint64_t>(bytes), static_cast<uint64_t>(align), &need) ||
            need > UINT64_MAX - 4095ull) {
            return ENOMEM;
        }
        const uint64_t alloc_sz = std::max<uint64_t>(kRingBoBytes, (need + 4095ull) & ~4095ull);
        ninpia_bo_t *new_ring = nullptr;
        rc = ninpia_bo_alloc(dev, alloc_sz, 4096u,
                          NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                          NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                          NINPIA_BO_CPU_MAP, 0u, &new_ring);
        if (rc != 0) return rc;

        if (ring_bo && !ring_borrowed) {
            if (extra_bos.size() >= 8u && open_ib_mask == 0ull) {
                int wrc = wait_pending_slot();
                if (wrc != 0) {
                    ninpia_bo_free(dev, new_ring);
                    return wrc;
                }
            }
            extra_bos.push_back(ring_bo);
        }
        ring_bo = new_ring;
        ring_borrowed = false;
        rc = ninpia_ring_init(&ring, ring_bo->cpu_ptr, ring_bo->gpu_va, ring_bo->size);
        if (rc != 0) return rc;
        return ninpia_ring_alloc(&ring, bytes, align, out_cpu, out_va);
    }

    /* Acquire a fresh, rotated 32 KiB IB slot (never push borrowed BO into extra_bos).
     * Exact per-slot ownership masks (open_ib_mask | queued_ib_mask | inflight_ib_mask)
     * guarantee an open, queued, or in-flight IB can NEVER be overwritten even if
     * wait_pending_slot()/drain_all_slots() ran while another IB was mid-encode. */
    int begin_ib_slot(pm4_cmdbuf_t *cb, uint64_t *out_va,
                      uint32_t ip_type = NINPIA_AMDGPU_HW_IP_GFX) {
        uint32_t s_num = 0u;
        if (ib_borrowed) {
            if (!ib_bo || !slot || max_ib_slots == 0u || max_ib_slots > 64u) return ENOMEM;
            auto pick_free = [&](uint64_t busy, uint32_t *out_idx) -> bool {
                const uint32_t start = slot->ib_next_slot % max_ib_slots;
                for (uint32_t k = 0u; k < max_ib_slots; ++k) {
                    const uint32_t cand = (start + k) % max_ib_slots;
                    if (((busy >> cand) & 1ull) == 0ull) {
                        *out_idx = cand;
                        return true;
                    }
                }
                return false;
            };
            uint32_t chosen = 0u;
            if (!pick_free(open_ib_mask | queued_ib_mask | inflight_ib_mask, &chosen)) {
                if ((queued_ib_mask | inflight_ib_mask) != 0ull) {
                    int wrc = wait_pending_slot();
                    if (wrc != 0) return wrc;
                }
                if (!ib_bo || !slot) return ENOMEM;
                if (!pick_free(open_ib_mask | queued_ib_mask | inflight_ib_mask, &chosen)) {
                    return ENOMEM;
                }
            }
            s_num = chosen;
            open_ib_mask |= (1ull << s_num);
            slot->ib_next_slot = (s_num + 1u) % max_ib_slots;
        } else {
            if (ib_slot >= max_ib_slots) {
                ninpia_bo_t *new_ib = nullptr;
                int rc = ninpia_bo_alloc(dev, kIbBoBytes, 4096u,
                                      NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                                      NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                                      NINPIA_BO_CPU_MAP | NINPIA_BO_EXEC, 0u, &new_ib);
                if (rc != 0) return rc;
                if (ib_bo && !ib_borrowed) {
                    int wrc = wait_pending_slot();
                    if (wrc != 0) {
                        ninpia_bo_free(dev, new_ib);
                        return wrc;
                    }
                    extra_bos.push_back(ib_bo);
                }
                ib_bo = new_ib;
                ib_borrowed = false;
                ib_slot = 0u;
                max_ib_slots = static_cast<uint32_t>(
                    ib_bo->size / (static_cast<size_t>(kIbSlotDw) * 4u));
                update_max_queued_ibs();
            }
            s_num = ib_slot++;
        }
        const uint32_t off_dw = s_num * kIbSlotDw;
        uint32_t *ptr = static_cast<uint32_t *>(ib_bo->cpu_ptr) + off_dw;
        pm4_init(cb, ptr, kIbSlotDw);
        *out_va = ib_bo->gpu_va + static_cast<uint64_t>(off_dw) * 4ull;
        ++ib_begin_gen;
        if (ip_type == NINPIA_AMDGPU_HW_IP_GFX && !draining_dcc && mtlDev &&
            mtlDev->_pendingDccClearCount.load(std::memory_order_acquire) > 0u) {
            dcc_clear_open_start = dcc_clear_keep ? dcc_clear_keep.count : 0u;
            draining_dcc = true;
            int drc = emit_pending_dcc_clears(cb, out_va, NINPIA_AMDGPU_HW_IP_GFX);
            draining_dcc = false;
            if (drc != 0) {
                abandon_ib_slot(*out_va);
                return drc;
            }
        } else {
            dcc_clear_open_start = dcc_clear_keep ? dcc_clear_keep.count : 0u;
        }
        return 0;
    }

    void abandon_ib_slot(uint64_t ib_va) {
        if (dcc_clear_keep && dcc_clear_open_start < dcc_clear_keep.count && mtlDev) {
            for (NSUInteger i = dcc_clear_open_start; i < dcc_clear_keep.count; ++i) {
                [mtlDev ninpiaRegisterPendingDccClear:dcc_clear_keep[i]];
            }
            [dcc_clear_keep removeObjectsInRange:NSMakeRange(
                dcc_clear_open_start, dcc_clear_keep.count - dcc_clear_open_start)];
        }
        uint32_t borrowed_slot = 0u;
        if (ib_va != 0ull && ib_va_to_borrowed_slot(ib_va, &borrowed_slot)) {
            open_ib_mask &= ~(1ull << borrowed_slot);
        }
    }

    int submit_async(uint32_t ip_type, uint64_t ib_va, pm4_cmdbuf_t *cb, uint64_t *out_seq) {
        if (cb && cb->len_dw > 0u) {
            dcc_clear_open_start = dcc_clear_keep ? dcc_clear_keep.count : 0u;
        }
        uint32_t borrowed_slot = 0u;
        const bool is_borrowed_slot = ib_va_to_borrowed_slot(ib_va, &borrowed_slot);
        if (is_borrowed_slot) {
            open_ib_mask &= ~(1ull << borrowed_slot);
        }
        if (cb->err != 0) return cb->err;
        if (cb->len_dw == 0u) {
            if (out_seq) {
                if (queued_ib_count > 0u) {
                    return flush_queued(out_seq);
                }
                *out_seq = last_seq;
            }
            return 0;
        }
        if (ip_type == NINPIA_AMDGPU_HW_IP_GFX ||
            ip_type == NINPIA_AMDGPU_HW_IP_COMPUTE) {
            int prc = pm4_pad_ib_8dw(cb);
            if (prc != 0) return -prc;
        }
        if (queued_ib_count > 0u &&
            (queued_ip_type != ip_type || queued_ib_count >= max_queued_ibs)) {
            int frc = flush_queued(nullptr);
            if (frc != 0) return frc;
        }
        for (uint32_t j = 0u; j < queued_ib_count; ++j) {
            if (queued_ibs[j].va_start == ib_va) {
                os_log_error(OS_LOG_DEFAULT,
                             "NINPIA_BUG: duplicate IB va=0x%llx in queued_ibs[%u] (open=0x%llx q=0x%llx inf=0x%llx)",
                             static_cast<unsigned long long>(ib_va), j,
                             static_cast<unsigned long long>(open_ib_mask),
                             static_cast<unsigned long long>(queued_ib_mask),
                             static_cast<unsigned long long>(inflight_ib_mask));
                return EDEADLK;
            }
        }
        if (is_borrowed_slot) {
            if (((queued_ib_mask | inflight_ib_mask) & (1ull << borrowed_slot)) != 0ull) {
                os_log_error(OS_LOG_DEFAULT,
                             "NINPIA_BUG: borrowed IB slot %u (va=0x%llx) already busy (open=0x%llx q=0x%llx inf=0x%llx)",
                             borrowed_slot, static_cast<unsigned long long>(ib_va),
                             static_cast<unsigned long long>(open_ib_mask),
                             static_cast<unsigned long long>(queued_ib_mask),
                             static_cast<unsigned long long>(inflight_ib_mask));
                return EDEADLK;
            }
            queued_ib_mask |= (1ull << borrowed_slot);
        }

        const uint32_t qi = queued_ib_count++;
        ninpia_ib_t &ib = queued_ibs[qi];
        ib.va_start = ib_va;
        ib.ib_bytes = pm4_bytes(cb);
        ib.flags = 0u;
        NinpiaTrackedIb &meta = queued_meta[qi];
        meta.va = ib_va;
        meta.len_dw = cb->len_dw;
        meta.ip_type = ip_type;
        meta.cpu_ptr = cb->buf;
        if (cur_ib_tag[0] != '\0') {
            const size_t tlen = strnlen(cur_ib_tag, sizeof(meta.tag) - 1u);
            memcpy(meta.tag, cur_ib_tag, tlen);
            meta.tag[tlen] = '\0';
            cur_ib_tag[0] = '\0';
        } else {
            meta.tag[0] = '\0';
        }
        meta.rmeta = cur_ib_meta;
        cur_ib_meta = NinpiaRenderTagMeta{};
        queued_ip_type = ip_type;

        if (out_seq != nullptr || max_queued_ibs <= 1u) {
            return flush_queued(out_seq);
        }
        return 0;
    }

    int submit_and_wait(uint32_t ip_type, uint64_t ib_va, pm4_cmdbuf_t *cb) {
        uint64_t seq = 0u;
        int rc = submit_async(ip_type, ib_va, cb, &seq);
        if (rc != 0) return rc;
        if (seq == 0u) return 0;
        return wait_pending_slot();
    }

    /* Emit arbitrary-size DMA copy on universal GFX ring, splitting cleanly across IB slots. */
    int dma_copy_chunked(pm4_cmdbuf_t *cb, uint64_t *cur_ib_va,
                         uint64_t dst_va, uint64_t src_va, uint64_t byte_count) {
        uint64_t rem = byte_count;
        uint64_t cur_dst = dst_va;
        uint64_t cur_src = src_va;

        while (rem > 0u) {
            /* Reserve 24 dwords at end of slot for trailing ACQUIRE_MEM(8) + 8dw pad + margin. */
            const uint32_t avail_dw = (cb->cap_dw > cb->len_dw + 24u)
                                          ? (cb->cap_dw - cb->len_dw - 24u)
                                          : 0u;
            uint32_t max_chunks = avail_dw / 7u;
            if (max_chunks == 0u) {
                int rc = 0;
                if (!ninpia_hot_gl2_enabled()) {
                    rc = pm4_emit_acquire_mem_gfx11(cb, GFX11_GCR_CNTL_COMPUTE_ALL);
                    if (rc != 0) return -rc;
                }
                /* v71: Roll asynchronously to the next ring IB slot instead of stalling
                 * CPU on submit_and_wait() (strict FIFO order on the same GFX ring). */
                rc = submit_async(NINPIA_AMDGPU_HW_IP_GFX, *cur_ib_va, cb, nullptr);
                if (rc != 0) return rc;
                rc = begin_ib_slot(cb, cur_ib_va);
                if (rc != 0) return rc;
                if (!ninpia_hot_gl2_enabled()) {
                    rc = pm4_emit_acquire_mem_gfx11(cb, GFX11_GCR_CNTL_COMPUTE_ALL);
                    if (rc != 0) return -rc;
                }
                max_chunks = (cb->cap_dw - cb->len_dw - 24u) / 7u;
                if (max_chunks == 0u) return ENOBUFS;
            }
            const uint64_t max_bytes =
                static_cast<uint64_t>(max_chunks) * static_cast<uint64_t>(GFX11_CP_DMA_MAX_BYTES);
            const uint32_t take = static_cast<uint32_t>(std::min<uint64_t>(rem, max_bytes));
            int rc = pm4_emit_dma_data_copy(cb, cur_dst, cur_src, take);
            if (rc != 0) return -rc;
            cur_dst += take;
            cur_src += take;
            rem -= take;
        }
        return 0;
    }

    /* Emit arbitrary-size 4B-aligned DMA fill on specified queue, splitting cleanly across IB slots. */
    int dma_fill_chunked(pm4_cmdbuf_t *cb, uint64_t *cur_ib_va, uint32_t ip_type,
                         uint64_t dst_va, uint32_t fill_val, uint64_t byte_count) {
        uint64_t rem = byte_count;
        uint64_t cur_dst = dst_va;

        while (rem > 0u) {
            const uint32_t reserve_tail = (ip_type == NINPIA_AMDGPU_HW_IP_GFX) ? 24u : 16u;
            const uint32_t avail_dw = (cb->cap_dw > cb->len_dw + reserve_tail)
                                          ? (cb->cap_dw - cb->len_dw - reserve_tail)
                                          : 0u;
            uint32_t max_chunks = avail_dw / 7u;
            if (max_chunks == 0u) {
                int rc = 0;
                if (!ninpia_hot_gl2_enabled()) {
                    rc = pm4_emit_acquire_mem_gfx11(cb, GFX11_GCR_CNTL_COMPUTE_ALL);
                    if (rc != 0) return -rc;
                }
                /* v71: Roll asynchronously across IB slots instead of stalling CPU on
                 * submit_and_wait() during large multi-IB DMA fills. */
                rc = submit_async(ip_type, *cur_ib_va, cb, nullptr);
                if (rc != 0) return rc;
                rc = begin_ib_slot(cb, cur_ib_va);
                if (rc != 0) return rc;
                if (!ninpia_hot_gl2_enabled()) {
                    rc = pm4_emit_acquire_mem_gfx11(cb, GFX11_GCR_CNTL_COMPUTE_ALL);
                    if (rc != 0) return -rc;
                }
                max_chunks = (cb->cap_dw - cb->len_dw - reserve_tail) / 7u;
                if (max_chunks == 0u) return ENOBUFS;
            }
            const uint64_t max_bytes =
                static_cast<uint64_t>(max_chunks) * static_cast<uint64_t>(GFX11_CP_DMA_MAX_BYTES);
            const uint32_t take = static_cast<uint32_t>(std::min<uint64_t>(rem, max_bytes));
            int rc = pm4_emit_dma_data_fill(cb, cur_dst, fill_val, take);
            if (rc != 0) return -rc;
            cur_dst += take;
            rem -= take;
        }
        return 0;
    }

    int emit_pending_dcc_clears(pm4_cmdbuf_t *cb, uint64_t *cur_ib_va, uint32_t ip_type) {
        if (!mtlDev || mtlDev->_pendingDccClearCount.load(std::memory_order_acquire) == 0u) {
            return 0;
        }
        NSArray<NinpiaMTLTexture *> *pending = [mtlDev ninpiaTakePendingDccClears];
        if (!pending || pending.count == 0u) {
            return 0;
        }
        bool emitted = false;
        for (NinpiaMTLTexture *t in pending) {
            if (!t || !t->_dccEnabled || t->_dccMetaVA == 0ull || t->_dccMetaSize == 0ull ||
                (t->_dccMetaSize & 3ull) != 0ull || t->_purgeableState == MTLPurgeableStateEmpty) {
                continue;
            }
            int rc = dma_fill_chunked(cb, cur_ib_va, ip_type,
                                      t->_dccMetaVA, GFX11_DCC_CLEAR_0000, t->_dccMetaSize);
            if (rc != 0) {
                return rc;
            }
            if (!dcc_clear_keep) {
                dcc_clear_keep = [NSMutableArray arrayWithCapacity:pending.count];
            }
            [dcc_clear_keep addObject:t];
            emitted = true;
        }
        if (emitted) {
            int erc = pm4_emit_acquire_mem_gfx11(cb, GFX11_GCR_CNTL_COMPUTE_ALL);
            if (erc != 0) return -erc;
        }
        return 0;
    }
};

} // namespace

/* --------------------------------------------------------------------------
 * M12E: Zero-Alloc Value-Type Bindings, CoW Stage Snapshots, & Vector Batches
 * -------------------------------------------------------------------------- */
static constexpr uint16_t kNinpiaInlineSmallMax = 512u;

enum NinpiaBufKind : uint8_t {
    NinpiaBufKindNone       = 0u,
    NinpiaBufKindBuffer     = 1u,
    NinpiaBufKindInlineSlab = 2u,
    NinpiaBufKindInlineData = 3u,
    NinpiaBufKindRawVa      = 4u,
};

struct NinpiaBufEntry {
    uint8_t slot = 0u;
    NinpiaBufKind kind = NinpiaBufKindNone;
    uint16_t inlineLen = 0u;
    uint32_t inlineOff = 0u;
    id obj = nil;          /* Buffer: NinpiaMTLBuffer*, InlineData: NSData*, RawVa: AS/IFT, InlineSlab: nil */
    uint64_t val0 = 0ull;  /* Buffer: offset, RawVa: rawGpuVA */
    uint64_t val1 = 0ull;  /* RawVa: rawGpuSize */
    NSUInteger attributeStride = 0u;

    NinpiaMTLBuffer *buffer() const { return static_cast<NinpiaMTLBuffer *>(obj); }
    NSData *inlineData() const { return static_cast<NSData *>(obj); }
    NSUInteger offset() const { return static_cast<NSUInteger>(val0); }
    uint64_t rawGpuVA() const { return val0; }
    uint64_t rawGpuSize() const { return val1; }
};

struct NinpiaTexEntry {
    uint8_t slot = 0u;
    NinpiaMTLTexture *tex = nil;
};

struct NinpiaSampEntry {
    uint8_t slot = 0u;
    NinpiaMTLSamplerState *samp = nil;
};

struct NinpiaLodEntry {
    uint8_t slot = 0u;
    NinpiaSamplerLodClamp lod{};
};

struct NinpiaTgEntry {
    uint8_t slot = 0u;
    NSUInteger len = 0u;
};

struct NinpiaStageSnapshotOverflow {
    std::vector<NinpiaBufEntry> bigBufs;
    std::vector<NinpiaTexEntry> bigTexs;
    std::vector<NinpiaSampEntry> bigSamps;
    std::vector<NinpiaLodEntry> bigLods;
    std::vector<NinpiaTgEntry> bigTgs;
    std::vector<uint8_t> bigInline;
};

/* Immutable per-stage binding snapshot shared across consecutive draws/dispatches.
 * Entries are stored in strictly ascending slot order. Compact inline storage (~448B,
 * 10 ARC slots total) avoids secondary heap allocations for the 99% case
 * (<=4 bufs, <=4 texs, <=2 samps/lods/tgs, <=128B inline), overflowing cleanly via
 * a single lazy unique_ptr when any limit is exceeded. */
struct NinpiaStageSnapshot {
    static constexpr uint32_t kSmallBufs  = 4u;
    static constexpr uint32_t kSmallTexs  = 4u;
    static constexpr uint32_t kSmallSamps = 2u;
    static constexpr uint32_t kSmallLods  = 2u;
    static constexpr uint32_t kSmallTgs   = 2u;
    static constexpr uint32_t kSmallInl   = 256u;

    uint32_t bufMask = 0u;
    uint64_t texMask[2] = { 0ull, 0ull };
    uint16_t sampMask = 0u;
    uint16_t sampLodMask = 0u;
    uint32_t tgMemMask = 0u;
    uint8_t bufCount = 0u;
    uint8_t texCount = 0u;
    uint8_t sampCount = 0u;
    uint8_t lodCount = 0u;
    uint8_t tgCount = 0u;
    uint16_t smallInlineUsed = 0u;
    bool hasShadowTex = false;
    bool hasIOSurfTex = false;

    NinpiaBufEntry smallBufs[kSmallBufs];
    NinpiaTexEntry smallTexs[kSmallTexs];
    NinpiaSampEntry smallSamps[kSmallSamps];
    NinpiaLodEntry smallLods[kSmallLods];
    NinpiaTgEntry smallTgs[kSmallTgs];
    uint8_t smallInline[kSmallInl];
    std::unique_ptr<NinpiaStageSnapshotOverflow> ovf;
    mutable std::atomic<uint32_t> refcnt{0u};
    bool isStaticEmpty = false;

    NinpiaStageSnapshot() {} /* Leave smallInline bytes unzeroed until written. */

    /* v78: Deterministic O(active-bindings) release of every strong ARC object BEFORE
     * recycling shell into NinpiaStageSnapPool (zero malloc/free, 100% deterministic reclaim). */
    void resetForReuse() {
        for (uint32_t i = 0u; i < bufCount; ++i) {
            smallBufs[i].obj = nil;
        }
        for (uint32_t i = 0u; i < texCount; ++i) {
            smallTexs[i].tex = nil;
        }
        for (uint32_t i = 0u; i < sampCount; ++i) {
            smallSamps[i].samp = nil;
        }
        bufMask = 0u;
        texMask[0] = 0ull;
        texMask[1] = 0ull;
        sampMask = 0u;
        sampLodMask = 0u;
        tgMemMask = 0u;
        bufCount = 0u;
        texCount = 0u;
        sampCount = 0u;
        lodCount = 0u;
        tgCount = 0u;
        smallInlineUsed = 0u;
        hasShadowTex = false;
        hasIOSurfTex = false;
        ovf.reset();
    }

    NinpiaStageSnapshotOverflow &ensureOvf() {
        if (!ovf) ovf = std::make_unique<NinpiaStageSnapshotOverflow>();
        return *ovf;
    }

    const NinpiaBufEntry *bufData() const { return (ovf && !ovf->bigBufs.empty()) ? ovf->bigBufs.data() : smallBufs; }
    uint32_t numBufs() const { return (ovf && !ovf->bigBufs.empty()) ? static_cast<uint32_t>(ovf->bigBufs.size()) : bufCount; }
    const NinpiaTexEntry *texData() const { return (ovf && !ovf->bigTexs.empty()) ? ovf->bigTexs.data() : smallTexs; }
    uint32_t numTexs() const { return (ovf && !ovf->bigTexs.empty()) ? static_cast<uint32_t>(ovf->bigTexs.size()) : texCount; }
    const NinpiaSampEntry *sampData() const { return (ovf && !ovf->bigSamps.empty()) ? ovf->bigSamps.data() : smallSamps; }
    uint32_t numSamps() const { return (ovf && !ovf->bigSamps.empty()) ? static_cast<uint32_t>(ovf->bigSamps.size()) : sampCount; }
    const NinpiaLodEntry *lodData() const { return (ovf && !ovf->bigLods.empty()) ? ovf->bigLods.data() : smallLods; }
    uint32_t numLods() const { return (ovf && !ovf->bigLods.empty()) ? static_cast<uint32_t>(ovf->bigLods.size()) : lodCount; }
    const NinpiaTgEntry *tgData() const { return (ovf && !ovf->bigTgs.empty()) ? ovf->bigTgs.data() : smallTgs; }
    uint32_t numTgs() const { return (ovf && !ovf->bigTgs.empty()) ? static_cast<uint32_t>(ovf->bigTgs.size()) : tgCount; }
    const uint8_t *inlineSlab() const { return (ovf && !ovf->bigInline.empty()) ? ovf->bigInline.data() : smallInline; }
    size_t inlineSlabSize() const { return (ovf && !ovf->bigInline.empty()) ? ovf->bigInline.size() : smallInlineUsed; }

    const NinpiaBufEntry *findBuf(uint8_t slot) const {
        if (slot >= NINPIA_GFX_MAX_BUF_SLOTS || (bufMask & (1u << slot)) == 0u) return nullptr;
        const NinpiaBufEntry *p = bufData();
        const uint32_t n = numBufs();
        for (uint32_t i = 0u; i < n; ++i) {
            if (p[i].slot == slot) return &p[i];
        }
        return nullptr;
    }

    NinpiaMTLTexture *findTex(uint8_t slot) const {
        if (slot >= NINPIA_GFX_MAX_TEX_SLOTS ||
            (texMask[slot >> 6] & (1ull << (slot & 63u))) == 0ull) return nil;
        const NinpiaTexEntry *p = texData();
        const uint32_t n = numTexs();
        for (uint32_t i = 0u; i < n; ++i) {
            if (p[i].slot == slot) return p[i].tex;
        }
        return nil;
    }

    const NinpiaSamplerLodClamp *findLod(uint8_t slot) const {
        if (slot >= NINPIA_GFX_MAX_SAMP_SLOTS || (sampLodMask & (1u << slot)) == 0u) return nullptr;
        const NinpiaLodEntry *p = lodData();
        const uint32_t n = numLods();
        for (uint32_t i = 0u; i < n; ++i) {
            if (p[i].slot == slot) return &p[i].lod;
        }
        return nullptr;
    }

    NSUInteger findTgLen(uint8_t slot) const {
        if (slot >= NINPIA_MAX_BUF_SLOTS || (tgMemMask & (1u << slot)) == 0u) return 0u;
        const NinpiaTgEntry *p = tgData();
        const uint32_t n = numTgs();
        for (uint32_t i = 0u; i < n; ++i) {
            if (p[i].slot == slot) return p[i].len;
        }
        return 0u;
    }
};

/* v78: Zero-alloc intrusive refcounted stage snapshot pool (8B pointer, 0 control-block
 * malloc, 0 per-draw malloc/free, deterministic ARC release before shell recycling;
 * toggle NINPIA_NO_SNAP_POOL=1 for A/B). */
struct NinpiaStageSnapPool {
    static constexpr uint32_t kMaxPooled = 256u;
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    NinpiaStageSnapshot *slots[kMaxPooled]{};
    uint32_t count = 0u;

    static bool enabled() {
        static const bool sOn = []() {
            const char *e = getenv("NINPIA_NO_SNAP_POOL");
            return !(e && e[0] == '1' && e[1] == '\0');
        }();
        return sOn;
    }

    static NinpiaStageSnapPool &instance() {
        static NinpiaStageSnapPool *sPool = new NinpiaStageSnapPool();
        return *sPool;
    }

    NinpiaStageSnapshot *acquireRaw() {
        if (enabled()) {
            NinpiaStageSnapshot *p = nullptr;
            pthread_mutex_lock(&lock);
            if (count > 0u) {
                p = slots[--count];
                slots[count] = nullptr;
            }
            pthread_mutex_unlock(&lock);
            if (p) {
                p->refcnt.store(1u, std::memory_order_relaxed);
                return p;
            }
        }
        NinpiaStageSnapshot *p = new NinpiaStageSnapshot();
        p->refcnt.store(1u, std::memory_order_relaxed);
        return p;
    }

    void recycleRaw(NinpiaStageSnapshot *p) {
        if (!p || p->isStaticEmpty) return;
        p->resetForReuse();
        if (enabled()) {
            bool stored = false;
            pthread_mutex_lock(&lock);
            if (count < kMaxPooled) {
                slots[count++] = p;
                stored = true;
            }
            pthread_mutex_unlock(&lock);
            if (stored) return;
        }
        delete p;
    }
};

class NinpiaStageSnapPtr {
    const NinpiaStageSnapshot *p_ = nullptr;

    static inline void retain(const NinpiaStageSnapshot *p) noexcept {
        if (p && !p->isStaticEmpty) {
            p->refcnt.fetch_add(1u, std::memory_order_relaxed);
        }
    }
    static inline void release(const NinpiaStageSnapshot *p) noexcept {
        if (p && !p->isStaticEmpty &&
            p->refcnt.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
            NinpiaStageSnapPool::instance().recycleRaw(const_cast<NinpiaStageSnapshot *>(p));
        }
    }

  public:
    NinpiaStageSnapPtr() noexcept = default;
    NinpiaStageSnapPtr(std::nullptr_t) noexcept {}
    ~NinpiaStageSnapPtr() noexcept { release(p_); }

    NinpiaStageSnapPtr(const NinpiaStageSnapPtr &o) noexcept : p_(o.p_) { retain(p_); }
    NinpiaStageSnapPtr(NinpiaStageSnapPtr &&o) noexcept : p_(o.p_) { o.p_ = nullptr; }

    NinpiaStageSnapPtr &operator=(const NinpiaStageSnapPtr &o) noexcept {
        if (this != &o) {
            const NinpiaStageSnapshot *old = p_;
            p_ = o.p_;
            retain(p_);
            release(old);
        }
        return *this;
    }
    NinpiaStageSnapPtr &operator=(NinpiaStageSnapPtr &&o) noexcept {
        if (this != &o) {
            const NinpiaStageSnapshot *old = p_;
            p_ = o.p_;
            o.p_ = nullptr;
            release(old);
        }
        return *this;
    }
    NinpiaStageSnapPtr &operator=(std::nullptr_t) noexcept {
        reset();
        return *this;
    }

    static NinpiaStageSnapPtr adopt(const NinpiaStageSnapshot *raw) noexcept {
        NinpiaStageSnapPtr r;
        r.p_ = raw;
        return r;
    }
    void reset() noexcept {
        const NinpiaStageSnapshot *old = p_;
        p_ = nullptr;
        release(old);
    }
    const NinpiaStageSnapshot *get() const noexcept { return p_; }
    const NinpiaStageSnapshot *operator->() const noexcept { return p_; }
    explicit operator bool() const noexcept { return p_ != nullptr; }
};

static const NinpiaStageSnapPtr &ninpia_empty_stage_snapshot() {
    static const NinpiaStageSnapPtr kEmpty = []() {
        NinpiaStageSnapshot *s = new NinpiaStageSnapshot();
        s->isStaticEmpty = true;
        return NinpiaStageSnapPtr::adopt(s);
    }();
    return kEmpty;
}

static inline bool ninpia_stage_snap_eq(const NinpiaStageSnapshot *a, const NinpiaStageSnapshot *b) {
    if (a == b) return true;
    if (!a || !b) return false;
    if (a->bufMask != b->bufMask ||
        a->texMask[0] != b->texMask[0] ||
        a->texMask[1] != b->texMask[1] ||
        a->sampMask != b->sampMask ||
        a->sampLodMask != b->sampLodMask) {
        return false;
    }
    if (a->bufMask != 0u) {
        const uint32_t nb = a->numBufs();
        if (nb != b->numBufs()) return false;
        const NinpiaBufEntry *ba = a->bufData();
        const NinpiaBufEntry *bb = b->bufData();
        const uint8_t *sa = a->inlineSlab();
        const uint8_t *sb = b->inlineSlab();
        for (uint32_t i = 0u; i < nb; ++i) {
            if (ba[i].slot != bb[i].slot ||
                ba[i].kind != bb[i].kind ||
                ba[i].attributeStride != bb[i].attributeStride) {
                return false;
            }
            switch (ba[i].kind) {
            case NinpiaBufKindBuffer:
                if (ba[i].obj != bb[i].obj || ba[i].val0 != bb[i].val0) return false;
                break;
            case NinpiaBufKindInlineSlab:
                if (ba[i].inlineLen != bb[i].inlineLen) return false;
                if (ba[i].inlineLen > 0u &&
                    memcmp(sa + ba[i].inlineOff, sb + bb[i].inlineOff, ba[i].inlineLen) != 0) {
                    return false;
                }
                break;
            case NinpiaBufKindInlineData:
                if (ba[i].obj != bb[i].obj) {
                    NSData *da = ba[i].inlineData();
                    NSData *db = bb[i].inlineData();
                    if (!da || !db || ![da isEqualToData:db]) {
                        return false;
                    }
                }
                break;
            case NinpiaBufKindRawVa:
                if (ba[i].val0 != bb[i].val0 || ba[i].val1 != bb[i].val1) {
                    return false;
                }
                break;
            default:
                break;
            }
        }
    }
    if ((a->texMask[0] | a->texMask[1]) != 0ull) {
        const uint32_t nt = a->numTexs();
        if (nt != b->numTexs()) return false;
        const NinpiaTexEntry *ta = a->texData();
        const NinpiaTexEntry *tb = b->texData();
        for (uint32_t i = 0u; i < nt; ++i) {
            if (ta[i].slot != tb[i].slot || ta[i].tex != tb[i].tex) return false;
        }
    }
    if (a->sampMask != 0u) {
        const uint32_t ns = a->numSamps();
        if (ns != b->numSamps()) return false;
        const NinpiaSampEntry *sa = a->sampData();
        const NinpiaSampEntry *sb = b->sampData();
        for (uint32_t i = 0u; i < ns; ++i) {
            if (sa[i].slot != sb[i].slot || sa[i].samp != sb[i].samp) return false;
        }
    }
    if (a->sampLodMask != 0u) {
        const uint32_t nl = a->numLods();
        if (nl != b->numLods()) return false;
        const NinpiaLodEntry *la = a->lodData();
        const NinpiaLodEntry *lb = b->lodData();
        for (uint32_t i = 0u; i < nl; ++i) {
            if (la[i].slot != lb[i].slot ||
                la[i].lod.has != lb[i].lod.has ||
                (la[i].lod.has &&
                 (la[i].lod.minLod != lb[i].lod.minLod || la[i].lod.maxLod != lb[i].lod.maxLod))) {
                return false;
            }
        }
    }
    return true;
}

/* Compact sparse mutable stage binding builder inside command encoders.
 * Uses slot->index indirection (0xFF = untouched) so encoder init/dealloc touches
 * only ~20 ARC slots instead of 176..704, and setBuffer/setOffset/setBytes(<=256B)
 * perform ZERO heap allocations! */
struct NinpiaStageBuilder {
    static constexpr uint32_t kSmallBufs  = 8u;
    static constexpr uint32_t kSmallTexs  = 8u;
    static constexpr uint32_t kSmallSamps = 4u;

    struct MutBuf {
        NinpiaBufEntry entry;
        uint8_t smallBytes[kNinpiaInlineSmallMax];
    };

    uint32_t bufMask = 0u;
    uint64_t texMask[2] = { 0ull, 0ull };
    uint16_t sampMask = 0u;
    uint16_t sampLodMask = 0u;
    uint32_t tgMemMask = 0u;

    uint8_t bufSlotToIdx[NINPIA_GFX_MAX_BUF_SLOTS];
    uint8_t texSlotToIdx[NINPIA_GFX_MAX_TEX_SLOTS];
    uint8_t sampSlotToIdx[NINPIA_GFX_MAX_SAMP_SLOTS];
    uint8_t bufCount = 0u;
    uint8_t texCount = 0u;
    uint8_t sampCount = 0u;

    MutBuf smallBufs[kSmallBufs];
    NinpiaTexEntry smallTexs[kSmallTexs];
    NinpiaSampEntry smallSamps[kSmallSamps];
    std::vector<MutBuf> bigBufs;
    std::vector<NinpiaTexEntry> bigTexs;
    std::vector<NinpiaSampEntry> bigSamps;

    NinpiaSamplerLodClamp sampLod[NINPIA_GFX_MAX_SAMP_SLOTS]{};
    NSUInteger tgMemLengths[NINPIA_MAX_BUF_SLOTS]{};

    NinpiaStageSnapPtr cachedSnap;
    bool dirty = false;

    NinpiaStageBuilder() {
        memset(bufSlotToIdx, 0xFF, sizeof(bufSlotToIdx));
        memset(texSlotToIdx, 0xFF, sizeof(texSlotToIdx));
        memset(sampSlotToIdx, 0xFF, sizeof(sampSlotToIdx));
    }

    void markDirty() {
        dirty = true;
        cachedSnap.reset();
    }

    MutBuf &bufAt(uint8_t idx) {
        return (idx < kSmallBufs) ? smallBufs[idx] : bigBufs[idx - kSmallBufs];
    }
    const MutBuf &bufAt(uint8_t idx) const {
        return (idx < kSmallBufs) ? smallBufs[idx] : bigBufs[idx - kSmallBufs];
    }
    NinpiaTexEntry &texAt(uint8_t idx) {
        return (idx < kSmallTexs) ? smallTexs[idx] : bigTexs[idx - kSmallTexs];
    }
    const NinpiaTexEntry &texAt(uint8_t idx) const {
        return (idx < kSmallTexs) ? smallTexs[idx] : bigTexs[idx - kSmallTexs];
    }
    NinpiaSampEntry &sampAt(uint8_t idx) {
        return (idx < kSmallSamps) ? smallSamps[idx] : bigSamps[idx - kSmallSamps];
    }
    const NinpiaSampEntry &sampAt(uint8_t idx) const {
        return (idx < kSmallSamps) ? smallSamps[idx] : bigSamps[idx - kSmallSamps];
    }

    MutBuf &ensureBufSlot(uint32_t slot) {
        uint8_t idx = bufSlotToIdx[slot];
        if (idx == 0xFFu) {
            idx = bufCount++;
            bufSlotToIdx[slot] = idx;
            if (idx >= kSmallBufs) {
                bigBufs.emplace_back();
            }
        }
        MutBuf &mb = bufAt(idx);
        mb.entry.slot = static_cast<uint8_t>(slot);
        return mb;
    }

    void clearBuf(uint32_t slot) {
        if (slot >= NINPIA_GFX_MAX_BUF_SLOTS) return;
        const uint8_t idx = bufSlotToIdx[slot];
        if (idx != 0xFFu) {
            MutBuf &mb = bufAt(idx);
            mb.entry.kind = NinpiaBufKindNone;
            mb.entry.obj = nil;
            mb.entry.val0 = 0ull;
            mb.entry.val1 = 0ull;
            mb.entry.attributeStride = 0u;
            mb.entry.inlineLen = 0u;
        }
        if ((bufMask & (1u << slot)) != 0u) {
            bufMask &= ~(1u << slot);
            markDirty();
        }
    }

    void setBuffer(id<MTLBuffer> buffer, NSUInteger offset, NSUInteger stride, uint32_t slot) {
        if (slot >= NINPIA_GFX_MAX_BUF_SLOTS) return;
        if (buffer && [buffer isKindOfClass:[NinpiaMTLBuffer class]]) {
            NinpiaMTLBuffer *mbuf = static_cast<NinpiaMTLBuffer *>(buffer);
            MutBuf &mb = ensureBufSlot(slot);
            if (mb.entry.kind == NinpiaBufKindBuffer &&
                mb.entry.obj == mbuf &&
                mb.entry.val0 == static_cast<uint64_t>(offset) &&
                mb.entry.attributeStride == stride) {
                return;
            }
            mb.entry.kind = NinpiaBufKindBuffer;
            mb.entry.obj = mbuf;
            mb.entry.val0 = static_cast<uint64_t>(offset);
            mb.entry.val1 = 0ull;
            mb.entry.attributeStride = stride;
            mb.entry.inlineLen = 0u;
            bufMask |= (1u << slot);
            markDirty();
        } else {
            clearBuf(slot);
        }
    }

    void setBufferOffset(NSUInteger offset, uint32_t slot) {
        if (slot >= NINPIA_GFX_MAX_BUF_SLOTS || (bufMask & (1u << slot)) == 0u) return;
        const uint8_t idx = bufSlotToIdx[slot];
        if (idx == 0xFFu) return;
        MutBuf &mb = bufAt(idx);
        if (mb.entry.val0 != static_cast<uint64_t>(offset)) {
            mb.entry.val0 = static_cast<uint64_t>(offset);
            markDirty();
        }
    }

    void setBufferOffsetStride(NSUInteger offset, NSUInteger stride, uint32_t slot) {
        if (slot >= NINPIA_GFX_MAX_BUF_SLOTS || (bufMask & (1u << slot)) == 0u) return;
        const uint8_t idx = bufSlotToIdx[slot];
        if (idx == 0xFFu) return;
        MutBuf &mb = bufAt(idx);
        if (mb.entry.val0 != static_cast<uint64_t>(offset) || mb.entry.attributeStride != stride) {
            mb.entry.val0 = static_cast<uint64_t>(offset);
            mb.entry.attributeStride = stride;
            markDirty();
        }
    }

    void setBytes(const void *bytes, NSUInteger length, NSUInteger stride, uint32_t slot) {
        if (slot >= NINPIA_GFX_MAX_BUF_SLOTS) return;
        if (!bytes && length > 0u) {
            clearBuf(slot);
            return;
        }
        MutBuf &mb = ensureBufSlot(slot);
        if (length <= kNinpiaInlineSmallMax) {
            if (mb.entry.kind == NinpiaBufKindInlineSlab &&
                mb.entry.inlineLen == static_cast<uint16_t>(length) &&
                mb.entry.attributeStride == stride &&
                (length == 0u || memcmp(mb.smallBytes, bytes, length) == 0)) {
                return;
            }
            mb.entry.kind = NinpiaBufKindInlineSlab;
            mb.entry.obj = nil;
            mb.entry.val0 = 0ull;
            mb.entry.val1 = 0ull;
            mb.entry.attributeStride = stride;
            mb.entry.inlineLen = static_cast<uint16_t>(length);
            if (length > 0u) {
                memcpy(mb.smallBytes, bytes, length);
            }
        } else {
            mb.entry.kind = NinpiaBufKindInlineData;
            mb.entry.val0 = 0ull;
            mb.entry.val1 = 0ull;
            mb.entry.attributeStride = stride;
            mb.entry.inlineLen = 0u;
            mb.entry.obj = [NSData dataWithBytes:bytes length:length];
        }
        bufMask |= (1u << slot);
        markDirty();
    }

    void setRawVa(uint64_t va, uint64_t sz, NSUInteger stride, id retainedObj, uint32_t slot) {
        if (slot >= NINPIA_GFX_MAX_BUF_SLOTS) return;
        if (va == 0ull) {
            clearBuf(slot);
            return;
        }
        MutBuf &mb = ensureBufSlot(slot);
        mb.entry.kind = NinpiaBufKindRawVa;
        mb.entry.obj = retainedObj;
        mb.entry.val0 = va;
        mb.entry.val1 = sz;
        mb.entry.attributeStride = stride;
        mb.entry.inlineLen = 0u;
        bufMask |= (1u << slot);
        markDirty();
    }

    void setTexture(NinpiaMTLTexture *tex, uint32_t slot) {
        if (slot >= NINPIA_GFX_MAX_TEX_SLOTS) return;
        if (tex) {
            uint8_t idx = texSlotToIdx[slot];
            if (idx == 0xFFu) {
                idx = texCount++;
                texSlotToIdx[slot] = idx;
                if (idx >= kSmallTexs) {
                    bigTexs.emplace_back();
                }
            }
            NinpiaTexEntry &te = texAt(idx);
            if (te.tex == tex && ((texMask[slot >> 6] >> (slot & 63u)) & 1ull) != 0ull) {
                return;
            }
            te.slot = static_cast<uint8_t>(slot);
            te.tex = tex;
            ninpia_texmask128_set(texMask, slot, true);
            markDirty();
        } else {
            const uint8_t idx = texSlotToIdx[slot];
            if (idx != 0xFFu) {
                texAt(idx).tex = nil;
            }
            if (((texMask[slot >> 6] >> (slot & 63u)) & 1ull) != 0ull) {
                ninpia_texmask128_set(texMask, slot, false);
                markDirty();
            }
        }
    }

    void setSampler(NinpiaMTLSamplerState *samp, uint32_t slot) {
        if (slot >= NINPIA_GFX_MAX_SAMP_SLOTS) return;
        const bool hadLod = (sampLodMask & (1u << slot)) != 0u;
        if (samp) {
            uint8_t idx = sampSlotToIdx[slot];
            if (idx == 0xFFu) {
                idx = sampCount++;
                sampSlotToIdx[slot] = idx;
                if (idx >= kSmallSamps) {
                    bigSamps.emplace_back();
                }
            }
            NinpiaSampEntry &se = sampAt(idx);
            if (se.samp == samp && (sampMask & (1u << slot)) != 0u && !hadLod) {
                return;
            }
            se.slot = static_cast<uint8_t>(slot);
            se.samp = samp;
            ninpia_mask16_set(sampMask, slot, true);
            sampLod[slot] = NinpiaSamplerLodClamp{ NO, 0.0f, 0.0f };
            ninpia_mask16_set(sampLodMask, slot, false);
            markDirty();
        } else {
            const uint8_t idx = sampSlotToIdx[slot];
            if (idx != 0xFFu) {
                sampAt(idx).samp = nil;
            }
            sampLod[slot] = NinpiaSamplerLodClamp{ NO, 0.0f, 0.0f };
            if ((sampMask & (1u << slot)) != 0u || hadLod) {
                ninpia_mask16_set(sampMask, slot, false);
                ninpia_mask16_set(sampLodMask, slot, false);
                markDirty();
            }
        }
    }

    void setSamplerLod(NinpiaMTLSamplerState *samp, float minL, float maxL, uint32_t slot) {
        if (slot >= NINPIA_GFX_MAX_SAMP_SLOTS) return;
        setSampler(samp, slot);
        sampLod[slot] = NinpiaSamplerLodClamp{ YES, minL, maxL };
        ninpia_mask16_set(sampLodMask, slot, true);
        markDirty();
    }

    void setTgMem(NSUInteger len, uint32_t slot) {
        if (slot >= NINPIA_MAX_BUF_SLOTS) return;
        if (tgMemLengths[slot] != len) {
            tgMemLengths[slot] = len;
            ninpia_mask32_set(tgMemMask, slot, len > 0u);
            markDirty();
        }
    }

    void copyFromSnapshot(const NinpiaStageSnapshot *src, bool copyBuffers, bool copyTgMem) {
        if (!src) return;
        if (copyBuffers && src->bufMask != 0u) {
            const NinpiaBufEntry *bd = src->bufData();
            const uint32_t nb = src->numBufs();
            const uint8_t *slab = src->inlineSlab();
            for (uint32_t i = 0u; i < nb; ++i) {
                const NinpiaBufEntry &e = bd[i];
                switch (e.kind) {
                case NinpiaBufKindBuffer:
                    setBuffer(e.buffer(), e.offset(), e.attributeStride, e.slot);
                    break;
                case NinpiaBufKindInlineSlab:
                    setBytes(e.inlineLen ? (slab + e.inlineOff) : nullptr, e.inlineLen, e.attributeStride, e.slot);
                    break;
                case NinpiaBufKindInlineData:
                    if (NSData *d = e.inlineData()) {
                        setBytes(d.bytes, d.length, e.attributeStride, e.slot);
                    }
                    break;
                case NinpiaBufKindRawVa:
                    setRawVa(e.rawGpuVA(), e.rawGpuSize(), e.attributeStride, e.obj, e.slot);
                    break;
                default:
                    break;
                }
            }
        }
        if (copyTgMem && src->tgMemMask != 0u) {
            const NinpiaTgEntry *td = src->tgData();
            const uint32_t nt = src->numTgs();
            for (uint32_t i = 0u; i < nt; ++i) {
                setTgMem(td[i].len, td[i].slot);
            }
        }
        if ((src->texMask[0] | src->texMask[1]) != 0ull) {
            const NinpiaTexEntry *txd = src->texData();
            const uint32_t ntx = src->numTexs();
            for (uint32_t i = 0u; i < ntx; ++i) {
                setTexture(txd[i].tex, txd[i].slot);
            }
        }
        if (src->sampMask != 0u) {
            const NinpiaSampEntry *sd = src->sampData();
            const uint32_t ns = src->numSamps();
            for (uint32_t i = 0u; i < ns; ++i) {
                setSampler(sd[i].samp, sd[i].slot);
            }
        }
        if (src->sampLodMask != 0u) {
            const NinpiaLodEntry *ld = src->lodData();
            const uint32_t nl = src->numLods();
            for (uint32_t i = 0u; i < nl; ++i) {
                if (ld[i].lod.has) {
                    sampLod[ld[i].slot] = ld[i].lod;
                    ninpia_mask16_set(sampLodMask, ld[i].slot, true);
                    markDirty();
                }
            }
        }
    }

    NinpiaStageSnapPtr snapshot() {
        if (!dirty && cachedSnap) {
            return cachedSnap;
        }
        if (bufMask == 0u && texMask[0] == 0ull && texMask[1] == 0ull &&
            sampMask == 0u && sampLodMask == 0u && tgMemMask == 0u) {
            cachedSnap = ninpia_empty_stage_snapshot();
            dirty = false;
            return cachedSnap;
        }
        NinpiaStageSnapshot *snap = NinpiaStageSnapPool::instance().acquireRaw();
        snap->bufMask = bufMask;
        snap->texMask[0] = texMask[0];
        snap->texMask[1] = texMask[1];
        snap->sampMask = sampMask;
        snap->sampLodMask = sampLodMask;
        snap->tgMemMask = tgMemMask;

        if (bufMask != 0u) {
            const uint32_t nb = static_cast<uint32_t>(__builtin_popcount(bufMask));
            size_t totalInline = 0u;
            for (uint32_t bm = bufMask; bm; ) {
                const uint32_t slot = static_cast<uint32_t>(__builtin_ctz(bm));
                bm &= (bm - 1u);
                const MutBuf &mb = bufAt(bufSlotToIdx[slot]);
                if (mb.entry.kind == NinpiaBufKindInlineSlab && mb.entry.inlineLen > 0u) {
                    totalInline += mb.entry.inlineLen;
                }
            }
            const bool useBigBufs = (nb > NinpiaStageSnapshot::kSmallBufs);
            if (useBigBufs) snap->ensureOvf().bigBufs.reserve(nb);
            const bool useBigInl = (totalInline > NinpiaStageSnapshot::kSmallInl);
            if (useBigInl) snap->ensureOvf().bigInline.reserve(totalInline);
            uint32_t inlOff = 0u;
            uint32_t bi = 0u;
            for (uint32_t bm = bufMask; bm; ) {
                const uint32_t slot = static_cast<uint32_t>(__builtin_ctz(bm));
                bm &= (bm - 1u);
                const MutBuf &mb = bufAt(bufSlotToIdx[slot]);
                NinpiaBufEntry &dst = useBigBufs ? snap->ovf->bigBufs.emplace_back() : snap->smallBufs[bi++];
                dst.slot = mb.entry.slot;
                dst.kind = mb.entry.kind;
                dst.inlineLen = mb.entry.inlineLen;
                dst.val0 = mb.entry.val0;
                dst.val1 = mb.entry.val1;
                dst.attributeStride = mb.entry.attributeStride;
                if (mb.entry.obj) dst.obj = mb.entry.obj;
                if (dst.kind == NinpiaBufKindInlineSlab && dst.inlineLen > 0u) {
                    dst.inlineOff = inlOff;
                    if (useBigInl) {
                        auto &binl = snap->ovf->bigInline;
                        binl.insert(binl.end(), mb.smallBytes, mb.smallBytes + dst.inlineLen);
                    } else {
                        memcpy(snap->smallInline + inlOff, mb.smallBytes, dst.inlineLen);
                    }
                    inlOff += dst.inlineLen;
                } else {
                    dst.inlineOff = 0u;
                }
            }
            snap->bufCount = useBigBufs ? 0u : static_cast<uint8_t>(bi);
            snap->smallInlineUsed = useBigInl ? 0u : static_cast<uint16_t>(inlOff);
        }

        if ((texMask[0] | texMask[1]) != 0ull) {
            const uint32_t nt = static_cast<uint32_t>(
                __builtin_popcountll(texMask[0]) + __builtin_popcountll(texMask[1]));
            const bool useBigTexs = (nt > NinpiaStageSnapshot::kSmallTexs);
            if (useBigTexs) snap->ensureOvf().bigTexs.reserve(nt);
            uint32_t ti = 0u;
            for (uint32_t w = 0u; w < 2u; ++w) {
                for (uint64_t tm = texMask[w]; tm; ) {
                    const uint32_t slot = (w << 6) | static_cast<uint32_t>(__builtin_ctzll(tm));
                    tm &= (tm - 1ull);
                    const NinpiaTexEntry &te = texAt(texSlotToIdx[slot]);
                    if (te.tex) {
                        if (te.tex->_iosurfaceShadow || te.tex->_bufferShadow) snap->hasShadowTex = true;
                        if (te.tex->_iosurface != nullptr) snap->hasIOSurfTex = true;
                    }
                    if (useBigTexs) {
                        snap->ovf->bigTexs.push_back(te);
                    } else {
                        snap->smallTexs[ti++] = te;
                    }
                }
            }
            snap->texCount = useBigTexs ? 0u : static_cast<uint8_t>(ti);
        }

        if (sampMask != 0u) {
            const uint32_t ns = static_cast<uint32_t>(__builtin_popcount(sampMask));
            const bool useBigSamps = (ns > NinpiaStageSnapshot::kSmallSamps);
            if (useBigSamps) snap->ensureOvf().bigSamps.reserve(ns);
            uint32_t si = 0u;
            for (uint32_t sm = sampMask; sm; ) {
                const uint32_t slot = static_cast<uint32_t>(__builtin_ctz(sm));
                sm &= (sm - 1u);
                const NinpiaSampEntry &se = sampAt(sampSlotToIdx[slot]);
                if (useBigSamps) {
                    snap->ovf->bigSamps.push_back(se);
                } else {
                    snap->smallSamps[si++] = se;
                }
            }
            snap->sampCount = useBigSamps ? 0u : static_cast<uint8_t>(si);
        }

        if (sampLodMask != 0u) {
            const uint32_t nl = static_cast<uint32_t>(__builtin_popcount(sampLodMask));
            const bool useBigLods = (nl > NinpiaStageSnapshot::kSmallLods);
            if (useBigLods) snap->ensureOvf().bigLods.reserve(nl);
            uint32_t li = 0u;
            for (uint32_t lm = sampLodMask; lm; ) {
                const uint32_t slot = static_cast<uint32_t>(__builtin_ctz(lm));
                lm &= (lm - 1u);
                NinpiaLodEntry le{ static_cast<uint8_t>(slot), sampLod[slot] };
                if (useBigLods) {
                    snap->ovf->bigLods.push_back(le);
                } else {
                    snap->smallLods[li++] = le;
                }
            }
            snap->lodCount = useBigLods ? 0u : static_cast<uint8_t>(li);
        }

        if (tgMemMask != 0u) {
            const uint32_t ntg = static_cast<uint32_t>(__builtin_popcount(tgMemMask));
            const bool useBigTgs = (ntg > NinpiaStageSnapshot::kSmallTgs);
            if (useBigTgs) snap->ensureOvf().bigTgs.reserve(ntg);
            uint32_t gi = 0u;
            for (uint32_t tgm = tgMemMask; tgm; ) {
                const uint32_t slot = static_cast<uint32_t>(__builtin_ctz(tgm));
                tgm &= (tgm - 1u);
                NinpiaTgEntry ge{ static_cast<uint8_t>(slot), tgMemLengths[slot] };
                if (useBigTgs) {
                    snap->ovf->bigTgs.push_back(ge);
                } else {
                    snap->smallTgs[gi++] = ge;
                }
            }
            snap->tgCount = useBigTgs ? 0u : static_cast<uint8_t>(gi);
        }

        cachedSnap = NinpiaStageSnapPtr::adopt(snap);
        dirty = false;
        return cachedSnap;
    }

    /* v76: O(touched-slots) reset for pooled NinpiaRenderEncoderState (zero 5 KiB bzero). */
    void reset() {
        for (uint32_t i = 0u; i < bufCount; ++i) {
            MutBuf &mb = bufAt(static_cast<uint8_t>(i));
            if (mb.entry.slot < NINPIA_GFX_MAX_BUF_SLOTS) {
                bufSlotToIdx[mb.entry.slot] = 0xFFu;
            }
            mb.entry = NinpiaBufEntry{};
        }
        bigBufs.clear();
        bufCount = 0u;
        bufMask = 0u;

        for (uint32_t i = 0u; i < texCount; ++i) {
            NinpiaTexEntry &te = texAt(static_cast<uint8_t>(i));
            if (te.slot < NINPIA_GFX_MAX_TEX_SLOTS) {
                texSlotToIdx[te.slot] = 0xFFu;
            }
            te.tex = nil;
            te.slot = 0u;
        }
        bigTexs.clear();
        texCount = 0u;
        texMask[0] = 0ull;
        texMask[1] = 0ull;

        for (uint32_t i = 0u; i < sampCount; ++i) {
            NinpiaSampEntry &se = sampAt(static_cast<uint8_t>(i));
            if (se.slot < NINPIA_GFX_MAX_SAMP_SLOTS) {
                sampSlotToIdx[se.slot] = 0xFFu;
            }
            se.samp = nil;
            se.slot = 0u;
        }
        bigSamps.clear();
        sampCount = 0u;
        sampMask = 0u;

        if (sampLodMask != 0u) {
            for (uint32_t m = sampLodMask; m; ) {
                const uint32_t slot = static_cast<uint32_t>(__builtin_ctz(m));
                m &= (m - 1u);
                sampLod[slot] = NinpiaSamplerLodClamp{};
            }
            sampLodMask = 0u;
        }
        if (tgMemMask != 0u) {
            for (uint32_t m = tgMemMask; m; ) {
                const uint32_t slot = static_cast<uint32_t>(__builtin_ctz(m));
                m &= (m - 1u);
                tgMemLengths[slot] = 0u;
            }
            tgMemMask = 0u;
        }
        cachedSnap.reset();
        dirty = false;
    }
};

struct NinpiaRenderEncoderState {
    NinpiaStageBuilder vsBuilder;
    NinpiaStageBuilder fsBuilder;
    std::unique_ptr<NinpiaStageBuilder> objBuilder;
    std::unique_ptr<NinpiaStageBuilder> meshBuilder;

    void reset() {
        vsBuilder.reset();
        fsBuilder.reset();
        if (objBuilder) objBuilder->reset();
        if (meshBuilder) meshBuilder->reset();
    }
};

struct NinpiaComputeDispatchRec {
    NinpiaMTLComputePipelineState *pso = nil;
    NinpiaStageSnapPtr state;
    NSUInteger imageblockWidth = 0u;
    NSUInteger imageblockHeight = 0u;
    MTLSize gridDim{};
    MTLSize threadsPerTG{};
    BOOL isDispatchThreads = NO;
    BOOL isIndirect = NO;
    NinpiaMTLBuffer *indirectBuffer = nil;
    NSUInteger indirectOffset = 0u;
    BOOL barrierBeforeDispatch = NO;
    BOOL isIcbExec = NO;
    NinpiaMTLIndirectCommandBuffer *icb = nil;
    NSRange icbRange{};
    NinpiaMTLBuffer *icbRangeBuf = nil;
    NSUInteger icbRangeOff = 0u;
    BOOL isCounterSample = NO;
    NinpiaMTLCounterSampleBuffer *counterBuf = nil;
    NSUInteger counterIndex = 0u;
    BOOL counterBarrier = NO;
    BOOL hasStageInRegion = NO;
    uint32_t stageInOrigin[3] = {0u, 0u, 0u};
    uint32_t stageInSize[3] = {0u, 0u, 0u};
};

@interface NinpiaComputeBatch : NSObject {
  @public
    std::vector<NinpiaComputeDispatchRec> _dispatches;
    std::vector<NinpiaComputeDispatchRec> _expandedDispatches;
    NSMutableArray *_usedResources;
    NSMutableArray<NinpiaMTLTexture *> *_usedWriteShadowTextures;
    MTLDispatchType _dispatchType;
    BOOL _hasIcbExec;
    BOOL _hasIOSurfTex;
}
@end

@implementation NinpiaComputeBatch
- (instancetype)init {
    self = [super init];
    if (self) {
        _dispatches.reserve(4u);
    }
    return self;
}
- (void)ninpiaResetForReuse {
    _dispatches.clear();
    if (_dispatches.capacity() > 32u) {
        std::vector<NinpiaComputeDispatchRec>().swap(_dispatches);
        _dispatches.reserve(4u);
    }
    _expandedDispatches.clear();
    if (_expandedDispatches.capacity() > 32u) {
        std::vector<NinpiaComputeDispatchRec>().swap(_expandedDispatches);
    }
    [_usedResources removeAllObjects];
    [_usedWriteShadowTextures removeAllObjects];
    _dispatchType = MTLDispatchTypeSerial;
    _hasIcbExec = NO;
    _hasIOSurfTex = NO;
}
@end

struct NinpiaFastDrawTag {};

struct NinpiaRenderDrawRec {
    NinpiaMTLRenderPipelineState *pso = nil;
    NinpiaStageSnapPtr vsState;
    NinpiaStageSnapPtr fsState;
    NinpiaStageSnapPtr objState;
    NinpiaStageSnapPtr meshState;
    MTLPrimitiveType primType = MTLPrimitiveTypeTriangle;
    NSUInteger vertexStart = 0u;
    NSUInteger vertexCount = 0u;
    NSUInteger instanceCount = 1u;
    NSUInteger baseInstance = 0u;
    BOOL isIndexed = NO;
    BOOL isIndirect = NO;
    NinpiaMTLBuffer *indirectBuffer = nil;
    NSUInteger indirectOffset = 0u;
    MTLIndexType indexType = MTLIndexTypeUInt16;
    NinpiaMTLBuffer *indexBuffer = nil;
    NSUInteger indexBufferOffset = 0u;
    NSUInteger indexCount = 0u;
    NSInteger baseVertex = 0;
    BOOL hasBlendColor = NO;
    float blendColor[4]{};
    NinpiaMTLDepthStencilState *depthStencilState = nil;
    uint32_t stencilRefFront = 0u;
    uint32_t stencilRefBack = 0u;
    BOOL hasViewport = NO;
    MTLViewport viewport{};
    BOOL hasScissor = NO;
    MTLScissorRect scissor{};
    MTLCullMode cullMode = MTLCullModeNone;
    MTLWinding frontFacingWinding = MTLWindingClockwise;
    MTLTriangleFillMode triangleFillMode = MTLTriangleFillModeFill;
    MTLDepthClipMode depthClipMode = MTLDepthClipModeClip;
    float depthBias = 0.0f;
    float depthBiasSlopeScale = 0.0f;
    float depthBiasClamp = 0.0f;
    BOOL barrierBeforeDraw = NO;
    uint64_t rawIndexBufVA = 0ull;
    uint32_t rawIndexMaxCount = 0u;
    BOOL isIcbExec = NO;
    NinpiaMTLIndirectCommandBuffer *icb = nil;
    NSRange icbRange{};
    NinpiaMTLBuffer *icbRangeBuf = nil;
    NSUInteger icbRangeOff = 0u;
    BOOL isPatchDraw = NO;
    BOOL tessSkipped = NO;
    NSUInteger patchControlPointCount = 0u;
    NSUInteger patchStart = 0u;
    NSUInteger patchCount = 0u;
    NinpiaMTLBuffer *patchIndexBuffer = nil;
    NSUInteger patchIndexBufferOffset = 0u;
    NinpiaMTLBuffer *tessFactorBuffer = nil;
    NSUInteger tessFactorOffset = 0u;
    NSUInteger tessFactorInstanceStride = 0u;
    float tessFactorScale = 1.0f;
    uint64_t tessOutVertsVA = 0ull;
    uint32_t tessMaxOutVerts = 0u;
    uint64_t tessIndirectDrawVA = 0ull;
    BOOL isMeshDraw = NO;
    BOOL meshSkipped = NO;
    BOOL isMeshThreads = NO;
    MTLSize meshGridDim{};
    MTLSize threadsPerObjTG{};
    MTLSize threadsPerMeshTG{};
    NSData *meshSubDispatches = nil;
    uint32_t meshPayloadStride = 0u;
    uint32_t meshResolvedGrid[3]{};
    BOOL isCounterSample = NO;
    NinpiaMTLCounterSampleBuffer *counterBuf = nil;
    NSUInteger counterIndex = 0u;
    BOOL counterBarrier = NO;
    BOOL hasStageInRegion = NO;
    uint32_t stageInOrigin[3] = {0u, 0u, 0u};
    uint32_t stageInSize[3] = {0u, 0u, 0u};

    NinpiaRenderDrawRec() = default;
    /* v78+v79: Fast constructor for drawPrimitives:/drawIndexedPrimitives: skipping ~200 B
     * bzero_sse_np on fields strictly overwritten by ninpiaPopulateDrawCommon: or guarded by
     * isIcbExec/isPatchDraw/isMeshDraw/isCounterSample/hasStageInRegion == NO.
     * v79: Explicitly zero vertexStart/vertexCount/indirectOffset/indexBufferOffset/indexCount/baseVertex
     * so neither indexed nor non-indexed draws can ever read uninitialized heap bytes in range validation. */
    explicit NinpiaRenderDrawRec(NinpiaFastDrawTag) noexcept
        : vertexStart(0u),
          vertexCount(0u),
          isIndexed(NO),
          isIndirect(NO),
          indirectOffset(0u),
          indexType(MTLIndexTypeUInt16),
          indexBufferOffset(0u),
          indexCount(0u),
          baseVertex(0),
          rawIndexBufVA(0ull),
          rawIndexMaxCount(0u),
          isIcbExec(NO),
          isPatchDraw(NO),
          tessSkipped(NO),
          isMeshDraw(NO),
          meshSkipped(NO),
          isMeshThreads(NO),
          isCounterSample(NO),
          counterBarrier(NO),
          hasStageInRegion(NO) {}
};

@interface NinpiaRenderBatch : NSObject {
  @public
    NinpiaMTLTexture *_colorTextures[8];
    NSUInteger _colorLevels[8];
    NSUInteger _colorSlices[8];
    MTLLoadAction _loadActions[8];
    MTLStoreAction _storeActions[8];
    MTLClearColor _clearColors[8];
    NinpiaMTLTexture *_resolveTextures[8];
    NSUInteger _resolveLevels[8];
    NSUInteger _resolveSlices[8];
    NSUInteger _renderTargetArrayLength;
    NSUInteger _renderTargetWidth;
    NSUInteger _renderTargetHeight;
    NSUInteger _defaultRasterSampleCount;
    NSUInteger _customSamplePosCount;
    MTLSamplePosition _customSamplePos[NINPIA_MSAA_MAX_SAMPLES];
    NinpiaMTLTexture *_depthTexture;
    NSUInteger _depthLevel;
    NSUInteger _depthSlice;
    MTLLoadAction _depthLoadAction;
    MTLStoreAction _depthStoreAction;
    double _clearDepth;
    NinpiaMTLTexture *_stencilTexture;
    NSUInteger _stencilLevel;
    NSUInteger _stencilSlice;
    MTLLoadAction _stencilLoadAction;
    MTLStoreAction _stencilStoreAction;
    uint32_t _clearStencil;
    std::vector<NinpiaRenderDrawRec> _draws;
    std::vector<NinpiaRenderDrawRec> _expandedDraws;
    NSMutableArray *_usedResources;
    NSMutableArray<NinpiaMTLTexture *> *_usedWriteShadowTextures;
    BOOL _hasIcbExec;
    BOOL _hasPatchDraw;
    BOOL _hasMeshDraw;
    BOOL _hasShadowTex;
    BOOL _hasIOSurfTex;
}
@end

@implementation NinpiaRenderBatch
- (instancetype)init {
    self = [super init];
    if (self) {
        _draws.reserve(4u);
        for (uint32_t i = 0u; i < 8u; ++i) {
            _loadActions[i] = MTLLoadActionDontCare;
            _storeActions[i] = MTLStoreActionStore;
            _clearColors[i] = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        }
        _depthLoadAction = MTLLoadActionDontCare;
        _depthStoreAction = MTLStoreActionStore;
        _clearDepth = 1.0;
        _stencilLoadAction = MTLLoadActionDontCare;
        _stencilStoreAction = MTLStoreActionStore;
        _clearStencil = 0u;
    }
    return self;
}
- (void)ninpiaResetForReuse {
    for (uint32_t i = 0u; i < 8u; ++i) {
        _colorTextures[i] = nil;
        _colorLevels[i] = 0u;
        _colorSlices[i] = 0u;
        _loadActions[i] = MTLLoadActionDontCare;
        _storeActions[i] = MTLStoreActionStore;
        _clearColors[i] = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        _resolveTextures[i] = nil;
        _resolveLevels[i] = 0u;
        _resolveSlices[i] = 0u;
    }
    _renderTargetArrayLength = 0u;
    _renderTargetWidth = 0u;
    _renderTargetHeight = 0u;
    _defaultRasterSampleCount = 0u;
    _customSamplePosCount = 0u;
    memset(_customSamplePos, 0, sizeof(_customSamplePos));
    _depthTexture = nil;
    _depthLevel = 0u;
    _depthSlice = 0u;
    _depthLoadAction = MTLLoadActionDontCare;
    _depthStoreAction = MTLStoreActionStore;
    _clearDepth = 1.0;
    _stencilTexture = nil;
    _stencilLevel = 0u;
    _stencilSlice = 0u;
    _stencilLoadAction = MTLLoadActionDontCare;
    _stencilStoreAction = MTLStoreActionStore;
    _clearStencil = 0u;
    _draws.clear();
    if (_draws.capacity() > 32u) {
        std::vector<NinpiaRenderDrawRec>().swap(_draws);
        _draws.reserve(4u);
    }
    _expandedDraws.clear();
    if (_expandedDraws.capacity() > 32u) {
        std::vector<NinpiaRenderDrawRec>().swap(_expandedDraws);
    }
    [_usedResources removeAllObjects];
    [_usedWriteShadowTextures removeAllObjects];
    _hasIcbExec = NO;
    _hasPatchDraw = NO;
    _hasMeshDraw = NO;
    _hasShadowTex = NO;
    _hasIOSurfTex = NO;
}
@end

typedef NS_ENUM(NSInteger, NinpiaBlitOpKind) {
    NinpiaBlitOpCopyBufToBuf    = 0,
    NinpiaBlitOpCopyTexToBuf    = 1,
    NinpiaBlitOpCopyBufToTex    = 2,
    NinpiaBlitOpCopyTexToTex    = 3,
    NinpiaBlitOpFillBuf         = 4,
    NinpiaBlitOpSyncResource    = 5,
    NinpiaBlitOpGenerateMipmaps = 6,
    NinpiaBlitOpResetIcb        = 7,
    NinpiaBlitOpCopyIcb         = 8,
    NinpiaBlitOpSampleCounters  = 9,
    NinpiaBlitOpResolveCounters = 10,
};

struct NinpiaBlitOpRec {
    NinpiaBlitOpKind _kind = NinpiaBlitOpCopyBufToBuf;
    NinpiaMTLBuffer *_srcBuf = nil;
    NinpiaMTLBuffer *_dstBuf = nil;
    NinpiaMTLTexture *_srcTex = nil;
    NinpiaMTLTexture *_dstTex = nil;
    NinpiaMTLIndirectCommandBuffer *_srcIcb = nil;
    NinpiaMTLIndirectCommandBuffer *_dstIcb = nil;
    NinpiaMTLCounterSampleBuffer *_counterBuf = nil;
    NSUInteger _counterIndex = 0u;
    NSRange _counterRange{};
    BOOL _counterBarrier = NO;
    NSRange _icbRange{};
    NSUInteger _icbDstIndex = 0u;
    NSUInteger _srcOffset = 0u;
    NSUInteger _dstOffset = 0u;
    NSUInteger _size = 0u;
    NSUInteger _srcBPR = 0u;
    NSUInteger _dstBPR = 0u;
    NSUInteger _srcBPI = 0u;
    NSUInteger _dstBPI = 0u;
    NSUInteger _srcSlice = 0u;
    NSUInteger _srcLevel = 0u;
    NSUInteger _dstSlice = 0u;
    NSUInteger _dstLevel = 0u;
    NSUInteger _sliceCount = 0u;
    NSUInteger _levelCount = 0u;
    BOOL _isWholeMipCopy = NO;
    MTLOrigin _srcOrigin{};
    MTLOrigin _dstOrigin{};
    MTLSize _texSize{};
    MTLBlitOption _options = MTLBlitOptionNone;
    uint32_t _fillPattern = 0u;
    BOOL _fillIsPattern4 = NO;
};

@interface NinpiaBlitBatch : NSObject {
  @public
    std::vector<NinpiaBlitOpRec> _ops;
}
- (void)ninpiaResetForReuse;
@end

@implementation NinpiaBlitBatch
- (instancetype)init {
    self = [super init];
    if (self) {
        _ops.reserve(4u);
    }
    return self;
}
- (void)ninpiaResetForReuse {
    _ops.clear();
    if (_ops.capacity() > 32u) {
        std::vector<NinpiaBlitOpRec>().swap(_ops);
        _ops.reserve(4u);
    }
}
@end

@interface NinpiaEventBatch : NSObject {
  @public
    id<MTLEvent> _event;
    uint64_t _value;
    BOOL _isSignal;
}
@end

@implementation NinpiaEventBatch
@end

@interface NinpiaFenceBatch : NSObject {
  @public
    NinpiaMTLFence *_fence;
    uint64_t _waitGen;
    BOOL _isSignal;
    BOOL _dispatched;
}
@end

@implementation NinpiaFenceBatch
- (void)dealloc {
    if (_isSignal && !_dispatched && _fence) {
        [_fence ninpiaAbortSignal];
    }
}
@end

typedef NS_ENUM(NSInteger, NinpiaResourceStateOpKind) {
    NinpiaResourceStateOpUpdateDirect   = 0,
    NinpiaResourceStateOpUpdateIndirect = 1,
    NinpiaResourceStateOpMove           = 2,
};

@interface NinpiaResourceStateOp : NSObject {
  @public
    NinpiaResourceStateOpKind _kind;
    NinpiaMTLTexture *_texture;
    NinpiaMTLTexture *_dstTexture;
    MTLSparseTextureMappingMode _mode;
    MTLRegion _region;
    NSUInteger _mipLevel;
    NSUInteger _slice;
    MTLOrigin _dstOrigin;
    NSUInteger _dstLevel;
    NSUInteger _dstSlice;
    NinpiaMTLBuffer *_indirectBuffer;
    NSUInteger _indirectOffset;
}
@end

@implementation NinpiaResourceStateOp
@end

@interface NinpiaResourceStateBatch : NSObject {
  @public
    NSMutableArray<NinpiaResourceStateOp *> *_ops;
}
@end

@implementation NinpiaResourceStateBatch
- (instancetype)init {
    self = [super init];
    if (self) _ops = [NSMutableArray array];
    return self;
}
@end

enum NinpiaAccelStructOpKind {
    NinpiaDisplayOpBuild = 0,
    NinpiaDisplayOpRefit = 1,
    NinpiaDisplayOpCopy = 2,
    NinpiaDisplayOpWriteCompactedSize = 3,
    NinpiaDisplayOpCopyAndCompact = 4,
};

@interface NinpiaAccelStructOp : NSObject {
  @public
    NinpiaAccelStructOpKind _kind;
    NinpiaMTLAccelerationStructure *_srcAS;
    NinpiaMTLAccelerationStructure *_dstAS;
    MTLAccelerationStructureDescriptor *_descriptor;
    NinpiaMTLBuffer *_scratchBuffer;
    NSUInteger _scratchOffset;
    NinpiaMTLBuffer *_sizeBuffer;
    NSUInteger _sizeOffset;
    MTLDataType _sizeDataType;
}
@end

@implementation NinpiaAccelStructOp
@end

@interface NinpiaAccelStructBatch : NSObject {
  @public
    NSMutableArray<NinpiaAccelStructOp *> *_ops;
    NSMutableArray *_usedResources;
}
@end

@implementation NinpiaAccelStructBatch
- (instancetype)init {
    self = [super init];
    if (self) {
        _ops = [NSMutableArray array];
        _usedResources = [NSMutableArray array];
    }
    return self;
}
@end

static inline uint64_t ninpia_buf_gpu_va(NinpiaMTLBuffer *buf, uint64_t offset)
{
    return buf->_bo->gpu_va + static_cast<uint64_t>(buf->_boOffset) + offset;
}

static inline uint8_t *ninpia_buf_cpu_ptr(NinpiaMTLBuffer *buf)
{
    if (!buf || !buf->_bo) {
        return nullptr;
    }
    if (!buf->_bo->cpu_ptr && !buf->_hostPtr && buf->_device && buf->_device->_dev) {
        (void)ninpia_bo_map_cpu(buf->_device->_dev, buf->_bo);
    }
    void *base = buf->_bo->cpu_ptr ? buf->_bo->cpu_ptr : buf->_hostPtr;
    if (!base) {
        return nullptr;
    }
    return static_cast<uint8_t *>(base) +
           (buf->_bo->cpu_ptr ? static_cast<size_t>(buf->_boOffset) : 0u);
}

static inline bool ninpia_tex_mask_get(const uint32_t mask[NINPIA_GFX_IMAGE_MASK_WORDS], uint32_t idx)
{
    if (!mask || idx >= NINPIA_GFX_MAX_TEX_SLOTS) return false;
    return (mask[idx >> 5] & (1u << (idx & 31u))) != 0u;
}

static inline void ninpia_tex_mask_set(uint32_t mask[NINPIA_GFX_IMAGE_MASK_WORDS], uint32_t idx)
{
    if (!mask || idx >= NINPIA_GFX_MAX_TEX_SLOTS) return;
    mask[idx >> 5] |= (1u << (idx & 31u));
}

static inline bool ninpia_tex_mask_any(const uint32_t mask[NINPIA_GFX_IMAGE_MASK_WORDS])
{
    if (!mask) return false;
    return (mask[0] | mask[1] | mask[2] | mask[3]) != 0u;
}

static inline bool ninpia_tex_mask_eq(const uint32_t a[NINPIA_GFX_IMAGE_MASK_WORDS],
                                   const uint32_t b[NINPIA_GFX_IMAGE_MASK_WORDS])
{
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3];
}

/* Helper: populate bound buffer VA/size slots (0..255 VA, 256..511 size) from compact NinpiaStageSnapshot. */
static int ninpia_populate_buffer_table(NinpiaExecCtx &ctx,
                                     const NinpiaStageSnapshot *snap,
                                     uint64_t *tbl_u64,
                                     uint32_t eff_alloc_bytes) {
    if (!snap || snap->bufMask == 0u) return 0;
    const NinpiaBufEntry *bufs = snap->bufData();
    const uint32_t nb = snap->numBufs();
    const uint8_t *slab = snap->inlineSlab();
    for (uint32_t bi = 0u; bi < nb; ++bi) {
        const NinpiaBufEntry &b = bufs[bi];
        const uint32_t i = b.slot;
        const bool write_va = (i * 8u + 8u <= eff_alloc_bytes);
        const bool write_sz = (NINPIA_RES_TABLE_BUF_SIZE_OFF + i * 8u + 8u <= eff_alloc_bytes);
        if (!write_va && !write_sz) continue;
        switch (b.kind) {
        case NinpiaBufKindInlineSlab: {
            const size_t len = b.inlineLen;
            if (write_va) {
                const size_t alloc_sz = (len > 0u) ? len : 16u;
                void *cpu = nullptr;
                uint64_t va = 0u;
                int rc = ctx.alloc_ring(alloc_sz, 16u, &cpu, &va);
                if (rc != 0) return rc;
                if (len > 0u) {
                    memcpy(cpu, slab + b.inlineOff, len);
                } else {
                    memset(cpu, 0, alloc_sz);
                }
                tbl_u64[i] = ninpia_va_canonical(va);
            }
            if (write_sz) tbl_u64[32u + i] = static_cast<uint64_t>(len);
            break;
        }
        case NinpiaBufKindInlineData: {
            __unsafe_unretained NSData *idata = b.inlineData();
            const size_t len = idata ? idata.length : 0u;
            if (write_va) {
                const size_t alloc_sz = (len > 0u) ? len : 16u;
                void *cpu = nullptr;
                uint64_t va = 0u;
                int rc = ctx.alloc_ring(alloc_sz, 16u, &cpu, &va);
                if (rc != 0) return rc;
                if (len > 0u) {
                    memcpy(cpu, idata.bytes, len);
                } else {
                    memset(cpu, 0, alloc_sz);
                }
                tbl_u64[i] = ninpia_va_canonical(va);
            }
            if (write_sz) tbl_u64[32u + i] = static_cast<uint64_t>(len);
            break;
        }
        case NinpiaBufKindBuffer: {
            __unsafe_unretained NinpiaMTLBuffer *buf = b.buffer();
            const NSUInteger off = b.offset();
            if (!buf || !buf->_bo) break;
            if (off > buf->_length) {
                return EINVAL;
            }
            if (write_va) {
                const uint64_t va = ninpia_buf_gpu_va(buf, static_cast<uint64_t>(off));
                tbl_u64[i] = ninpia_va_canonical(va);
            }
            if (write_sz) {
                tbl_u64[32u + i] = static_cast<uint64_t>(buf->_length - off);
            }
            break;
        }
        case NinpiaBufKindRawVa: {
            if (b.rawGpuVA() != 0ull) {
                if (write_va) tbl_u64[i] = ninpia_va_canonical(b.rawGpuVA());
                if (write_sz) tbl_u64[32u + i] = b.rawGpuSize() ? b.rawGpuSize() : NINPIA_ICB_DEFAULT_RAW_BUF_SIZE;
            }
            break;
        }
        default:
            break;
        }
    }
    return 0;
}

static inline void ninpia_fill_srd_dcc(gfx11_image2d_desc_t *idesc,
                                    NinpiaMTLTexture *tex,
                                    bool allowWriteCompress) {
    if (!idesc || !tex || !tex->_dccEnabled) {
        return;
    }
    idesc->dcc_enabled = true;
    idesc->dcc_meta_va = tex->_dccMetaVA;
    idesc->dcc_meta_alignment = static_cast<uint32_t>(tex->_dccMetaAlign);
    idesc->dcc_pipe_aligned = tex->_dccPipeAligned;
    idesc->dcc_independent_64b = tex->_dccIndep64B;
    idesc->dcc_independent_128b = tex->_dccIndep128B;
    idesc->dcc_max_comp_block = tex->_dccMaxCompBlock;
    idesc->dcc_write_compress_enable = allowWriteCompress;
}

static void ninpia_diag3_log_tex(const char *tag, uint32_t slot, NinpiaMTLTexture *t) {
    if (!t || !ninpia_diag3_budget_take()) return;
    ninpia_diag_log("  %s[%u]=%p res=%llu %lux%lu fmt=%lu swz=%u dcc=%d io=%d/%d bpr=%lu hbpr=%lu bpe=%u mip=%lu+%lu view=%d va=0x%llx",
                 tag, slot, (__bridge const void *)t, (unsigned long long)t->_resId,
                 (unsigned long)t->_width, (unsigned long)t->_height,
                 (unsigned long)t->_pixelFormat, t->_swizzleMode,
                 (int)t->_dccEnabled,
                 (int)(t->_iosurface != nullptr), (int)t->_iosurfaceShadow,
                 (unsigned long)t->_bytesPerRow, (unsigned long)t->_iosurfaceHostBpr,
                 static_cast<unsigned>(t->_bpe),
                 (unsigned long)t->_mipmapLevelCount, (unsigned long)t->_baseMipLevel,
                 (int)(t->_parentTexture != nil),
                 (unsigned long long)t->_gpuVA);
}

static void ninpia_diag3_log_buf(const char *tag, uint32_t slot,
                              const NinpiaBufEntry *b, const uint8_t *slab) {
    if (!b || !ninpia_diag3_budget_take()) return;
    const uint8_t *ptr = nullptr;
    size_t rem = 0u;
    const char *kind = "none";
    NSUInteger off = 0u;
    if (b->kind == NinpiaBufKindInlineSlab) {
        ptr = b->inlineLen ? (slab + b->inlineOff) : nullptr;
        rem = b->inlineLen;
        kind = "inl";
    } else if (b->kind == NinpiaBufKindInlineData && b->inlineData()) {
        NSData *idata = b->inlineData();
        ptr = static_cast<const uint8_t *>(idata.bytes);
        rem = idata.length;
        kind = "inl";
    } else if (b->kind == NinpiaBufKindBuffer && b->buffer() && b->buffer()->_bo &&
               b->offset() <= b->buffer()->_length) {
        NinpiaMTLBuffer *mb = b->buffer();
        off = b->offset();
        rem = static_cast<size_t>(mb->_length - off);
        uint8_t *base = ninpia_buf_cpu_ptr(mb);
        ptr = base ? (base + off) : nullptr;
        kind = "buf";
    }
    char fbuf[384];
    size_t pos = 0u;
    fbuf[0] = '\0';
    if (ptr && rem >= 4u) {
        const size_t nf = (rem / 4u < 16u) ? (rem / 4u) : 16u;
        for (size_t i = 0u; i < nf && pos + 20u < sizeof(fbuf); ++i) {
            float fv = 0.0f;
            memcpy(&fv, ptr + i * 4u, 4u);
            int w = snprintf(fbuf + pos, sizeof(fbuf) - pos, "%s%.4g", (i ? "," : ""), fv);
            if (w <= 0) break;
            pos += (static_cast<size_t>(w) < sizeof(fbuf) - pos) ? static_cast<size_t>(w) : (sizeof(fbuf) - pos - 1u);
        }
    } else {
        snprintf(fbuf, sizeof(fbuf), "%s", ptr ? "" : "<unmapped>");
    }
    ninpia_diag_log("  %s[%u](%s off=%lu len=%zu): f32=[%s]",
                 tag, slot, kind, (unsigned long)off, rem, fbuf);
}

static void ninpia_diag3_log_vtx_sample(NinpiaMTLRenderPipelineState *pso, const NinpiaRenderDrawRec &draw) {
    if (!pso || !pso->_hasVtxDesc || pso->_vtxDesc.num_attrs == 0u || !ninpia_diag3_budget_take()) {
        return;
    }
    char lbuf[320];
    size_t pos = 0u;
    lbuf[0] = '\0';
    for (uint32_t i = 0u; i < pso->_vtxDesc.num_attrs && i < NINPIA_GFX_MAX_VERTEX_ATTRS && pos + 32u < sizeof(lbuf); ++i) {
        const ninpia_vertex_attr_t &a = pso->_vtxDesc.attrs[i];
        int w = snprintf(lbuf + pos, sizeof(lbuf) - pos, "%s%u:b%u@%u/%u:f%d",
                         (i ? " " : ""), a.location, a.buffer_index, a.offset, a.stride, (int)a.format);
        if (w <= 0) break;
        pos += (static_cast<size_t>(w) < sizeof(lbuf) - pos) ? static_cast<size_t>(w) : (sizeof(lbuf) - pos - 1u);
    }
    const NinpiaStageSnapshot *vsSnap = draw.vsState.get();
    auto get_buf_ptr = [&](uint32_t bi, const uint8_t **outPtr, size_t *outRem) {
        *outPtr = nullptr;
        *outRem = 0u;
        if (!vsSnap || bi >= NINPIA_GFX_MAX_BUF_SLOTS) return;
        const NinpiaBufEntry *bb = vsSnap->findBuf(static_cast<uint8_t>(bi));
        if (!bb) return;
        if (bb->kind == NinpiaBufKindInlineSlab) {
            *outPtr = bb->inlineLen ? (vsSnap->inlineSlab() + bb->inlineOff) : nullptr;
            *outRem = bb->inlineLen;
        } else if (bb->kind == NinpiaBufKindInlineData && bb->inlineData()) {
            NSData *idata = bb->inlineData();
            *outPtr = static_cast<const uint8_t *>(idata.bytes);
            *outRem = idata.length;
        } else if (bb->kind == NinpiaBufKindBuffer && bb->buffer() && bb->buffer()->_bo &&
                   bb->offset() <= bb->buffer()->_length) {
            NinpiaMTLBuffer *mb = bb->buffer();
            uint8_t *base = ninpia_buf_cpu_ptr(mb);
            if (base) {
                *outPtr = base + bb->offset();
                *outRem = static_cast<size_t>(mb->_length - bb->offset());
            }
        }
    };
    const ninpia_vertex_attr_t &a0 = pso->_vtxDesc.attrs[0];
    const uint8_t *p0 = nullptr;
    size_t r0 = 0u;
    get_buf_ptr(a0.buffer_index, &p0, &r0);
    char sbuf[320];
    size_t spos = 0u;
    sbuf[0] = '\0';
    const bool a0Float = (a0.format == NINPIA_VTX_FMT_FLOAT2 ||
                          a0.format == NINPIA_VTX_FMT_FLOAT3 ||
                          a0.format == NINPIA_VTX_FMT_FLOAT4);
    const size_t a0Comps = (a0.format == NINPIA_VTX_FMT_FLOAT2) ? 2u : 3u;
    const size_t a0Bytes = a0Comps * 4u;
    const ninpia_vertex_attr_t *a1 = (pso->_vtxDesc.num_attrs > 1u) ? &pso->_vtxDesc.attrs[1] : nullptr;
    const uint8_t *p1 = nullptr;
    size_t r1 = 0u;
    const bool a1Float2 = (a1 && (a1->format == NINPIA_VTX_FMT_FLOAT2 ||
                                  a1->format == NINPIA_VTX_FMT_FLOAT3 ||
                                  a1->format == NINPIA_VTX_FMT_FLOAT4));
    if (a1Float2) {
        get_buf_ptr(a1->buffer_index, &p1, &r1);
    }
    if (p0 && a0Float && a0.stride > 0u) {
        for (uint32_t v = 0u; v < 4u && spos + 48u < sizeof(sbuf); ++v) {
            const uint64_t o0 = static_cast<uint64_t>(v) * a0.stride + a0.offset;
            if (o0 > r0 || a0Bytes > r0 - o0) break;
            float f0[3] = {};
            memcpy(f0, p0 + o0, a0Bytes);
            int w = 0;
            if (a0Comps == 2u) {
                w = snprintf(sbuf + spos, sizeof(sbuf) - spos, "%sv%u(%.3g,%.3g)",
                             (v ? " " : ""), v, f0[0], f0[1]);
            } else {
                w = snprintf(sbuf + spos, sizeof(sbuf) - spos, "%sv%u(%.3g,%.3g,%.3g)",
                             (v ? " " : ""), v, f0[0], f0[1], f0[2]);
            }
            if (w <= 0) break;
            spos += (static_cast<size_t>(w) < sizeof(sbuf) - spos) ? static_cast<size_t>(w) : (sizeof(sbuf) - spos - 1u);
            if (p1 && a1Float2 && a1->stride > 0u) {
                const uint64_t o1 = static_cast<uint64_t>(v) * a1->stride + a1->offset;
                if (o1 <= r1 && 8u <= r1 - o1 && spos + 28u < sizeof(sbuf)) {
                    float f1[2] = {};
                    memcpy(f1, p1 + o1, 8u);
                    int w1 = snprintf(sbuf + spos, sizeof(sbuf) - spos, "t(%.3g,%.3g)", f1[0], f1[1]);
                    if (w1 > 0) {
                        spos += (static_cast<size_t>(w1) < sizeof(sbuf) - spos) ? static_cast<size_t>(w1) : (sizeof(sbuf) - spos - 1u);
                    }
                }
            }
        }
    }
    char ibuf[128];
    ibuf[0] = '\0';
    if (draw.isIndexed && draw.indexBuffer && draw.indexBuffer->_bo &&
        draw.indexBufferOffset <= draw.indexBuffer->_length) {
        uint8_t *ibase = ninpia_buf_cpu_ptr(draw.indexBuffer);
        if (ibase) {
            const uint8_t *ip = ibase + draw.indexBufferOffset;
            const size_t irem = static_cast<size_t>(draw.indexBuffer->_length - draw.indexBufferOffset);
            const size_t isz = (draw.indexType == MTLIndexTypeUInt32) ? 4u : 2u;
            const size_t nmax = (draw.indexCount < 6u) ? draw.indexCount : 6u;
            size_t ipos = 0u;
            for (size_t i = 0u; i < nmax && (i + 1u) * isz <= irem && ipos + 16u < sizeof(ibuf); ++i) {
                uint32_t idxVal = 0u;
                if (isz == 4u) {
                    memcpy(&idxVal, ip + i * 4u, 4u);
                } else {
                    uint16_t u16 = 0u;
                    memcpy(&u16, ip + i * 2u, 2u);
                    idxVal = u16;
                }
                int w = snprintf(ibuf + ipos, sizeof(ibuf) - ipos, "%s%u", (i ? "," : ""), idxVal);
                if (w <= 0) break;
                ipos += (static_cast<size_t>(w) < sizeof(ibuf) - ipos) ? static_cast<size_t>(w) : (sizeof(ibuf) - ipos - 1u);
            }
        }
    }
    ninpia_diag_log("  vtxDesc=[%s] verts=[%s] idx=[%s]", lbuf, sbuf, ibuf);
}

static int ninpia_make_tex_srd_uncached(NinpiaMTLTexture *tex,
                                     bool isWrite,
                                     bool isFbFetch,
                                     NSUInteger fbLevel,
                                     NSUInteger fbSlice,
                                     uint32_t outSrd[8]) {
    if (!tex || tex->_gpuVA == 0u) return EINVAL;

    if (tex->_isDepthStencil) {
        if (isWrite || isFbFetch) {
            return ENOTSUP;
        }
        bool dimOk = false;
        gfx11_img_dim_t dim = ninpia_mtl_tex_type_to_img_dim(tex->_textureType, &dimOk);
        if (!dimOk) {
            return ENOTSUP;
        }
        const bool isStencil = tex->_isStencilView ||
                               (tex->_pixelFormat == MTLPixelFormatStencil8);
        const uint64_t planeVa = isStencil ? tex->_sGpuVA : tex->_zGpuVA;
        if (planeVa == 0u) {
            return EINVAL;
        }
        gfx11_image2d_desc_t idesc{};
        idesc.dim = dim;
        idesc.base_va = planeVa;
        idesc.width = static_cast<uint32_t>(tex->_rootWidth ? tex->_rootWidth : tex->_width);
        idesc.height = static_cast<uint32_t>(tex->_rootHeight ? tex->_rootHeight : tex->_height);
        idesc.depth = 1u;
        idesc.pitch_pixels = 0u;
        idesc.swizzle_mode = isStencil ? tex->_dsLayout.s_swizzle_mode : tex->_dsLayout.z_swizzle_mode;
        idesc.epitch = isStencil ? tex->_dsLayout.s_epitch : tex->_dsLayout.z_epitch;
        idesc.tile_swizzle = 0u;
        if (isStencil) {
            idesc.format = GFX11_FMT_R8_UINT;
        } else if (tex->_dsLayout.z_format == GFX11_DB_Z_16) {
            idesc.format = GFX11_FMT_R16_UNORM;
        } else {
            idesc.format = GFX11_FMT_R32_FLOAT;
        }
        const uint32_t rootLevels = tex->_rootMipmapLevelCount
                                        ? static_cast<uint32_t>(tex->_rootMipmapLevelCount)
                                        : 1u;
        const uint32_t viewLevels = tex->_mipmapLevelCount
                                        ? static_cast<uint32_t>(tex->_mipmapLevelCount)
                                        : 1u;
        idesc.num_levels = rootLevels;
        idesc.base_level = static_cast<uint32_t>(tex->_baseMipLevel);
        idesc.last_level = idesc.base_level + viewLevels - 1u;
        idesc.base_array = static_cast<uint32_t>(tex->_baseArraySlice);
        idesc.array_layers = static_cast<uint32_t>([tex ninpiaTotalSlices]);
        idesc.num_samples = tex->_sampleCount ? static_cast<uint32_t>(tex->_sampleCount) : 1u;
        if (tex->_swizzle.red != MTLTextureSwizzleRed ||
            tex->_swizzle.green != MTLTextureSwizzleGreen ||
            tex->_swizzle.blue != MTLTextureSwizzleBlue ||
            tex->_swizzle.alpha != MTLTextureSwizzleAlpha) {
            idesc.has_swizzle = true;
            idesc.swizzle[0] = ninpia_mtl_swizzle_to_sq_sel(tex->_swizzle.red,   GFX11_SQ_SEL_X);
            idesc.swizzle[1] = ninpia_mtl_swizzle_to_sq_sel(tex->_swizzle.green, GFX11_SQ_SEL_Y);
            idesc.swizzle[2] = ninpia_mtl_swizzle_to_sq_sel(tex->_swizzle.blue,  GFX11_SQ_SEL_Z);
            idesc.swizzle[3] = ninpia_mtl_swizzle_to_sq_sel(tex->_swizzle.alpha, GFX11_SQ_SEL_W);
        }
        int s_rc = gfx11_make_image2d_srd(outSrd, &idesc);
        return (s_rc == 0) ? 0 : -s_rc;
    }

    uint32_t bpe = 0u;
    gfx11_color_format_t gfmt = GFX11_FMT_BGRA8_UNORM;
    bool sampleable = false;
    bool rend = false;
    if (!ninpia_mtl_format_info(tex->_pixelFormat, &bpe, &gfmt, &sampleable, &rend) ||
        !sampleable) {
        return ENOTSUP;
    }
    bool dimOk = false;
    gfx11_img_dim_t dim = ninpia_mtl_tex_type_to_img_dim(tex->_textureType, &dimOk);
    if (!dimOk) {
        return ENOTSUP;
    }
    if (isFbFetch && (dim == GFX11_IMG_DIM_2D_ARRAY || dim == GFX11_IMG_DIM_CUBE ||
                      dim == GFX11_IMG_DIM_CUBE_ARRAY)) {
        dim = GFX11_IMG_DIM_2D;
    }
    gfx11_image2d_desc_t idesc{};
    idesc.dim = dim;
    idesc.format = gfmt;
    idesc.swizzle_mode = tex->_swizzleMode;
    idesc.epitch = tex->_epitch;
    idesc.tile_swizzle = tex->_tileSwizzle;

    if (tex->_swizzleMode != 0u) {
        const uint32_t rootLevels = tex->_rootMipmapLevelCount
                                        ? static_cast<uint32_t>(tex->_rootMipmapLevelCount)
                                        : 1u;
        const uint32_t viewLevels = tex->_mipmapLevelCount
                                        ? static_cast<uint32_t>(tex->_mipmapLevelCount)
                                        : 1u;
        idesc.base_va = [tex ninpiaRootGpuVA];
        idesc.width = static_cast<uint32_t>(tex->_rootWidth ? tex->_rootWidth : tex->_width);
        idesc.height = static_cast<uint32_t>(tex->_rootHeight ? tex->_rootHeight : tex->_height);
        idesc.depth = static_cast<uint32_t>(tex->_rootDepth ? tex->_rootDepth
                                                            : (tex->_depth ? tex->_depth : 1u));
        idesc.pitch_pixels = 0u;
        idesc.num_levels = rootLevels;
        if (isFbFetch) {
            idesc.base_level = static_cast<uint32_t>(tex->_baseMipLevel + fbLevel);
            idesc.last_level = idesc.base_level;
            idesc.base_array = static_cast<uint32_t>(tex->_baseArraySlice + fbSlice);
            idesc.array_layers = 1u;
        } else {
            idesc.base_level = static_cast<uint32_t>(tex->_baseMipLevel);
            idesc.last_level = idesc.base_level + viewLevels - 1u;
            idesc.base_array = static_cast<uint32_t>(tex->_baseArraySlice);
            idesc.array_layers = static_cast<uint32_t>([tex ninpiaTotalSlices]);
        }
        idesc.num_samples = tex->_sampleCount ? static_cast<uint32_t>(tex->_sampleCount) : 1u;
    } else if (tex->_hasColorLayout) {
        const uint32_t rootLevels = tex->_rootMipmapLevelCount
                                        ? static_cast<uint32_t>(tex->_rootMipmapLevelCount)
                                        : 1u;
        const uint32_t viewLevels = tex->_mipmapLevelCount
                                        ? static_cast<uint32_t>(tex->_mipmapLevelCount)
                                        : 1u;
        const uint32_t baseLvl = static_cast<uint32_t>(tex->_baseMipLevel + (isFbFetch ? fbLevel : 0u));
        const NSUInteger baseSlice = tex->_baseArraySlice + (isFbFetch ? fbSlice : 0u);
        const bool isLinearArray = (!isFbFetch) &&
                                   (dim == GFX11_IMG_DIM_1D_ARRAY ||
                                    dim == GFX11_IMG_DIM_2D_ARRAY ||
                                    dim == GFX11_IMG_DIM_CUBE ||
                                    dim == GFX11_IMG_DIM_CUBE_ARRAY);
        if (!isLinearArray && baseLvl > 0u && baseLvl < NINPIA_COLOR_MAX_MIP_LEVELS) {
            const ninpia_color_mip_t &m = tex->_colorLayout.mips[baseLvl];
            uint64_t m_va = tex->_gpuVA;
            if (m.offset != 0u) {
                if (!add_u64_checked([tex ninpiaRootGpuVA], m.offset, &m_va)) {
                    return EINVAL;
                }
                uint64_t slOff = 0u;
                if (baseSlice > 0u) {
                    if (!mul_u64_checked(baseSlice, tex->_sliceBytes, &slOff) ||
                        !add_u64_checked(m_va, slOff, &m_va)) {
                        return EINVAL;
                    }
                }
            }
            idesc.base_va = ninpia_va_canonical(m_va);
            idesc.width = m.width ? m.width : static_cast<uint32_t>(tex->_width);
            idesc.height = m.height ? m.height : static_cast<uint32_t>(tex->_height);
            idesc.depth = m.depth ? m.depth : 1u;
            idesc.pitch_pixels = m.pitch_pixels ? m.pitch_pixels : [tex ninpiaPitchPixels];
            idesc.num_levels = 1u;
            idesc.base_level = 0u;
            idesc.last_level = 0u;
            idesc.base_array = 0u;
            idesc.array_layers = 1u;
        } else if (!isLinearArray && baseSlice > 0u) {
            uint64_t slOff = 0u;
            uint64_t s_va = tex->_gpuVA;
            if (isFbFetch && fbSlice > 0u) {
                if (!mul_u64_checked(fbSlice, tex->_sliceBytes, &slOff) ||
                    !add_u64_checked(tex->_gpuVA, slOff, &s_va)) {
                    return EINVAL;
                }
            }
            idesc.base_va = ninpia_va_canonical(s_va);
            idesc.width = static_cast<uint32_t>(tex->_width);
            idesc.height = static_cast<uint32_t>(tex->_height);
            idesc.depth = static_cast<uint32_t>(tex->_depth ? tex->_depth : 1u);
            idesc.pitch_pixels = [tex ninpiaPitchPixels];
            idesc.num_levels = 1u;
            idesc.base_level = 0u;
            idesc.last_level = 0u;
            idesc.base_array = 0u;
            idesc.array_layers = 1u;
        } else {
            idesc.base_va = [tex ninpiaRootGpuVA];
            idesc.width = static_cast<uint32_t>(tex->_rootWidth ? tex->_rootWidth : tex->_width);
            idesc.height = static_cast<uint32_t>(tex->_rootHeight ? tex->_rootHeight : tex->_height);
            idesc.depth = static_cast<uint32_t>(tex->_rootDepth ? tex->_rootDepth
                                                                : (tex->_depth ? tex->_depth : 1u));
            idesc.pitch_pixels = [tex ninpiaPitchPixels];
            idesc.num_levels = rootLevels;
            idesc.base_level = baseLvl;
            idesc.last_level = isFbFetch ? baseLvl : (baseLvl + viewLevels - 1u);
            idesc.base_array = static_cast<uint32_t>(baseSlice);
            idesc.array_layers = isFbFetch ? 1u : static_cast<uint32_t>([tex ninpiaTotalSlices]);
        }
        idesc.num_samples = tex->_sampleCount ? static_cast<uint32_t>(tex->_sampleCount) : 1u;
    } else {
        /* Legacy linear single-mip 2D/2DArray (incl. IOSurface): exact M7A behavior. */
        idesc.dim = GFX11_IMG_DIM_DEFAULT;
        uint64_t baseVa = tex->_gpuVA;
        if (isFbFetch && fbSlice > 0u) {
            uint64_t slOff = 0u;
            if (!mul_u64_checked(fbSlice, tex->_sliceBytes, &slOff) ||
                !add_u64_checked(baseVa, slOff, &baseVa)) {
                return EINVAL;
            }
        }
        idesc.base_va = ninpia_va_canonical(baseVa);
        idesc.width = static_cast<uint32_t>(tex->_width);
        idesc.height = static_cast<uint32_t>(tex->_height);
        idesc.pitch_pixels = [tex ninpiaPitchPixels];
        idesc.is_array = (!isFbFetch) && (tex->_textureType == MTLTextureType2DArray ||
                                          tex->_textureType == MTLTextureType1DArray);
        if (tex->_textureType == MTLTextureType1D ||
            tex->_textureType == MTLTextureTypeTextureBuffer) {
            idesc.dim = GFX11_IMG_DIM_1D;
            idesc.is_array = false;
            idesc.array_layers = 1u;
            idesc.height = 1u;
        } else if (!isFbFetch && tex->_textureType == MTLTextureType1DArray) {
            idesc.dim = GFX11_IMG_DIM_1D_ARRAY;
            idesc.array_layers = static_cast<uint32_t>(tex->_arrayLength ? tex->_arrayLength : 1u);
        } else {
            idesc.array_layers = isFbFetch ? 1u : static_cast<uint32_t>(tex->_arrayLength);
        }
    }
    if (isWrite) {
        idesc.is_storage = true;
        if (dim == GFX11_IMG_DIM_3D) {
            idesc.uav3d = true;
        }
    } else if (tex->_swizzle.red != MTLTextureSwizzleRed ||
               tex->_swizzle.green != MTLTextureSwizzleGreen ||
               tex->_swizzle.blue != MTLTextureSwizzleBlue ||
               tex->_swizzle.alpha != MTLTextureSwizzleAlpha) {
        idesc.has_swizzle = true;
        idesc.swizzle[0] = ninpia_mtl_swizzle_to_sq_sel(tex->_swizzle.red,   GFX11_SQ_SEL_X);
        idesc.swizzle[1] = ninpia_mtl_swizzle_to_sq_sel(tex->_swizzle.green, GFX11_SQ_SEL_Y);
        idesc.swizzle[2] = ninpia_mtl_swizzle_to_sq_sel(tex->_swizzle.blue,  GFX11_SQ_SEL_Z);
        idesc.swizzle[3] = ninpia_mtl_swizzle_to_sq_sel(tex->_swizzle.alpha, GFX11_SQ_SEL_W);
    }
    ninpia_fill_srd_dcc(&idesc, tex, (!isFbFetch) && isWrite && tex->_dccEnabled);
    int s_rc = gfx11_make_image2d_srd(outSrd, &idesc);
    return (s_rc == 0) ? 0 : -s_rc;
}

/* v77: Check whether tex natively matches its persistent NinpiaIOSurfaceBacking
 * (2D, identical pixelFormat, identity swizzle, non-view, non-DCC, matching gpuVA)
 * so immutable Image SRDs can be shared across ephemeral per-frame NinpiaMTLTexture wrappers. */
static inline bool ninpia_tex_eligible_for_io_backing_srd(NinpiaMTLTexture *tex) {
    if (!tex || !tex->_ioBacking || tex->_parentTexture != nil || tex->_dccEnabled) {
        return false;
    }
    NinpiaIOSurfaceBacking *bk = tex->_ioBacking;
    return tex->_textureType == MTLTextureType2D &&
           tex->_pixelFormat == bk->_pixelFormat &&
           tex->_gpuVA != 0u &&
           tex->_gpuVA == bk->_gpuVA &&
           tex->_swizzle.red == MTLTextureSwizzleRed &&
           tex->_swizzle.green == MTLTextureSwizzleGreen &&
           tex->_swizzle.blue == MTLTextureSwizzleBlue &&
           tex->_swizzle.alpha == MTLTextureSwizzleAlpha;
}

/* M12E + v77: Lock-free immutable Image SRD cache (read & write) on NinpiaMTLTexture
 * backed by a persistent cache on NinpiaIOSurfaceBacking.
 * Turns repeated ninpia_make_tex_srd() calls (including fresh per-frame Chrome/Antigravity
 * IOSurface texture wrappers) into a 32-byte memcpy while validating _gpuVA + rootVA. */
static int ninpia_make_tex_srd(NinpiaMTLTexture *tex,
                            bool isWrite,
                            bool isFbFetch,
                            NSUInteger fbLevel,
                            NSUInteger fbSlice,
                            uint32_t outSrd[8]) {
    if (!tex) return EINVAL;
    const uint64_t curVa = tex->_gpuVA;
    if (curVa == 0u) return EINVAL;
    if (isFbFetch) {
        return ninpia_make_tex_srd_uncached(tex, isWrite, true, fbLevel, fbSlice, outSrd);
    }
    const uint64_t curRootVa = tex->_parentTexture ? [tex ninpiaRootGpuVA] : curVa;
    if (curRootVa == 0u) return EINVAL;
    std::atomic<uint8_t> &st = isWrite ? tex->_cachedWriteSrdState : tex->_cachedReadSrdState;
    std::atomic<uint64_t> &cva = isWrite ? tex->_cachedWriteSrdVa : tex->_cachedReadSrdVa;
    uint64_t &croot = isWrite ? tex->_cachedWriteRootVa : tex->_cachedReadRootVa;
    uint32_t *csrd = isWrite ? tex->_cachedWriteSrd : tex->_cachedReadSrd;
    if (st.load(std::memory_order_acquire) == 2u &&
        cva.load(std::memory_order_acquire) == curVa &&
        croot == curRootVa) {
        memcpy(outSrd, csrd, 32u);
        return 0;
    }
    const bool useIoBackingCache = ninpia_tex_eligible_for_io_backing_srd(tex);
    if (useIoBackingCache) {
        NinpiaIOSurfaceBacking *bk = tex->_ioBacking;
        std::atomic<uint8_t> &bkSt = isWrite ? bk->_cachedWriteSrdState : bk->_cachedReadSrdState;
        uint32_t *bkSrd = isWrite ? bk->_cachedWriteSrd : bk->_cachedReadSrd;
        if (bkSt.load(std::memory_order_acquire) == 2u) {
            memcpy(outSrd, bkSrd, 32u);
            uint8_t exp = 0u;
            if (st.compare_exchange_strong(exp, 1u, std::memory_order_acq_rel)) {
                memcpy(csrd, outSrd, 32u);
                croot = curRootVa;
                cva.store(curVa, std::memory_order_release);
                st.store(2u, std::memory_order_release);
            }
            return 0;
        }
    }
    int rc = ninpia_make_tex_srd_uncached(tex, isWrite, false, 0u, 0u, outSrd);
    if (rc == 0) {
        uint8_t exp = 0u;
        if (st.compare_exchange_strong(exp, 1u, std::memory_order_acq_rel)) {
            memcpy(csrd, outSrd, 32u);
            croot = curRootVa;
            cva.store(curVa, std::memory_order_release);
            st.store(2u, std::memory_order_release);
        }
        if (useIoBackingCache) {
            NinpiaIOSurfaceBacking *bk = tex->_ioBacking;
            std::atomic<uint8_t> &bkSt = isWrite ? bk->_cachedWriteSrdState : bk->_cachedReadSrdState;
            uint32_t *bkSrd = isWrite ? bk->_cachedWriteSrd : bk->_cachedReadSrd;
            uint8_t bkExp = 0u;
            if (bkSt.compare_exchange_strong(bkExp, 1u, std::memory_order_acq_rel)) {
                memcpy(bkSrd, outSrd, 32u);
                bkSt.store(2u, std::memory_order_release);
            }
        }
    }
    return rc;
}

int ninpia_make_tex_srd_for_argbuf(NinpiaMTLTexture *tex, uint32_t outSrd[8]) {
    if (!tex || !outSrd) return EINVAL;
    const bool isWriteOnly =
        ((tex->_usage & MTLTextureUsageShaderWrite) != 0u) &&
        ((tex->_usage & MTLTextureUsageShaderRead) == 0u);
    return ninpia_make_tex_srd(tex, isWriteOnly, /*isFbFetch=*/false, 0u, 0u, outSrd);
}

struct ninpia_tess_info_t {
    uint64_t tess_vb_va;
    uint64_t cp_idx_va;
    uint32_t cp_idx_type;
    uint32_t num_cp_per_patch;
    uint32_t cp_idx_count;
    uint32_t patch_count;
    uint32_t max_tess_verts;
    uint32_t pad[7];
};
static_assert(sizeof(ninpia_tess_info_t) == 64u, "ninpia_tess_info_t must be 64 bytes");

struct ninpia_mesh_info_t {
    uint64_t payload_va;
    uint64_t grid_out_va;
    uint32_t payload_stride;
    uint32_t obj_tg_pos[3];
    uint32_t pad[8];
};
static_assert(sizeof(ninpia_mesh_info_t) == 64u, "ninpia_mesh_info_t must be 64 bytes");

struct NinpiaMeshSubDispatch {
    uint64_t payloadVa;
    uint32_t ox, oy, oz;
    uint32_t mx, my, mz;
};

static inline uint32_t ninpia_compute_eff_res_table_bytes(uint32_t req_alloc_bytes,
                                                       uint32_t num_inline_samplers,
                                                       bool write_attr_srd,
                                                       uint8_t fb_fetch_mask,
                                                       bool write_vtx_strides,
                                                       bool has_tail_aux) {
    uint32_t eff = req_alloc_bytes ? req_alloc_bytes : NINPIA_RES_TABLE_MIN_BYTES;
    if (num_inline_samplers > 0u) {
        const uint32_t n = std::min(num_inline_samplers, NINPIA_GFX_MAX_INLINE_SAMP_SLOTS);
        const uint32_t need = NINPIA_RES_TABLE_INLINE_SAMP_SRD_OFF + n * 16u;
        if (eff < need) eff = need;
    }
    if (write_attr_srd && eff < NINPIA_RES_TABLE_ATTR_SRD_OFF + 16u) {
        eff = NINPIA_RES_TABLE_ATTR_SRD_OFF + 16u;
    }
    if (fb_fetch_mask != 0u) {
        const uint32_t highestMrt = 31u - static_cast<uint32_t>(__builtin_clz(fb_fetch_mask));
        const uint32_t need = NINPIA_RES_TABLE_FBFETCH_SRD_OFF + (highestMrt + 1u) * 32u;
        if (eff < need) eff = need;
    }
    if (write_vtx_strides && eff < NINPIA_RES_TABLE_VTX_STRIDE_OFF + NINPIA_GFX_MAX_BUF_SLOTS * 4u) {
        eff = NINPIA_RES_TABLE_VTX_STRIDE_OFF + NINPIA_GFX_MAX_BUF_SLOTS * 4u;
    }
    if (has_tail_aux) {
        eff = NINPIA_RES_TABLE_MIN_BYTES;
    }
    eff = (eff + 63u) & ~63u;
    if (eff < 64u) eff = 64u;
    if (eff > NINPIA_RES_TABLE_MIN_BYTES) eff = NINPIA_RES_TABLE_MIN_BYTES;
    return eff;
}

static int ninpia_populate_gfx_res_table(NinpiaExecCtx &ctx,
                                      const NinpiaStageSnapshot *snap,
                                      const uint32_t (*inline_samp_srds)[4],
                                      uint32_t num_inline_samplers,
                                      const uint32_t tex_write_mask[NINPIA_GFX_IMAGE_MASK_WORDS],
                                      bool write_attr_srd,
                                      uint64_t attr_ring_va,
                                      uint32_t attr_ring_size,
                                      NinpiaMTLTexture *const fb_fetch_rts[8],
                                      const NSUInteger fb_fetch_levels[8],
                                      const NSUInteger fb_fetch_slices[8],
                                      uint8_t fb_fetch_mask,
                                      bool write_vtx_strides,
                                      uint32_t req_alloc_bytes,
                                      uint32_t req_tex_slots,
                                      uint64_t *out_rtbl_va,
                                      const ninpia_tess_info_t *tess_info = nullptr,
                                      const uint32_t compute_grid_threads[3] = nullptr,
                                      const uint32_t compute_imageblock[4] = nullptr,
                                      const uint32_t compute_dyn_tg_bases[NINPIA_GFX_MAX_BUF_SLOTS] = nullptr,
                                      const uint32_t compute_stage_in[8] = nullptr) {
    const bool has_tail_aux = (tess_info != nullptr || compute_grid_threads != nullptr ||
                               compute_imageblock != nullptr || compute_stage_in != nullptr);
    const uint32_t eff_alloc_bytes = ninpia_compute_eff_res_table_bytes(
        req_alloc_bytes, num_inline_samplers, write_attr_srd, fb_fetch_mask,
        write_vtx_strides || (compute_dyn_tg_bases != nullptr), has_tail_aux);
    uint32_t eff_tex_slots = req_alloc_bytes ? req_tex_slots : NINPIA_GFX_MAX_TEX_SLOTS;
    if (eff_tex_slots > NINPIA_GFX_MAX_TEX_SLOTS) eff_tex_slots = NINPIA_GFX_MAX_TEX_SLOTS;

    void *rtbl_cpu = nullptr;
    uint64_t rtbl_va = 0u;
    int rc = ctx.alloc_ring(eff_alloc_bytes, 64u, &rtbl_cpu, &rtbl_va);
    if (rc != 0) return rc;

    /* v76 + v77: Split-window L1-cached stack staging for resource tables.
     * - Full stack (<=1024 B): all 64 B VS tables and <=16-tex sampler-less tables.
     * - Split stack (v77): textured+sampled PS/CS tables (4624..5632 B with <=16 tex slots)
     *   stage BOTH head [0..head_zero) (<=1024 B) and tail [4608..eff_alloc_bytes) (<=1024 B)
     *   in L1 stack memory, then flush via 2 sequential WC memcpys skipping the 3.5 KiB hole! */
    static_assert(NINPIA_RES_TABLE_MIN_BYTES - NINPIA_RES_TABLE_SAMP_SRD_OFF == 1024u,
                  "tail region fits in 1024B stack window");
    const uint32_t tex_end = NINPIA_RES_TABLE_TEX_SRD_OFF + eff_tex_slots * 32u;
    const uint32_t head_zero = (eff_alloc_bytes < tex_end) ? eff_alloc_bytes : tex_end;
    alignas(16) uint8_t stackHead[1024];
    alignas(16) uint8_t stackTail[1024];
    const bool useFullStack = (eff_alloc_bytes <= sizeof(stackHead));
    const bool useSplitStack =
        (!useFullStack &&
         head_zero <= sizeof(stackHead) &&
         eff_alloc_bytes > NINPIA_RES_TABLE_SAMP_SRD_OFF &&
         (eff_alloc_bytes - NINPIA_RES_TABLE_SAMP_SRD_OFF) <= sizeof(stackTail));
    uint8_t *rtbl_b = (useFullStack || useSplitStack)
                          ? stackHead
                          : static_cast<uint8_t *>(rtbl_cpu);
    const uint32_t tail_bytes = useSplitStack ? (eff_alloc_bytes - NINPIA_RES_TABLE_SAMP_SRD_OFF) : 0u;
    auto tail_ptr = [&](uint32_t off) -> uint8_t * {
        return useSplitStack
                   ? (stackTail + (off - NINPIA_RES_TABLE_SAMP_SRD_OFF))
                   : (rtbl_b + off);
    };
    if (useFullStack) {
        memset(stackHead, 0, eff_alloc_bytes);
    } else if (useSplitStack) {
        memset(stackHead, 0, head_zero);
        memset(stackTail, 0, tail_bytes);
    } else {
        /* Zero ONLY reachable shader regions; skip unused texture hole [512 + tex_slots*32 .. 4608). */
        memset(rtbl_b, 0, head_zero);
        if (eff_alloc_bytes > NINPIA_RES_TABLE_SAMP_SRD_OFF && head_zero < NINPIA_RES_TABLE_SAMP_SRD_OFF) {
            memset(rtbl_b + NINPIA_RES_TABLE_SAMP_SRD_OFF, 0,
                   eff_alloc_bytes - NINPIA_RES_TABLE_SAMP_SRD_OFF);
        } else if (eff_alloc_bytes > head_zero) {
            memset(rtbl_b + head_zero, 0, eff_alloc_bytes - head_zero);
        }
    }

    uint64_t *tbl_u64 = reinterpret_cast<uint64_t *>(rtbl_b);
    if (snap && snap->bufMask != 0u) {
        rc = ninpia_populate_buffer_table(ctx, snap, tbl_u64, useSplitStack ? head_zero : eff_alloc_bytes);
        if (rc != 0) return rc;

        /* Populate dynamic vertex attribute strides (+5440, 32 * uint32_t) ONLY when VS needs them. */
        if (write_vtx_strides && eff_alloc_bytes >= NINPIA_RES_TABLE_VTX_STRIDE_OFF + 4u) {
            uint32_t *vtx_strides = reinterpret_cast<uint32_t *>(tail_ptr(NINPIA_RES_TABLE_VTX_STRIDE_OFF));
            const NinpiaBufEntry *bufs = snap->bufData();
            const uint32_t nb = snap->numBufs();
            for (uint32_t bi = 0u; bi < nb; ++bi) {
                const uint32_t i = bufs[bi].slot;
                if (NINPIA_RES_TABLE_VTX_STRIDE_OFF + (i + 1u) * 4u <= eff_alloc_bytes &&
                    bufs[bi].attributeStride <= UINT32_MAX) {
                    vtx_strides[i] = static_cast<uint32_t>(bufs[bi].attributeStride);
                }
            }
        }
    }

    if (snap && (snap->texMask[0] | snap->texMask[1]) != 0ull) {
        const NinpiaTexEntry *texs = snap->texData();
        const uint32_t nt = snap->numTexs();
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            const uint32_t i = texs[ti].slot;
            __unsafe_unretained NinpiaMTLTexture *tex = texs[ti].tex;
            if (!tex || tex->_gpuVA == 0u) continue;
            if (i < eff_tex_slots &&
                NINPIA_RES_TABLE_TEX_SRD_OFF + (i + 1u) * 32u <= eff_alloc_bytes) {
                const bool isWrite = ninpia_tex_mask_get(tex_write_mask, i);
                uint32_t srd[8] = {};
                rc = ninpia_make_tex_srd(tex, isWrite, /*isFbFetch=*/false, 0u, 0u, srd);
                if (rc != 0) return rc;
                memcpy(rtbl_b + NINPIA_RES_TABLE_TEX_SRD_OFF + static_cast<size_t>(i) * 32u, srd, 32u);
            }
        }
    }

    if (snap && snap->sampMask != 0u && eff_alloc_bytes > NINPIA_RES_TABLE_SAMP_SRD_OFF) {
        const NinpiaSampEntry *samps = snap->sampData();
        const uint32_t ns = snap->numSamps();
        for (uint32_t si = 0u; si < ns; ++si) {
            const uint32_t i = samps[si].slot;
            if (NINPIA_RES_TABLE_SAMP_SRD_OFF + (i + 1u) * 16u > eff_alloc_bytes) continue;
            __unsafe_unretained NinpiaMTLSamplerState *samp = samps[si].samp;
            if (!samp) continue;
            uint32_t ssrd[4];
            memcpy(ssrd, samp->_srd, 16u);
            if ((snap->sampLodMask & (1u << i)) != 0u) {
                const NinpiaSamplerLodClamp *lod = snap->findLod(static_cast<uint8_t>(i));
                if (lod && lod->has) {
                    const uint32_t minL = ninpia_encode_lod_u4_8_cmd(lod->minLod);
                    uint32_t maxL = ninpia_encode_lod_u4_8_cmd(lod->maxLod);
                    if (maxL < minL) maxL = minL;
                    ssrd[1] = (ssrd[1] & ~0x00FFFFFFu) |
                              GFX11_SAMP_W1_MIN_LOD(minL) |
                              GFX11_SAMP_W1_MAX_LOD(maxL);
                }
            }
            memcpy(tail_ptr(NINPIA_RES_TABLE_SAMP_SRD_OFF + i * 16u), ssrd, 16u);
        }
    }

    if (inline_samp_srds && num_inline_samplers > 0u) {
        const uint32_t n = (num_inline_samplers < NINPIA_GFX_MAX_INLINE_SAMP_SLOTS)
                               ? num_inline_samplers
                               : NINPIA_GFX_MAX_INLINE_SAMP_SLOTS;
        memcpy(tail_ptr(NINPIA_RES_TABLE_INLINE_SAMP_SRD_OFF),
               inline_samp_srds,
               static_cast<size_t>(n) * 16u);
    }

    if (write_attr_srd) {
        uint32_t attr_srd[4] = {};
        ninpia_mtl_make_attr_ring_srd(attr_srd, attr_ring_va, attr_ring_size);
        memcpy(tail_ptr(NINPIA_RES_TABLE_ATTR_SRD_OFF), attr_srd, 16u);
    }

    if (fb_fetch_mask != 0u && fb_fetch_rts) {
        uint32_t fm = fb_fetch_mask;
        while (fm) {
            const uint32_t mrt = static_cast<uint32_t>(__builtin_ctz(fm));
            fm &= (fm - 1u);
            __unsafe_unretained NinpiaMTLTexture *fbrt = fb_fetch_rts[mrt];
            if (!fbrt || fbrt->_gpuVA == 0u) return EINVAL;
            uint32_t fsrd[8] = {};
            rc = ninpia_make_tex_srd(fbrt, /*isWrite=*/false, /*isFbFetch=*/true,
                                  fb_fetch_levels ? fb_fetch_levels[mrt] : 0u,
                                  fb_fetch_slices ? fb_fetch_slices[mrt] : 0u,
                                  fsrd);
            if (rc != 0) return rc;
            memcpy(tail_ptr(NINPIA_RES_TABLE_FBFETCH_SRD_OFF + mrt * 32u), fsrd, 32u);
        }
    }

    if (tess_info) {
        memcpy(tail_ptr(NINPIA_RES_TABLE_TESS_INFO_OFF), tess_info, sizeof(*tess_info));
    } else if (compute_stage_in) {
        memcpy(tail_ptr(NINPIA_RES_TABLE_COMPUTE_STAGE_IN_OFF), compute_stage_in, 8u * sizeof(uint32_t));
    }

    if (compute_grid_threads) {
        memcpy(tail_ptr(NINPIA_RES_TABLE_COMPUTE_GRID_OFF), compute_grid_threads, 3u * sizeof(uint32_t));
    }

    if (compute_imageblock) {
        memcpy(tail_ptr(NINPIA_RES_TABLE_IMAGEBLOCK_OFF), compute_imageblock, 4u * sizeof(uint32_t));
    }

    if (compute_dyn_tg_bases && !write_vtx_strides &&
        eff_alloc_bytes >= NINPIA_RES_TABLE_DYN_TG_BASE_OFF + NINPIA_GFX_MAX_BUF_SLOTS * 4u) {
        memcpy(tail_ptr(NINPIA_RES_TABLE_DYN_TG_BASE_OFF), compute_dyn_tg_bases,
               NINPIA_GFX_MAX_BUF_SLOTS * sizeof(uint32_t));
    }

    if (useFullStack) {
        memcpy(rtbl_cpu, stackHead, eff_alloc_bytes);
    } else if (useSplitStack) {
        memcpy(rtbl_cpu, stackHead, head_zero);
        memcpy(static_cast<uint8_t *>(rtbl_cpu) + NINPIA_RES_TABLE_SAMP_SRD_OFF,
               stackTail, tail_bytes);
    }

    *out_rtbl_va = ninpia_va_canonical(rtbl_va);
    return 0;
}

/* --------------------------------------------------------------------------
 * Built-in GPU compute blits for GFX11 tiled Private color textures.
 * Uses raw integer Image SRDs (R8/R16/R32/RG32/RGBA32_UINT) so every color
 * format of bpe in {1, 2, 4, 8, 16} copies bit-exact without gamma/swizzle.
 * -------------------------------------------------------------------------- */
struct NinpiaBlitComputeParams {
    uint32_t width;
    uint32_t height;
    uint32_t src_x;
    uint32_t src_y;
    uint32_t dst_x;
    uint32_t dst_y;
    uint32_t bpr;
    uint32_t pad;
};

static int ninpia_bpe_to_blit_idx(uint64_t bpe, gfx11_color_format_t *outRawFmt) {
    switch (bpe) {
    case 1u:  if (outRawFmt) *outRawFmt = GFX11_FMT_R8_UINT;      return 0;
    case 2u:  if (outRawFmt) *outRawFmt = GFX11_FMT_R16_UINT;     return 1;
    case 4u:  if (outRawFmt) *outRawFmt = GFX11_FMT_R32_UINT;     return 2;
    case 8u:  if (outRawFmt) *outRawFmt = GFX11_FMT_RG32_UINT;    return 3;
    case 16u: if (outRawFmt) *outRawFmt = GFX11_FMT_RGBA32_UINT;  return 4;
    default:  return -1;
    }
}

static pthread_mutex_t gPhxBlitInitLock = PTHREAD_MUTEX_INITIALIZER;

static bool ninpia_ensure_blit_kernels(NinpiaMTLDevice *dev) {
    if (!dev) return false;
    pthread_mutex_lock(&dev->_lock);
    if (dev->_blitInitDone) {
        const bool ok = (dev->_blitT2TPso[2] != nil);
        pthread_mutex_unlock(&dev->_lock);
        return ok;
    }
    pthread_mutex_unlock(&dev->_lock);

    pthread_mutex_lock(&gPhxBlitInitLock);
    pthread_mutex_lock(&dev->_lock);
    if (dev->_blitInitDone) {
        const bool ok = (dev->_blitT2TPso[2] != nil);
        pthread_mutex_unlock(&dev->_lock);
        pthread_mutex_unlock(&gPhxBlitInitLock);
        return ok;
    }
    pthread_mutex_unlock(&dev->_lock);

    /* Load precompiled built-in MTLB directly from memory (zero metalfe / disk writes,
     * works identically inside strict Seatbelt sandboxes like Electron GPU & WebKit GPU). */
    NSData *mtlb = [NSData dataWithBytesNoCopy:const_cast<uint8_t *>(kNinpiaBlitMetallib)
                                        length:sizeof(kNinpiaBlitMetallib)
                                  freeWhenDone:NO];
    NSError *err = nil;
    id<MTLLibrary> lib = [[NinpiaMTLLibrary alloc] initWithDevice:dev mtlbData:mtlb error:&err];
    if (!lib) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("blit kernel library load failed: %s",
                         err ? err.localizedDescription.UTF8String : "nil");
        }
        pthread_mutex_lock(&dev->_lock);
        dev->_blitInitDone = true;
        pthread_mutex_unlock(&dev->_lock);
        pthread_mutex_unlock(&gPhxBlitInitLock);
        return false;
    }
    static const char *kB2TNames[5] = { "b2t_1", "b2t_2", "b2t_4", "b2t_8", "b2t_16" };
    static const char *kT2BNames[5] = { "t2b_1", "t2b_2", "t2b_4", "t2b_8", "t2b_16" };

    id<MTLFunction> t2tFn = [lib newFunctionWithName:@"t2t_u"];
    id<MTLFunction> clrFn = [lib newFunctionWithName:@"clear_u"];
    id<MTLFunction> fillFn = [lib newFunctionWithName:@"fill_u32"];
    id<MTLComputePipelineState> t2tPso = t2tFn ? [dev newComputePipelineStateWithFunction:t2tFn error:&err] : nil;
    id<MTLComputePipelineState> clrPso = clrFn ? [dev newComputePipelineStateWithFunction:clrFn error:&err] : nil;
    id<MTLComputePipelineState> fillPso = fillFn ? [dev newComputePipelineStateWithFunction:fillFn error:&err] : nil;

    id b2t[5] = {}, t2b[5] = {};
    for (int i = 0; i < 5; ++i) {
        id<MTLFunction> fb = [lib newFunctionWithName:[NSString stringWithUTF8String:kB2TNames[i]]];
        id<MTLFunction> ft = [lib newFunctionWithName:[NSString stringWithUTF8String:kT2BNames[i]]];
        b2t[i] = fb ? [dev newComputePipelineStateWithFunction:fb error:&err] : nil;
        t2b[i] = ft ? [dev newComputePipelineStateWithFunction:ft error:&err] : nil;
    }

    const ninpia_compiled_shader_t *fillSh = nullptr;
    uint64_t fillIsaVa = 0ull;
    if (fillPso) {
        NinpiaMTLComputePipelineState *fpso = static_cast<NinpiaMTLComputePipelineState *>(fillPso);
        NSError *varErr = nil;
        if (![fpso ninpiaVariantForWGX:256u y:1u z:1u outShader:&fillSh outIsaVa:&fillIsaVa error:&varErr]) {
            fillSh = nullptr;
            fillIsaVa = 0ull;
        }
    }

    pthread_mutex_lock(&dev->_lock);
    dev->_blitLib = lib;
    for (int i = 0; i < 5; ++i) {
        dev->_blitB2TPso[i] = b2t[i];
        dev->_blitT2BPso[i] = t2b[i];
        dev->_blitT2TPso[i] = t2tPso;
        dev->_blitClearPso[i] = clrPso;
    }
    dev->_blitFillU32Pso = fillPso;
    dev->_blitFillU32Shader = fillSh;
    dev->_blitFillU32IsaVa = fillIsaVa;
    dev->_blitInitDone = true;
    const bool ok = (t2tPso != nil && clrPso != nil && b2t[2] != nil && t2b[2] != nil);
    pthread_mutex_unlock(&dev->_lock);
    pthread_mutex_unlock(&gPhxBlitInitLock);
    return ok;
}

static NinpiaMTLRenderPipelineState *ninpia_ensure_htile_decompress_pso(NinpiaMTLDevice *dev,
                                                                        uint32_t samples) {
    if (!dev) return nil;
    uint32_t idx = 0u;
    switch (samples) {
    case 1u: idx = 0u; break;
    case 2u: idx = 1u; break;
    case 4u: idx = 2u; break;
    case 8u: idx = 3u; break;
    default: return nil;
    }
    pthread_mutex_lock(&dev->_lock);
    id cached = dev->_htileDecompressPso[idx];
    pthread_mutex_unlock(&dev->_lock);
    if (cached) {
        return static_cast<NinpiaMTLRenderPipelineState *>(cached);
    }

    pthread_mutex_lock(&gPhxBlitInitLock);
    pthread_mutex_lock(&dev->_lock);
    cached = dev->_htileDecompressPso[idx];
    id<MTLLibrary> lib = dev->_htileExpandLib;
    pthread_mutex_unlock(&dev->_lock);
    if (cached) {
        pthread_mutex_unlock(&gPhxBlitInitLock);
        return static_cast<NinpiaMTLRenderPipelineState *>(cached);
    }

    NSError *err = nil;
    if (!lib) {
        NSData *mtlb = [NSData dataWithBytesNoCopy:const_cast<uint8_t *>(kNinpiaHtileExpandMetallib)
                                            length:sizeof(kNinpiaHtileExpandMetallib)
                                      freeWhenDone:NO];
        lib = [[NinpiaMTLLibrary alloc] initWithDevice:dev mtlbData:mtlb error:&err];
        if (!lib) {
            if (ninpia_diag_level() >= 1) {
                ninpia_diag_log("htile expand metallib load failed: %s",
                             err ? err.localizedDescription.UTF8String : "nil");
            }
            pthread_mutex_unlock(&gPhxBlitInitLock);
            return nil;
        }
        pthread_mutex_lock(&dev->_lock);
        dev->_htileExpandLib = lib;
        pthread_mutex_unlock(&dev->_lock);
    }

    id<MTLFunction> vsFn = [lib newFunctionWithName:@"ninpia_htile_expand_vs"];
    id<MTLFunction> fsFn = [lib newFunctionWithName:@"ninpia_htile_expand_fs"];
    if (!vsFn || !fsFn) {
        pthread_mutex_unlock(&gPhxBlitInitLock);
        return nil;
    }
    MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
    rpd.vertexFunction = vsFn;
    rpd.fragmentFunction = fsFn;
    rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    rpd.rasterSampleCount = samples;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!pso) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("htile expand PSO compile failed (samples=%u): %s",
                         samples, err ? err.localizedDescription.UTF8String : "nil");
        }
        pthread_mutex_unlock(&gPhxBlitInitLock);
        return nil;
    }
    pthread_mutex_lock(&dev->_lock);
    dev->_htileDecompressPso[idx] = pso;
    pthread_mutex_unlock(&dev->_lock);
    pthread_mutex_unlock(&gPhxBlitInitLock);
    return static_cast<NinpiaMTLRenderPipelineState *>(pso);
}

static int ninpia_emit_htile_decompress(NinpiaMTLDevice *dev,
                                        NinpiaExecCtx &ctx,
                                        NinpiaMTLTexture *tex,
                                        NSString **outErr) {
    if (!dev || !dev->_attrRingBo || !tex || !tex->_htileEnabled || tex->_htileVA == 0ull) {
        return 0;
    }
    NinpiaMTLTexture *root = [tex ninpiaSyncRoot];
    if (!root->_htileInitialized) {
        return 0;
    }
    const uint32_t samples = tex->_sampleCount ? static_cast<uint32_t>(tex->_sampleCount) : 1u;
    NinpiaMTLRenderPipelineState *pso = ninpia_ensure_htile_decompress_pso(dev, samples);
    if (!pso || pso->_vsAlloc.gpu_va == 0ull || pso->_psAlloc.gpu_va == 0ull) {
        if (outErr) *outErr = @"HTILE depth decompress PSO unavailable";
        return EIO;
    }
    const uint32_t w = static_cast<uint32_t>(tex->_rootWidth ? tex->_rootWidth : tex->_width);
    const uint32_t h = static_cast<uint32_t>(tex->_rootHeight ? tex->_rootHeight : tex->_height);

    pm4_cmdbuf_t dcb{};
    uint64_t dib_va = 0ull;
    int rc = ctx.begin_ib_slot(&dcb, &dib_va);
    if (rc != 0) return rc;

    int erc = ctx.emit_leading_acquire_if_needed(&dcb, GFX11_GCR_CNTL_COMPUTE_ALL);
    if (erc == 0) erc = pm4_emit_gfx11_preamble(&dcb);
    if (erc == 0) erc = ctx.emit_gfx_attr_ring(&dcb, dev->_attrRingBo->gpu_va, kNinpiaAttrRingSize);
    if (erc == 0) erc = pm4_emit_gfx11_viewport_scissor(&dcb, w, h, /*flip_y=*/true);
    if (erc == 0) erc = pm4_emit_gfx11_msaa_state_ex(&dcb, samples, nullptr);
    if (erc == 0) erc = pm4_emit_set_context_reg_1(&dcb, GFX11_REG_CB_COLOR_INFO(0u), 0u);
    if (erc == 0) erc = pm4_emit_set_context_reg_1(&dcb, GFX11_REG_CB_TARGET_MASK, 0u);
    if (erc == 0) erc = pm4_emit_set_context_reg_1(&dcb, GFX11_REG_CB_SHADER_MASK, 0u);

    gfx11_depth_target_t dt{};
    dt.z_va = tex->_zGpuVA;
    dt.z_format = tex->_dsLayout.z_format;
    dt.z_swizzle_mode = tex->_dsLayout.z_swizzle_mode;
    if (tex->_dsLayout.s_format != 0u && tex->_sGpuVA != 0ull) {
        dt.s_va = tex->_sGpuVA;
        dt.s_format = tex->_dsLayout.s_format;
        dt.s_swizzle_mode = tex->_dsLayout.s_swizzle_mode;
        dt.s_read_only = true;
    }
    dt.width = w;
    dt.height = h;
    dt.num_samples = samples;
    dt.htile_enabled = true;
    dt.htile_decompress = true;
    dt.htile_va = tex->_htileVA;
    dt.clear_depth = root->_lastClearDepth;
    if (erc == 0) erc = pm4_emit_gfx11_depth_target(&dcb, &dt);

    gfx11_depth_stencil_state_t dsOff{};
    if (erc == 0) erc = pm4_emit_gfx11_depth_stencil_state(&dcb, &dsOff);
    if (erc == 0) erc = pm4_emit_set_context_reg_1(&dcb, GFX11_REG_PA_SU_SC_MODE_CNTL, 0u);
    if (erc == 0) erc = pm4_emit_set_context_reg_1(&dcb, GFX11_REG_PA_CL_CLIP_CNTL, 0u);

    const ninpia_compiled_vs_t *vs = &pso->_vs;
    gfx11_ngg_state_t gs{};
    gs.pgm_va = pso->_vsAlloc.gpu_va;
    gs.pgm_rsrc1 = vs->rsrc1;
    gs.pgm_rsrc2 = vs->rsrc2;
    gs.pgm_rsrc3 = vs->rsrc3;
    gs.pgm_rsrc4 = vs->rsrc4;
    gs.max_vert_out = vs->vgt_gs_max_vert_out;
    gs.ge_max_output_per_subgroup = vs->ge_max_output_per_subgroup;
    gs.ge_ngg_subgrp_cntl = vs->ge_ngg_subgrp_cntl;
    gs.ge_cntl = vs->ge_cntl;
    gs.ge_pc_alloc = vs->ge_pc_alloc;
    gs.pa_cl_vs_out_cntl = vs->pa_cl_vs_out_cntl;
    gs.spi_vs_out_config = vs->spi_vs_out_config;
    gs.spi_shader_pos_format = vs->spi_shader_pos_format;
    gs.vgt_gs_out_prim_type = vs->vgt_gs_out_prim_type;
    gs.wave32 = true;
    gs.passthrough = (!vs->is_mesh && vs->ngg_passthrough);
    gs.passthrough_no_msg = gs.passthrough;

    gfx11_ps_state_t ps_st{};
    ps_st.pgm_va = pso->_psAlloc.gpu_va;
    ps_st.pgm_rsrc1 = pso->_ps.rsrc1;
    ps_st.pgm_rsrc2 = pso->_ps.rsrc2;
    ps_st.pgm_rsrc3 = pso->_ps.rsrc3;
    ps_st.pgm_rsrc4 = pso->_ps.rsrc4;
    ps_st.spi_ps_input_ena = pso->_ps.spi_ps_input_ena;
    ps_st.spi_ps_input_addr = pso->_ps.spi_ps_input_addr;
    ps_st.spi_ps_in_control = pso->_ps.spi_ps_in_control;
    ps_st.spi_shader_z_format = pso->_ps.spi_shader_z_format;
    ps_st.spi_shader_col_format = pso->_ps.spi_shader_col_format;
    ps_st.cb_shader_mask = pso->_ps.cb_shader_mask;
    ps_st.db_shader_control = pso->_ps.db_shader_control;
    ps_st.pa_sc_aa_config = gfx11_pa_sc_aa_config_for_samples_ex(samples, nullptr);

    if (erc == 0) erc = pm4_emit_gfx11_ngg_state(&dcb, &gs);
    if (erc == 0) erc = pm4_emit_gfx11_ps_state(&dcb, &ps_st);
    if (erc == 0) erc = pm4_emit_gfx11_draw_index_auto(&dcb, GFX11_PRIM_TRILIST, 3u, 1u);
    if (erc == 0) erc = ctx.emit_gfx_flush_cb_db(&dcb);
    if (erc != 0) {
        ctx.abandon_ib_slot(dib_va);
        if (outErr) *outErr = [NSString stringWithFormat:@"HTILE decompress PM4 build failed (%d)", erc];
        return -erc;
    }
    snprintf(ctx.cur_ib_tag, sizeof(ctx.cur_ib_tag), "htile_decomp %ux%ux%u", w, h, samples);
    return ctx.submit_async(NINPIA_AMDGPU_HW_IP_GFX, dib_va, &dcb, nullptr);
}

static bool ninpia_format_is_uint(MTLPixelFormat fmt) {
    switch (fmt) {
    case MTLPixelFormatR8Uint:
    case MTLPixelFormatRG8Uint:
    case MTLPixelFormatRGBA8Uint:
    case MTLPixelFormatR16Uint:
    case MTLPixelFormatRG16Uint:
    case MTLPixelFormatRGBA16Uint:
    case MTLPixelFormatR32Uint:
    case MTLPixelFormatRG32Uint:
    case MTLPixelFormatRGBA32Uint:
    case MTLPixelFormatRGB10A2Uint:
        return true;
    default:
        return false;
    }
}

static bool ninpia_format_is_sint(MTLPixelFormat fmt) {
    switch (fmt) {
    case MTLPixelFormatR8Sint:
    case MTLPixelFormatRG8Sint:
    case MTLPixelFormatRGBA8Sint:
    case MTLPixelFormatR16Sint:
    case MTLPixelFormatRG16Sint:
    case MTLPixelFormatRGBA16Sint:
    case MTLPixelFormatR32Sint:
    case MTLPixelFormatRG32Sint:
    case MTLPixelFormatRGBA32Sint:
        return true;
    default:
        return false;
    }
}

static inline int8_t ninpia_clamp_i8(double v) {
    if (std::isnan(v)) return 0;
    if (v <= -128.0) return -128;
    if (v >= 127.0) return 127;
    return static_cast<int8_t>(llround(v));
}

static inline uint8_t ninpia_clamp_u8_raw(double v) {
    if (!(v > 0.0)) return 0u;
    if (v >= 255.0) return 255u;
    return static_cast<uint8_t>(llround(v));
}

static inline int8_t ninpia_clamp_snorm8(double v) {
    if (!(v > -1.0)) return -127;
    if (v >= 1.0) return 127;
    return static_cast<int8_t>(llround(v * 127.0));
}

static inline uint16_t ninpia_clamp_unorm16(double v) {
    if (!(v > 0.0)) return 0u;
    if (v >= 1.0) return 65535u;
    return static_cast<uint16_t>(llround(v * 65535.0));
}

static inline int16_t ninpia_clamp_snorm16(double v) {
    if (!(v > -1.0)) return -32767;
    if (v >= 1.0) return 32767;
    return static_cast<int16_t>(llround(v * 32767.0));
}

static inline uint16_t ninpia_clamp_u16_raw(double v) {
    if (!(v > 0.0)) return 0u;
    if (v >= 65535.0) return 65535u;
    return static_cast<uint16_t>(llround(v));
}

static inline int16_t ninpia_clamp_i16_raw(double v) {
    if (std::isnan(v)) return 0;
    if (v <= -32768.0) return -32768;
    if (v >= 32767.0) return 32767;
    return static_cast<int16_t>(llround(v));
}

static inline uint32_t ninpia_clamp_u32_raw(double v) {
    if (!(v > 0.0)) return 0u;
    if (v >= 4294967295.0) return UINT32_MAX;
    return static_cast<uint32_t>(llround(v));
}

static inline int32_t ninpia_clamp_i32_raw(double v) {
    if (std::isnan(v)) return 0;
    if (v <= -2147483648.0) return INT32_MIN;
    if (v >= 2147483647.0) return INT32_MAX;
    return static_cast<int32_t>(llround(v));
}

static bool ninpia_pack_clear_value(MTLPixelFormat fmt,
                                 MTLClearColor c,
                                 uint32_t bpe,
                                 uint32_t out4[4],
                                 bool *outUniform32,
                                 uint32_t *outFill32) {
    out4[0] = out4[1] = out4[2] = out4[3] = 0u;
    switch (fmt) {
    case MTLPixelFormatBGRA8Unorm:
    case MTLPixelFormatBGRA8Unorm_sRGB:
    case MTLPixelFormatRGBA8Unorm:
    case MTLPixelFormatRGBA8Unorm_sRGB:
    case MTLPixelFormatRGB10A2Unorm:
    case MTLPixelFormatBGR10A2Unorm:
        out4[0] = ninpia_mtl_pack_clear_32(fmt, c);
        break;
    case MTLPixelFormatR8Unorm:
    case MTLPixelFormatA8Unorm:
        out4[0] = ninpia_mtl_clamp_u8(fmt == MTLPixelFormatA8Unorm ? c.alpha : c.red);
        break;
    case MTLPixelFormatR8Unorm_sRGB:
        out4[0] = ninpia_mtl_linear_to_srgb_u8(c.red);
        break;
    case MTLPixelFormatRG8Unorm_sRGB:
        out4[0] = static_cast<uint32_t>(ninpia_mtl_linear_to_srgb_u8(c.red)) |
                  (static_cast<uint32_t>(ninpia_mtl_linear_to_srgb_u8(c.green)) << 8);
        break;
    case MTLPixelFormatRG11B10Float:
        out4[0] = ninpia_pack_r11g11b10f(c.red, c.green, c.blue);
        break;
    case MTLPixelFormatRGB10A2Uint: {
        const uint32_t r10 = std::min<uint32_t>(ninpia_clamp_u32_raw(c.red), 1023u);
        const uint32_t g10 = std::min<uint32_t>(ninpia_clamp_u32_raw(c.green), 1023u);
        const uint32_t b10 = std::min<uint32_t>(ninpia_clamp_u32_raw(c.blue), 1023u);
        const uint32_t a2  = std::min<uint32_t>(ninpia_clamp_u32_raw(c.alpha), 3u);
        out4[0] = (a2 << 30) | (b10 << 20) | (g10 << 10) | r10;
        break;
    }
    case MTLPixelFormatR8Snorm:
        out4[0] = static_cast<uint8_t>(ninpia_clamp_snorm8(c.red));
        break;
    case MTLPixelFormatR8Uint:
        out4[0] = ninpia_clamp_u8_raw(c.red);
        break;
    case MTLPixelFormatR8Sint:
        out4[0] = static_cast<uint8_t>(ninpia_clamp_i8(c.red));
        break;
    case MTLPixelFormatRG8Unorm:
        out4[0] = static_cast<uint32_t>(ninpia_mtl_clamp_u8(c.red)) |
                  (static_cast<uint32_t>(ninpia_mtl_clamp_u8(c.green)) << 8);
        break;
    case MTLPixelFormatRG8Snorm:
        out4[0] = static_cast<uint32_t>(static_cast<uint8_t>(ninpia_clamp_snorm8(c.red))) |
                  (static_cast<uint32_t>(static_cast<uint8_t>(ninpia_clamp_snorm8(c.green))) << 8);
        break;
    case MTLPixelFormatRG8Uint:
        out4[0] = static_cast<uint32_t>(ninpia_clamp_u8_raw(c.red)) |
                  (static_cast<uint32_t>(ninpia_clamp_u8_raw(c.green)) << 8);
        break;
    case MTLPixelFormatRG8Sint:
        out4[0] = static_cast<uint32_t>(static_cast<uint8_t>(ninpia_clamp_i8(c.red))) |
                  (static_cast<uint32_t>(static_cast<uint8_t>(ninpia_clamp_i8(c.green))) << 8);
        break;
    case MTLPixelFormatRGBA8Snorm:
        out4[0] = static_cast<uint32_t>(static_cast<uint8_t>(ninpia_clamp_snorm8(c.red))) |
                  (static_cast<uint32_t>(static_cast<uint8_t>(ninpia_clamp_snorm8(c.green))) << 8) |
                  (static_cast<uint32_t>(static_cast<uint8_t>(ninpia_clamp_snorm8(c.blue))) << 16) |
                  (static_cast<uint32_t>(static_cast<uint8_t>(ninpia_clamp_snorm8(c.alpha))) << 24);
        break;
    case MTLPixelFormatRGBA8Uint:
        out4[0] = static_cast<uint32_t>(ninpia_clamp_u8_raw(c.red)) |
                  (static_cast<uint32_t>(ninpia_clamp_u8_raw(c.green)) << 8) |
                  (static_cast<uint32_t>(ninpia_clamp_u8_raw(c.blue)) << 16) |
                  (static_cast<uint32_t>(ninpia_clamp_u8_raw(c.alpha)) << 24);
        break;
    case MTLPixelFormatRGBA8Sint:
        out4[0] = static_cast<uint32_t>(static_cast<uint8_t>(ninpia_clamp_i8(c.red))) |
                  (static_cast<uint32_t>(static_cast<uint8_t>(ninpia_clamp_i8(c.green))) << 8) |
                  (static_cast<uint32_t>(static_cast<uint8_t>(ninpia_clamp_i8(c.blue))) << 16) |
                  (static_cast<uint32_t>(static_cast<uint8_t>(ninpia_clamp_i8(c.alpha))) << 24);
        break;
    case MTLPixelFormatR16Unorm:
        out4[0] = ninpia_clamp_unorm16(c.red);
        break;
    case MTLPixelFormatR16Snorm:
        out4[0] = static_cast<uint16_t>(ninpia_clamp_snorm16(c.red));
        break;
    case MTLPixelFormatR16Uint:
        out4[0] = ninpia_clamp_u16_raw(c.red);
        break;
    case MTLPixelFormatR16Sint:
        out4[0] = static_cast<uint16_t>(ninpia_clamp_i16_raw(c.red));
        break;
    case MTLPixelFormatR16Float:
        out4[0] = float_to_f16(static_cast<float>(c.red));
        break;
    case MTLPixelFormatRG16Unorm:
        out4[0] = static_cast<uint32_t>(ninpia_clamp_unorm16(c.red)) |
                  (static_cast<uint32_t>(ninpia_clamp_unorm16(c.green)) << 16);
        break;
    case MTLPixelFormatRG16Snorm:
        out4[0] = static_cast<uint32_t>(static_cast<uint16_t>(ninpia_clamp_snorm16(c.red))) |
                  (static_cast<uint32_t>(static_cast<uint16_t>(ninpia_clamp_snorm16(c.green))) << 16);
        break;
    case MTLPixelFormatRG16Uint:
        out4[0] = static_cast<uint32_t>(ninpia_clamp_u16_raw(c.red)) |
                  (static_cast<uint32_t>(ninpia_clamp_u16_raw(c.green)) << 16);
        break;
    case MTLPixelFormatRG16Sint:
        out4[0] = static_cast<uint32_t>(static_cast<uint16_t>(ninpia_clamp_i16_raw(c.red))) |
                  (static_cast<uint32_t>(static_cast<uint16_t>(ninpia_clamp_i16_raw(c.green))) << 16);
        break;
    case MTLPixelFormatRG16Float:
        out4[0] = static_cast<uint32_t>(float_to_f16(static_cast<float>(c.red))) |
                  (static_cast<uint32_t>(float_to_f16(static_cast<float>(c.green))) << 16);
        break;
    case MTLPixelFormatRGBA16Float:
        out4[0] = static_cast<uint32_t>(float_to_f16(static_cast<float>(c.red))) |
                  (static_cast<uint32_t>(float_to_f16(static_cast<float>(c.green))) << 16);
        out4[1] = static_cast<uint32_t>(float_to_f16(static_cast<float>(c.blue))) |
                  (static_cast<uint32_t>(float_to_f16(static_cast<float>(c.alpha))) << 16);
        break;
    case MTLPixelFormatRGBA16Unorm:
        out4[0] = static_cast<uint32_t>(ninpia_clamp_unorm16(c.red)) |
                  (static_cast<uint32_t>(ninpia_clamp_unorm16(c.green)) << 16);
        out4[1] = static_cast<uint32_t>(ninpia_clamp_unorm16(c.blue)) |
                  (static_cast<uint32_t>(ninpia_clamp_unorm16(c.alpha)) << 16);
        break;
    case MTLPixelFormatRGBA16Snorm:
        out4[0] = static_cast<uint32_t>(static_cast<uint16_t>(ninpia_clamp_snorm16(c.red))) |
                  (static_cast<uint32_t>(static_cast<uint16_t>(ninpia_clamp_snorm16(c.green))) << 16);
        out4[1] = static_cast<uint32_t>(static_cast<uint16_t>(ninpia_clamp_snorm16(c.blue))) |
                  (static_cast<uint32_t>(static_cast<uint16_t>(ninpia_clamp_snorm16(c.alpha))) << 16);
        break;
    case MTLPixelFormatRGBA16Uint:
        out4[0] = static_cast<uint32_t>(ninpia_clamp_u16_raw(c.red)) |
                  (static_cast<uint32_t>(ninpia_clamp_u16_raw(c.green)) << 16);
        out4[1] = static_cast<uint32_t>(ninpia_clamp_u16_raw(c.blue)) |
                  (static_cast<uint32_t>(ninpia_clamp_u16_raw(c.alpha)) << 16);
        break;
    case MTLPixelFormatRGBA16Sint:
        out4[0] = static_cast<uint32_t>(static_cast<uint16_t>(ninpia_clamp_i16_raw(c.red))) |
                  (static_cast<uint32_t>(static_cast<uint16_t>(ninpia_clamp_i16_raw(c.green))) << 16);
        out4[1] = static_cast<uint32_t>(static_cast<uint16_t>(ninpia_clamp_i16_raw(c.blue))) |
                  (static_cast<uint32_t>(static_cast<uint16_t>(ninpia_clamp_i16_raw(c.alpha))) << 16);
        break;
    case MTLPixelFormatR32Float:
        out4[0] = fui(static_cast<float>(c.red));
        break;
    case MTLPixelFormatR32Uint:
        out4[0] = ninpia_clamp_u32_raw(c.red);
        break;
    case MTLPixelFormatR32Sint:
        out4[0] = static_cast<uint32_t>(ninpia_clamp_i32_raw(c.red));
        break;
    case MTLPixelFormatRG32Float:
        out4[0] = fui(static_cast<float>(c.red));
        out4[1] = fui(static_cast<float>(c.green));
        break;
    case MTLPixelFormatRG32Uint:
        out4[0] = ninpia_clamp_u32_raw(c.red);
        out4[1] = ninpia_clamp_u32_raw(c.green);
        break;
    case MTLPixelFormatRG32Sint:
        out4[0] = static_cast<uint32_t>(ninpia_clamp_i32_raw(c.red));
        out4[1] = static_cast<uint32_t>(ninpia_clamp_i32_raw(c.green));
        break;
    case MTLPixelFormatRGBA32Float:
        out4[0] = fui(static_cast<float>(c.red));
        out4[1] = fui(static_cast<float>(c.green));
        out4[2] = fui(static_cast<float>(c.blue));
        out4[3] = fui(static_cast<float>(c.alpha));
        break;
    case MTLPixelFormatRGBA32Uint:
        out4[0] = ninpia_clamp_u32_raw(c.red);
        out4[1] = ninpia_clamp_u32_raw(c.green);
        out4[2] = ninpia_clamp_u32_raw(c.blue);
        out4[3] = ninpia_clamp_u32_raw(c.alpha);
        break;
    case MTLPixelFormatRGBA32Sint:
        out4[0] = static_cast<uint32_t>(ninpia_clamp_i32_raw(c.red));
        out4[1] = static_cast<uint32_t>(ninpia_clamp_i32_raw(c.green));
        out4[2] = static_cast<uint32_t>(ninpia_clamp_i32_raw(c.blue));
        out4[3] = static_cast<uint32_t>(ninpia_clamp_i32_raw(c.alpha));
        break;
    default:
        return false;
    }

    if (bpe == 1u) {
        *outFill32 = (out4[0] & 0xFFu) * 0x01010101u;
        *outUniform32 = true;
    } else if (bpe == 2u) {
        *outFill32 = (out4[0] & 0xFFFFu) * 0x00010001u;
        *outUniform32 = true;
    } else if (bpe == 4u) {
        *outFill32 = out4[0];
        *outUniform32 = true;
    } else if (bpe == 8u) {
        *outFill32 = out4[0];
        *outUniform32 = (out4[0] == out4[1]);
    } else if (bpe == 16u) {
        *outFill32 = out4[0];
        *outUniform32 = (out4[0] == out4[1] && out4[0] == out4[2] && out4[0] == out4[3]);
    } else {
        return false;
    }
    return true;
}

struct NinpiaBlitExtParams {
    uint32_t w;
    uint32_t h;
    uint32_t d;
    uint32_t bpr;
    uint32_t bpi;
    uint32_t sx;
    uint32_t sy;
    uint32_t sz;
    uint32_t dx;
    uint32_t dy;
    uint32_t dz;
    uint32_t c0;
    uint32_t c1;
    uint32_t c2;
    uint32_t c3;
    uint32_t src_w;
    uint32_t src_h;
    uint32_t src_d;
    uint32_t pad0;
    uint32_t pad1;
};

static pthread_mutex_t gPhxExtInitLock = PTHREAD_MUTEX_INITIALIZER;

static id ninpia_get_ext_aux_pso(NinpiaMTLDevice *dev, NSString *name) {
    if (!dev || !name) return nil;
    pthread_mutex_lock(&dev->_lock);
    id pso = dev->_extAuxPsos ? dev->_extAuxPsos[name] : nil;
    pthread_mutex_unlock(&dev->_lock);
    return pso;
}

static void ninpia_set_ext_aux_pso(NinpiaMTLDevice *dev, NSString *name, id pso) {
    if (!dev || !name || !pso) return;
    pthread_mutex_lock(&dev->_lock);
    if (!dev->_extAuxPsos) {
        dev->_extAuxPsos = [NSMutableDictionary dictionary];
    }
    dev->_extAuxPsos[name] = pso;
    pthread_mutex_unlock(&dev->_lock);
}

static bool ninpia_ensure_ext_blit_kernels(NinpiaMTLDevice *dev) {
    if (!dev) return false;
    pthread_mutex_lock(&dev->_lock);
    if (dev->_blitExtInitDone) {
        const bool ok = (dev->_blitExtLib != nil && dev->_blitB2T2DAPso[2] != nil);
        pthread_mutex_unlock(&dev->_lock);
        return ok;
    }
    pthread_mutex_unlock(&dev->_lock);

    pthread_mutex_lock(&gPhxExtInitLock);
    pthread_mutex_lock(&dev->_lock);
    if (dev->_blitExtInitDone) {
        const bool ok = (dev->_blitExtLib != nil && dev->_blitB2T2DAPso[2] != nil);
        pthread_mutex_unlock(&dev->_lock);
        pthread_mutex_unlock(&gPhxExtInitLock);
        return ok;
    }
    pthread_mutex_unlock(&dev->_lock);

    /* Load precompiled extended built-in MTLB directly from memory (zero metalfe / disk writes,
     * works identically inside strict Seatbelt sandboxes like Electron GPU & WebKit GPU). */
    NSData *mtlb = [NSData dataWithBytesNoCopy:const_cast<uint8_t *>(kNinpiaBlitExtMetallib)
                                        length:sizeof(kNinpiaBlitExtMetallib)
                                  freeWhenDone:NO];
    NSError *err = nil;
    id<MTLLibrary> lib = [[NinpiaMTLLibrary alloc] initWithDevice:dev mtlbData:mtlb error:&err];
    if (!lib) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("ext blit kernel library load failed: %s",
                         err ? err.localizedDescription.UTF8String : "nil");
        }
        pthread_mutex_lock(&dev->_lock);
        dev->_blitExtInitDone = true;
        pthread_mutex_unlock(&dev->_lock);
        pthread_mutex_unlock(&gPhxExtInitLock);
        return false;
    }

    auto mk = [&](const char *fnName) -> id {
        id<MTLFunction> fn = [lib newFunctionWithName:[NSString stringWithUTF8String:fnName]];
        if (!fn) return nil;
        NSError *pe = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&pe];
        if (!pso && ninpia_diag_level() >= 1) {
            ninpia_diag_log("ext blit PSO %s failed: %s",
                         fnName, pe ? pe.localizedDescription.UTF8String : "nil");
        }
        return pso;
    };

    static const char *kB2T1D[5]  = { "b2t_1d_1",  "b2t_1d_2",  "b2t_1d_4",  "b2t_1d_8",  "b2t_1d_16" };
    static const char *kT2B1D[5]  = { "t2b_1d_1",  "t2b_1d_2",  "t2b_1d_4",  "t2b_1d_8",  "t2b_1d_16" };
    static const char *kB2T1DA[5] = { "b2t_1da_1", "b2t_1da_2", "b2t_1da_4", "b2t_1da_8", "b2t_1da_16" };
    static const char *kT2B1DA[5] = { "t2b_1da_1", "t2b_1da_2", "t2b_1da_4", "t2b_1da_8", "t2b_1da_16" };
    static const char *kB2T2DA[5] = { "b2t_2da_1", "b2t_2da_2", "b2t_2da_4", "b2t_2da_8", "b2t_2da_16" };
    static const char *kT2B2DA[5] = { "t2b_2da_1", "t2b_2da_2", "t2b_2da_4", "t2b_2da_8", "t2b_2da_16" };
    static const char *kB2T3D[5]  = { "b2t_3d_1",  "b2t_3d_2",  "b2t_3d_4",  "b2t_3d_8",  "b2t_3d_16" };
    static const char *kT2B3D[5]  = { "t2b_3d_1",  "t2b_3d_2",  "t2b_3d_4",  "t2b_3d_8",  "t2b_3d_16" };

    id b2t1d[5] = {}, t2b1d[5] = {};
    id b2t1da[5] = {}, t2b1da[5] = {};
    id b2t2da[5] = {}, t2b2da[5] = {};
    id b2t3d[5] = {}, t2b3d[5] = {};
    for (int i = 0; i < 5; ++i) {
        b2t1d[i]  = mk(kB2T1D[i]);
        t2b1d[i]  = mk(kT2B1D[i]);
        b2t1da[i] = mk(kB2T1DA[i]);
        t2b1da[i] = mk(kT2B1DA[i]);
        b2t2da[i] = mk(kB2T2DA[i]);
        t2b2da[i] = mk(kT2B2DA[i]);
        b2t3d[i]  = mk(kB2T3D[i]);
        t2b3d[i]  = mk(kT2B3D[i]);
    }

    id clr1d  = mk("clear_1d_u");
    id clr2da = mk("clear_2da_u");
    id clr3d  = mk("clear_3d_u");
    id gm2d   = mk("genmip_2d");
    id gm2da  = mk("genmip_2da");
    id gm3d   = mk("genmip_3d");
    id resF   = mk("resolve_msaa_f");
    id resU   = mk("resolve_msaa_u");
    id resS   = mk("resolve_msaa_s");

    NSMutableDictionary<NSString *, id> *aux = [NSMutableDictionary dictionary];
    static const char *kAuxNames[] = {
        "t2t_1d", "t2t_1da", "t2t_2da", "t2t_3d",
        "clear_1da_u", "genmip_1d", "genmip_1da",
        "resolve_msaa_f_2da", "resolve_msaa_u_2da", "resolve_msaa_s_2da",
        "t2b_d24_2da", "b2t_d24_2da",
    };
    for (size_t k = 0u; k < sizeof(kAuxNames) / sizeof(kAuxNames[0]); ++k) {
        id p = mk(kAuxNames[k]);
        if (p) {
            aux[[NSString stringWithUTF8String:kAuxNames[k]]] = p;
        }
    }

    pthread_mutex_lock(&dev->_lock);
    if (!dev->_extAuxPsos) {
        dev->_extAuxPsos = [NSMutableDictionary dictionary];
    }
    [dev->_extAuxPsos addEntriesFromDictionary:aux];
    dev->_blitExtLib = lib;
    for (int i = 0; i < 5; ++i) {
        dev->_blitB2T1DPso[i]  = b2t1d[i];
        dev->_blitT2B1DPso[i]  = t2b1d[i];
        dev->_blitB2T1DAPso[i] = b2t1da[i];
        dev->_blitT2B1DAPso[i] = t2b1da[i];
        dev->_blitB2T2DAPso[i] = b2t2da[i];
        dev->_blitT2B2DAPso[i] = t2b2da[i];
        dev->_blitB2T3DPso[i]  = b2t3d[i];
        dev->_blitT2B3DPso[i]  = t2b3d[i];
    }
    dev->_blitClear1DPso       = clr1d;
    dev->_blitClear2DAPso      = clr2da;
    dev->_blitClear3DPso       = clr3d;
    dev->_genMip2DPso          = gm2d;
    dev->_genMip2DAPso         = gm2da;
    dev->_genMip3DPso          = gm3d;
    dev->_resolveMsaaFloatPso  = resF;
    dev->_resolveMsaaUintPso   = resU;
    dev->_resolveMsaaSintPso   = resS;
    dev->_blitExtInitDone      = true;
    const bool ok = (b2t2da[2] != nil && t2b2da[2] != nil && clr2da != nil && gm2d != nil && resF != nil);
    pthread_mutex_unlock(&dev->_lock);
    pthread_mutex_unlock(&gPhxExtInitLock);
    return ok;
}

/* M13D: Per-IB blit compute state & cache-coherency tracker.
 * Deduplicates identical blit PSO state (4..7 dw user_data vs 34 dw full state),
 * emits static thread management ONCE per IB, keeps 2 MiB GL2 hot across chained
 * compute blits (COMPUTE_L1_ONLY), and inserts COMPUTE_ALL only at compute<->CP-DMA
 * boundaries and IB close. */
struct NinpiaBlitIbState {
    uint64_t last_isa_va = 0ull;
    uint32_t last_rsrc1 = 0u;
    uint32_t last_rsrc2 = 0u;
    uint32_t last_rsrc3 = 0u;
    uint32_t last_tgx = 0u;
    uint32_t last_tgy = 0u;
    uint32_t last_tgz = 0u;
    uint32_t last_res_limits = 0u;
    bool emitted_static_mgmt = false;
    bool compute_dirty_l2 = false;
    bool dma_dirty = false;

    void reset() {
        last_isa_va = 0ull;
        last_rsrc1 = 0u;
        last_rsrc2 = 0u;
        last_rsrc3 = 0u;
        last_tgx = 0u;
        last_tgy = 0u;
        last_tgz = 0u;
        last_res_limits = 0u;
        emitted_static_mgmt = false;
        compute_dirty_l2 = false;
        dma_dirty = false;
    }

    bool matches(uint64_t isa_va,
                 uint32_t rsrc1,
                 uint32_t rsrc2,
                 uint32_t rsrc3,
                 uint32_t tgx,
                 uint32_t tgy,
                 uint32_t tgz,
                 uint32_t res_limits) const {
        return last_isa_va != 0ull &&
               last_isa_va == isa_va &&
               last_rsrc1 == rsrc1 &&
               last_rsrc2 == rsrc2 &&
               last_rsrc3 == rsrc3 &&
               last_tgx == tgx &&
               last_tgy == tgy &&
               last_tgz == tgz &&
               last_res_limits == res_limits;
    }

    void record(uint64_t isa_va,
                uint32_t rsrc1,
                uint32_t rsrc2,
                uint32_t rsrc3,
                uint32_t tgx,
                uint32_t tgy,
                uint32_t tgz,
                uint32_t res_limits) {
        last_isa_va = isa_va;
        last_rsrc1 = rsrc1;
        last_rsrc2 = rsrc2;
        last_rsrc3 = rsrc3;
        last_tgx = tgx;
        last_tgy = tgy;
        last_tgz = tgz;
        last_res_limits = res_limits;
        emitted_static_mgmt = true;
    }
};

static inline uint32_t ninpia_blit_rtbl_bytes(const ninpia_compiled_shader_t *sh,
                                           bool hasTex0, bool hasTex1) {
    const uint32_t minB = hasTex1 ? (NINPIA_RES_TABLE_TEX_SRD_OFF + 64u)
                                  : (hasTex0 ? (NINPIA_RES_TABLE_TEX_SRD_OFF + 32u) : 320u);
    uint32_t req = (sh && sh->res_table_bytes > 0u)
                       ? static_cast<uint32_t>(sh->res_table_bytes)
                       : NINPIA_RES_TABLE_MIN_BYTES;
    if (req < minB) req = minB;
    req = (req + 63u) & ~63u;
    if (req > NINPIA_RES_TABLE_MIN_BYTES) req = NINPIA_RES_TABLE_MIN_BYTES;
    return req;
}

static int ninpia_emit_blit_compute_dispatch_ex(NinpiaExecCtx &ctx,
                                             pm4_cmdbuf_t *cb,
                                             NinpiaMTLComputePipelineState *pso,
                                             const NinpiaBlitExtParams &params,
                                             uint32_t tgX, uint32_t tgY, uint32_t tgZ,
                                             uint32_t gridX, uint32_t gridY, uint32_t gridZ,
                                             uint64_t bufVa,
                                             uint64_t bufLen,
                                             const gfx11_image2d_desc_t *tex0Desc,
                                             const gfx11_image2d_desc_t *tex1Desc,
                                             uint32_t acquireGcrCntl,
                                             NinpiaBlitIbState *bst) {
    if (!pso || tgX == 0u || tgY == 0u || tgZ == 0u ||
        gridX == 0u || gridY == 0u || gridZ == 0u) {
        return EINVAL;
    }
    if (cb->cap_dw - cb->len_dw < 136u) return ENOBUFS;

    const ninpia_compiled_shader_t *sh = nullptr;
    uint64_t isa_va = 0ull;
    NSError *varErr = nil;
    if (![pso ninpiaVariantForWGX:tgX y:tgY z:tgZ outShader:&sh outIsaVa:&isa_va error:&varErr] ||
        !sh || isa_va == 0ull) {
        return EIO;
    }

    void *paramCpu = nullptr;
    uint64_t paramVa = 0u;
    int rc = ctx.alloc_ring(sizeof(params), 16u, &paramCpu, &paramVa);
    if (rc != 0) return rc;
    memcpy(paramCpu, &params, sizeof(params));

    const uint32_t effRtblBytes = ninpia_blit_rtbl_bytes(sh, tex0Desc != nullptr, tex1Desc != nullptr);
    void *rtblCpu = nullptr;
    uint64_t rtblVa = 0u;
    rc = ctx.alloc_ring(effRtblBytes, 64u, &rtblCpu, &rtblVa);
    if (rc != 0) return rc;
    alignas(16) uint8_t stackRtbl[1024];
    const bool useStackRtbl = (effRtblBytes <= sizeof(stackRtbl));
    uint8_t *rb = useStackRtbl ? stackRtbl : static_cast<uint8_t *>(rtblCpu);
    memset(rb, 0, effRtblBytes);

    uint64_t *tbl64 = reinterpret_cast<uint64_t *>(rb);
    tbl64[0] = ninpia_va_canonical(paramVa);
    tbl64[32] = sizeof(params);
    if (bufVa != 0u && bufLen > 0u) {
        tbl64[1] = ninpia_va_canonical(bufVa);
        tbl64[33] = bufLen;
    }
    if (tex0Desc) {
        uint32_t srd[8] = {};
        int sr = gfx11_make_image2d_srd(srd, tex0Desc);
        if (sr != 0) {
            if (ninpia_diag_level() >= 1) {
                ninpia_diag_log("blit_ex tex0 SRD failed rc=%d dim=%u fmt=%u %ux%u swz=%u dcc=%d mips=%u base=%u layers=%u",
                             sr, (unsigned)tex0Desc->dim, (unsigned)tex0Desc->format,
                             tex0Desc->width, tex0Desc->height, tex0Desc->swizzle_mode,
                             (int)tex0Desc->dcc_enabled, tex0Desc->num_levels,
                             tex0Desc->base_array, tex0Desc->array_layers);
            }
            return -sr;
        }
        memcpy(rb + NINPIA_RES_TABLE_TEX_SRD_OFF, srd, 32u);
    }
    if (tex1Desc) {
        uint32_t srd[8] = {};
        int sr = gfx11_make_image2d_srd(srd, tex1Desc);
        if (sr != 0) {
            if (ninpia_diag_level() >= 1) {
                ninpia_diag_log("blit_ex tex1 SRD failed rc=%d dim=%u fmt=%u %ux%u swz=%u dcc=%d mips=%u base=%u layers=%u",
                             sr, (unsigned)tex1Desc->dim, (unsigned)tex1Desc->format,
                             tex1Desc->width, tex1Desc->height, tex1Desc->swizzle_mode,
                             (int)tex1Desc->dcc_enabled, tex1Desc->num_levels,
                             tex1Desc->base_array, tex1Desc->array_layers);
            }
            return -sr;
        }
        memcpy(rb + NINPIA_RES_TABLE_TEX_SRD_OFF + 32u, srd, 32u);
    }
    if (useStackRtbl) {
        memcpy(rtblCpu, stackRtbl, effRtblBytes);
    }

    int erc = 0;
    if (bst && bst->dma_dirty) {
        erc = pm4_emit_acquire_mem_gfx11(cb, GFX11_GCR_CNTL_COMPUTE_ALL);
        if (erc != 0) return -erc;
        bst->dma_dirty = false;
        bst->compute_dirty_l2 = false;
    }

    uint32_t ud[5] = {};
    ud[0] = static_cast<uint32_t>(ninpia_va_canonical(rtblVa) & 0xFFFFFFFFu);
    ud[1] = static_cast<uint32_t>(ninpia_va_canonical(rtblVa) >> 32);
    uint32_t numUd = 2u;
    if (sh->user_sgpr_count >= 5u) {
        ud[2] = gridX;
        ud[3] = gridY;
        ud[4] = gridZ;
        numUd = 5u;
    }

    const uint32_t resLimits = gfx11_compute_resource_limits(tgX * tgY * tgZ, sh->wave_size);
    const bool sameState = (bst != nullptr &&
                            bst->matches(isa_va, sh->rsrc1, sh->rsrc2, sh->rsrc3,
                                         tgX, tgY, tgZ, resLimits));
    if (sameState) {
        erc = pm4_emit_compute_user_data(cb, ud, numUd);
    } else {
        gfx11_compute_state_t cst{};
        cst.pgm_va = isa_va;
        cst.pgm_rsrc1 = sh->rsrc1;
        cst.pgm_rsrc2 = sh->rsrc2;
        cst.pgm_rsrc3 = sh->rsrc3;
        cst.num_thread_x = tgX;
        cst.num_thread_y = tgY;
        cst.num_thread_z = tgZ;
        cst.resource_limits = resLimits;
        cst.emit_static_mgmt = !(bst && bst->emitted_static_mgmt);
        cst.cu_en_se0 = 0xFFFFFFFFu;
        memcpy(cst.user_data, ud, numUd * sizeof(uint32_t));
        cst.num_user_data = numUd;
        erc = pm4_emit_compute_state(cb, &cst);
        if (erc == 0 && bst) {
            bst->record(isa_va, sh->rsrc1, sh->rsrc2, sh->rsrc3,
                        tgX, tgY, tgZ, resLimits);
        }
    }

    uint32_t blitInit = GFX11_TEST_KERNEL_DISPATCH_INITIATOR;
    if (sh->wave_size == 64u) {
        blitInit &= ~GFX11_CDI_CS_W32_EN;
    }
    if (erc == 0) erc = pm4_emit_dispatch_direct(cb, gridX, gridY, gridZ, blitInit);
    if (erc == 0) erc = pm4_emit_cs_partial_flush(cb);
    if (erc == 0) erc = pm4_emit_acquire_mem_gfx11(cb, acquireGcrCntl);
    if (erc == 0 && bst) {
        bst->compute_dirty_l2 = ((acquireGcrCntl & GFX11_GCR_GL2_WB) == 0u);
    }
    return (erc == 0) ? 0 : -erc;
}

static inline bool ninpia_compute_clear_disabled(void) {
    static const bool sNoComputeClear =
        (getenv("NINPIA_NO_COMPUTE_CLEAR") != nullptr && atoi(getenv("NINPIA_NO_COMPUTE_CLEAR")) != 0);
    return sNoComputeClear;
}

/* v74: 12-CU parallel compute linear 32-bit fill (16B vectorized uint4 stores when
 * 16B-aligned, 4B scalar fallback otherwise). Replaces 700-2,650 32 KiB CP_DMA
 * packet chains & IB rollovers on >=64 KiB 4x MSAA Color, Depth, Stencil, RGBA16F,
 * large DCC metadata, Blit fillBuffer, and ICB resets.
 * Returns 0 on success, EAGAIN if ineligible (caller falls back to dma_fill_chunked),
 * or a positive errno on hard failure. */
static int ninpia_try_compute_fill_u32(NinpiaExecCtx &ctx,
                                    NinpiaMTLDevice *dev,
                                    pm4_cmdbuf_t *cb,
                                    uint64_t dst_va,
                                    uint32_t fill_val,
                                    uint64_t byte_count,
                                    uint32_t acquireGcrCntl,
                                    NinpiaBlitIbState *bst) {
    if (ninpia_compute_clear_disabled() ||
        byte_count < 65536ull ||
        byte_count > 0xFFFF0000ull ||
        (dst_va & 3ull) != 0ull ||
        (byte_count & 3ull) != 0ull ||
        !dev || !cb) {
        return EAGAIN;
    }
    if (!ninpia_ensure_blit_kernels(dev) || !dev->_blitFillU32Pso) {
        return EAGAIN;
    }
    if (cb->cap_dw - cb->len_dw < 140u) {
        return ENOBUFS;
    }
    const uint32_t tgX = 256u, tgY = 1u, tgZ = 1u;
    const ninpia_compiled_shader_t *sh = dev->_blitFillU32Shader;
    uint64_t isa_va = dev->_blitFillU32IsaVa;
    if (!sh || isa_va == 0ull) {
        NinpiaMTLComputePipelineState *pso =
            static_cast<NinpiaMTLComputePipelineState *>(dev->_blitFillU32Pso);
        NSError *varErr = nil;
        if (![pso ninpiaVariantForWGX:tgX y:tgY z:tgZ outShader:&sh outIsaVa:&isa_va error:&varErr] ||
            !sh || isa_va == 0ull) {
            return EAGAIN;
        }
    }

    const uint32_t totalDwords = static_cast<uint32_t>(byte_count >> 2);
    const uint32_t vec4Count = ((dst_va & 15ull) == 0ull) ? (totalDwords >> 2) : 0u;
    const uint32_t workItems = (vec4Count > 0u) ? vec4Count : totalDwords;
    uint32_t gridX = (workItems + tgX - 1u) / tgX;
    if (gridX == 0u) gridX = 1u;
    if (gridX > 4096u) gridX = 4096u;
    const uint32_t stride = gridX * tgX;

    NinpiaBlitComputeParams params{};
    params.width  = totalDwords;
    params.height = fill_val;
    params.src_x  = vec4Count;
    params.src_y  = stride;

    void *paramCpu = nullptr;
    uint64_t paramVa = 0u;
    int rc = ctx.alloc_ring(sizeof(params), 16u, &paramCpu, &paramVa);
    if (rc != 0) return rc;
    memcpy(paramCpu, &params, sizeof(params));

    const uint32_t effRtblBytes = ninpia_blit_rtbl_bytes(sh, false, false);
    void *rtblCpu = nullptr;
    uint64_t rtblVa = 0u;
    rc = ctx.alloc_ring(effRtblBytes, 64u, &rtblCpu, &rtblVa);
    if (rc != 0) return rc;
    alignas(16) uint8_t stackRtbl[1024];
    const bool useStackRtbl = (effRtblBytes <= sizeof(stackRtbl));
    uint8_t *rb = useStackRtbl ? stackRtbl : static_cast<uint8_t *>(rtblCpu);
    memset(rb, 0, effRtblBytes);

    uint64_t *tbl64 = reinterpret_cast<uint64_t *>(rb);
    tbl64[0]  = ninpia_va_canonical(paramVa);
    tbl64[32] = sizeof(params);
    tbl64[1]  = ninpia_va_canonical(dst_va);
    tbl64[33] = byte_count;
    if (useStackRtbl) {
        memcpy(rtblCpu, stackRtbl, effRtblBytes);
    }

    int erc = 0;
    if (bst && bst->dma_dirty) {
        erc = pm4_emit_acquire_mem_gfx11(cb, GFX11_GCR_CNTL_COMPUTE_ALL);
        if (erc != 0) return -erc;
        bst->dma_dirty = false;
        bst->compute_dirty_l2 = false;
    }

    uint32_t ud[5] = {};
    ud[0] = static_cast<uint32_t>(ninpia_va_canonical(rtblVa) & 0xFFFFFFFFu);
    ud[1] = static_cast<uint32_t>(ninpia_va_canonical(rtblVa) >> 32);
    uint32_t numUd = 2u;
    if (sh->user_sgpr_count >= 5u) {
        ud[2] = gridX;
        ud[3] = 1u;
        ud[4] = 1u;
        numUd = 5u;
    }

    const uint32_t resLimits = gfx11_compute_resource_limits(tgX * tgY * tgZ, sh->wave_size);
    const bool sameState = (bst != nullptr &&
                            bst->matches(isa_va, sh->rsrc1, sh->rsrc2, sh->rsrc3,
                                         tgX, tgY, tgZ, resLimits));
    if (sameState) {
        erc = pm4_emit_compute_user_data(cb, ud, numUd);
    } else {
        gfx11_compute_state_t cst{};
        cst.pgm_va = isa_va;
        cst.pgm_rsrc1 = sh->rsrc1;
        cst.pgm_rsrc2 = sh->rsrc2;
        cst.pgm_rsrc3 = sh->rsrc3;
        cst.num_thread_x = tgX;
        cst.num_thread_y = tgY;
        cst.num_thread_z = tgZ;
        cst.resource_limits = resLimits;
        cst.emit_static_mgmt = !(bst && bst->emitted_static_mgmt);
        cst.cu_en_se0 = 0xFFFFFFFFu;
        memcpy(cst.user_data, ud, numUd * sizeof(uint32_t));
        cst.num_user_data = numUd;
        erc = pm4_emit_compute_state(cb, &cst);
        if (erc == 0 && bst) {
            bst->record(isa_va, sh->rsrc1, sh->rsrc2, sh->rsrc3,
                        tgX, tgY, tgZ, resLimits);
        }
    }

    uint32_t blitInit = GFX11_TEST_KERNEL_DISPATCH_INITIATOR;
    if (sh->wave_size == 64u) {
        blitInit &= ~GFX11_CDI_CS_W32_EN;
    }
    if (erc == 0) erc = pm4_emit_dispatch_direct(cb, gridX, 1u, 1u, blitInit);
    if (erc == 0) erc = pm4_emit_cs_partial_flush(cb);
    if (erc == 0) erc = pm4_emit_acquire_mem_gfx11(cb, acquireGcrCntl);
    if (erc == 0 && bst) {
        bst->compute_dirty_l2 = ((acquireGcrCntl & GFX11_GCR_GL2_WB) == 0u);
    }
    return (erc == 0) ? 0 : -erc;
}

static void ninpia_fill_ext_tex_desc(gfx11_image2d_desc_t *out,
                                  NinpiaMTLTexture *tex,
                                  gfx11_img_dim_t dim,
                                  gfx11_color_format_t fmt,
                                  NSUInteger absLevel,
                                  NSUInteger absSlice,
                                  NSUInteger numSlices,
                                  bool isWrite) {
    memset(out, 0, sizeof(*out));
    out->dim = dim;
    out->format = fmt;
    out->swizzle_mode = tex->_swizzleMode;
    out->epitch = tex->_epitch;
    out->tile_swizzle = tex->_tileSwizzle;

    if (tex->_swizzleMode != 0u) {
        const uint32_t rootLevels = tex->_rootMipmapLevelCount
                                        ? static_cast<uint32_t>(tex->_rootMipmapLevelCount)
                                        : 1u;
        out->base_va = [tex ninpiaRootGpuVA];
        out->width = static_cast<uint32_t>(tex->_rootWidth ? tex->_rootWidth : tex->_width);
        out->height = static_cast<uint32_t>(tex->_rootHeight ? tex->_rootHeight : tex->_height);
        out->depth = static_cast<uint32_t>(tex->_rootDepth ? tex->_rootDepth
                                                           : (tex->_depth ? tex->_depth : 1u));
        out->pitch_pixels = 0u;
        out->num_levels = rootLevels;
        out->base_level = static_cast<uint32_t>(absLevel);
        out->last_level = static_cast<uint32_t>(absLevel);
        if (dim == GFX11_IMG_DIM_3D) {
            out->base_array = 0u;
            out->array_layers = 1u;
            out->uav3d = isWrite;
        } else if (dim == GFX11_IMG_DIM_1D_ARRAY || dim == GFX11_IMG_DIM_2D_ARRAY) {
            out->base_array = static_cast<uint32_t>(absSlice);
            out->array_layers = static_cast<uint32_t>(numSlices ? numSlices : 1u);
            out->is_storage = true;
        } else {
            out->base_array = 0u;
            out->array_layers = 1u;
        }
        out->num_samples = tex->_sampleCount ? static_cast<uint32_t>(tex->_sampleCount) : 1u;
    } else {
        uint64_t va = [tex ninpiaRootGpuVA];
        uint32_t w = static_cast<uint32_t>(tex->_width);
        uint32_t h = static_cast<uint32_t>(tex->_height);
        uint32_t pitchPx = [tex ninpiaPitchPixels];
        if (dim == GFX11_IMG_DIM_1D_ARRAY || dim == GFX11_IMG_DIM_2D_ARRAY) {
            out->base_va = va;
            out->width = static_cast<uint32_t>(tex->_rootWidth ? tex->_rootWidth : tex->_width);
            out->height = static_cast<uint32_t>(tex->_rootHeight ? tex->_rootHeight : tex->_height);
            out->depth = 1u;
            out->pitch_pixels = pitchPx;
            out->base_array = static_cast<uint32_t>(absSlice);
            out->array_layers = static_cast<uint32_t>(numSlices ? numSlices : 1u);
            out->num_levels = 1u;
            out->base_level = 0u;
            out->last_level = 0u;
            out->is_storage = true;
        } else {
            if (tex->_hasColorLayout && absLevel < NINPIA_COLOR_MAX_MIP_LEVELS) {
                const ninpia_color_mip_t &m = tex->_colorLayout.mips[absLevel];
                va += m.offset;
                if (m.width) w = m.width;
                if (m.height) h = m.height;
                if (m.pitch_pixels) pitchPx = m.pitch_pixels;
            }
            if (absSlice > 0u) {
                va += static_cast<uint64_t>(absSlice) * static_cast<uint64_t>(tex->_sliceBytes);
            }
            out->base_va = ninpia_va_canonical(va);
            out->width = w;
            out->height = h;
            out->depth = 1u;
            out->pitch_pixels = pitchPx;
            out->num_levels = 1u;
            out->base_level = 0u;
            out->last_level = 0u;
            out->base_array = 0u;
            out->array_layers = 1u;
        }
        out->num_samples = 1u;
    }
    ninpia_fill_srd_dcc(out, tex, isWrite && tex->_dccEnabled);
}

static bool ninpia_fill_ds_plane_desc(gfx11_image2d_desc_t *out,
                                   NinpiaMTLTexture *tex,
                                   bool isStencilPlane,
                                   gfx11_color_format_t rawFmt,
                                   NSUInteger absLevel,
                                   NSUInteger absSlice,
                                   NSUInteger numSlices,
                                   bool isWrite) {
    if (!out || !tex || !tex->_isDepthStencil) return false;
    const uint64_t planeVa = isStencilPlane ? tex->_sGpuVA : tex->_zGpuVA;
    if (planeVa == 0u) return false;
    memset(out, 0, sizeof(*out));
    out->dim = GFX11_IMG_DIM_2D_ARRAY;
    out->format = rawFmt;
    out->base_va = planeVa;
    out->width = static_cast<uint32_t>(tex->_rootWidth ? tex->_rootWidth : tex->_width);
    out->height = static_cast<uint32_t>(tex->_rootHeight ? tex->_rootHeight : tex->_height);
    out->depth = 1u;
    out->pitch_pixels = 0u;
    out->swizzle_mode = isStencilPlane ? tex->_dsLayout.s_swizzle_mode : tex->_dsLayout.z_swizzle_mode;
    out->epitch = isStencilPlane ? tex->_dsLayout.s_epitch : tex->_dsLayout.z_epitch;
    out->tile_swizzle = 0u;
    const uint32_t rootLevels = tex->_rootMipmapLevelCount
                                    ? static_cast<uint32_t>(tex->_rootMipmapLevelCount)
                                    : 1u;
    out->num_levels = rootLevels;
    out->base_level = static_cast<uint32_t>(absLevel);
    out->last_level = static_cast<uint32_t>(absLevel);
    out->base_array = static_cast<uint32_t>(absSlice);
    out->array_layers = static_cast<uint32_t>(numSlices ? numSlices : 1u);
    out->num_samples = tex->_sampleCount ? static_cast<uint32_t>(tex->_sampleCount) : 1u;
    out->is_storage = isWrite || true;
    return true;
}

static bool ninpia_fill_bc_nbc_tex_desc(NinpiaMTLDevice *dev,
                                     gfx11_image2d_desc_t *out,
                                     NinpiaMTLTexture *tex,
                                     NSUInteger absLevel,
                                     NSUInteger absSlice,
                                     bool isWrite,
                                     gfx11_color_format_t *outRawFmt) {
    if (!dev || !out || !tex || !tex->_isBC || tex->_swizzleMode == 0u) return false;
    bool dimOk = false;
    const ninpia_tex_dim_t pdim = ninpia_mtl_tex_type_to_dim(tex->_textureType, &dimOk);
    if (!dimOk) return false;
    const struct phxn_info *info = dev->_dev ? ninpia_dev_info(dev->_dev) : nullptr;
    const uint32_t gbAddr = info ? info->gb_addr_config : 0u;
    const uint32_t rootW = static_cast<uint32_t>(tex->_rootWidth ? tex->_rootWidth : tex->_width);
    const uint32_t rootH = static_cast<uint32_t>(tex->_rootHeight ? tex->_rootHeight : tex->_height);
    const uint32_t rootD = static_cast<uint32_t>(tex->_rootDepth ? tex->_rootDepth
                                                                 : (tex->_depth ? tex->_depth : 1u));
    const uint32_t rootSlices = static_cast<uint32_t>([tex ninpiaRootTotalSlices]);
    const uint32_t rootLevels = static_cast<uint32_t>(tex->_rootMipmapLevelCount ? tex->_rootMipmapLevelCount : 1u);
    ninpia_bc_nbc_view_t nbc{};
    if (ninpia_compute_gfx11_bc_nbc_view(static_cast<uint32_t>(tex->_bpe),
                                      pdim, rootW, rootH, rootD, rootSlices, rootLevels,
                                      static_cast<uint32_t>(absLevel),
                                      static_cast<uint32_t>(absSlice),
                                      gbAddr, &nbc) != 0 ||
        !nbc.valid) {
        return false;
    }
    const gfx11_color_format_t rawFmt = (tex->_bpe == 8u) ? GFX11_FMT_RG32_UINT : GFX11_FMT_RGBA32_UINT;
    if (outRawFmt) *outRawFmt = rawFmt;
    memset(out, 0, sizeof(*out));
    out->dim = GFX11_IMG_DIM_2D_ARRAY;
    out->format = rawFmt;
    out->base_va = ninpia_va_canonical([tex ninpiaRootGpuVA] + nbc.base_address_offset);
    out->width = nbc.width;
    out->height = nbc.height;
    out->depth = 1u;
    out->pitch_pixels = 0u;
    out->swizzle_mode = nbc.swizzle_mode;
    out->tile_swizzle = nbc.tile_swizzle;
    out->num_levels = nbc.num_levels ? nbc.num_levels : 1u;
    out->base_level = nbc.level;
    out->last_level = nbc.level;
    out->base_array = 0u;
    out->array_layers = 1u;
    out->num_samples = 1u;
    out->is_storage = isWrite || true;
    return true;
}

static int ninpia_emit_blit_compute_dispatch(NinpiaExecCtx &ctx,
                                          pm4_cmdbuf_t *cb,
                                          NinpiaMTLComputePipelineState *pso,
                                          const NinpiaBlitComputeParams &params,
                                          uint64_t bufVa,
                                          uint64_t bufLen,
                                          NinpiaMTLTexture *tex0,
                                          uint64_t tex0BaseVa,
                                          bool tex0Write,
                                          NinpiaMTLTexture *tex1,
                                          uint64_t tex1BaseVa,
                                          bool tex1Write,
                                          gfx11_color_format_t rawFmt,
                                          uint32_t acquireGcrCntl,
                                          NinpiaBlitIbState *bst) {
    if (!pso || params.width == 0u || params.height == 0u) return EINVAL;
    if (cb->cap_dw - cb->len_dw < 136u) return ENOBUFS;

    const uint32_t tgX = 8u, tgY = 8u, tgZ = 1u;
    const ninpia_compiled_shader_t *sh = nullptr;
    uint64_t isa_va = 0ull;
    NSError *varErr = nil;
    if (![pso ninpiaVariantForWGX:tgX y:tgY z:tgZ outShader:&sh outIsaVa:&isa_va error:&varErr] ||
        !sh || isa_va == 0ull) {
        return EIO;
    }

    const uint32_t gridX = (params.width + tgX - 1u) / tgX;
    const uint32_t gridY = (params.height + tgY - 1u) / tgY;
    const uint32_t gridZ = 1u;

    void *paramCpu = nullptr;
    uint64_t paramVa = 0u;
    int rc = ctx.alloc_ring(sizeof(params), 16u, &paramCpu, &paramVa);
    if (rc != 0) return rc;
    memcpy(paramCpu, &params, sizeof(params));

    const uint32_t effRtblBytes = ninpia_blit_rtbl_bytes(sh, tex0 != nil, tex1 != nil);
    void *rtblCpu = nullptr;
    uint64_t rtblVa = 0u;
    rc = ctx.alloc_ring(effRtblBytes, 64u, &rtblCpu, &rtblVa);
    if (rc != 0) return rc;
    alignas(16) uint8_t stackRtbl[1024];
    const bool useStackRtbl = (effRtblBytes <= sizeof(stackRtbl));
    uint8_t *rb = useStackRtbl ? stackRtbl : static_cast<uint8_t *>(rtblCpu);
    memset(rb, 0, effRtblBytes);

    uint64_t *tbl64 = reinterpret_cast<uint64_t *>(rb);
    tbl64[0] = ninpia_va_canonical(paramVa);
    tbl64[32] = sizeof(params);
    if (bufVa != 0u && bufLen > 0u) {
        tbl64[1] = ninpia_va_canonical(bufVa);
        tbl64[33] = bufLen;
    }

    auto write_raw_srd = [&](uint32_t slot, NinpiaMTLTexture *tex, uint64_t baseVa,
                             bool allowWriteCompress) -> int {
        if (!tex) return 0;
        gfx11_image2d_desc_t idesc{};
        idesc.base_va = ninpia_va_canonical(baseVa);
        idesc.width = static_cast<uint32_t>(tex->_rootWidth ? tex->_rootWidth : tex->_width);
        idesc.height = static_cast<uint32_t>(tex->_rootHeight ? tex->_rootHeight : tex->_height);
        idesc.pitch_pixels = (tex->_swizzleMode == 0u) ? [tex ninpiaPitchPixels] : 0u;
        idesc.format = rawFmt;
        idesc.is_array = false;
        idesc.array_layers = 1u;
        idesc.num_levels = (tex->_swizzleMode != 0u && tex->_rootMipmapLevelCount > 0u)
                               ? static_cast<uint32_t>(tex->_rootMipmapLevelCount)
                               : 1u;
        idesc.base_level = 0u;
        idesc.last_level = 0u;
        idesc.swizzle_mode = tex->_swizzleMode;
        idesc.epitch = tex->_epitch;
        idesc.tile_swizzle = tex->_tileSwizzle;
        ninpia_fill_srd_dcc(&idesc, tex, allowWriteCompress && tex->_dccEnabled);
        uint32_t srd[8] = {};
        int sr = gfx11_make_image2d_srd(srd, &idesc);
        if (sr != 0) {
            if (ninpia_diag_level() >= 1) {
                ninpia_diag_log("blit_2d slot=%u SRD failed rc=%d fmt=%u %ux%u swz=%u dcc=%d mips=%u",
                             slot, sr, (unsigned)idesc.format,
                             idesc.width, idesc.height, idesc.swizzle_mode,
                             (int)idesc.dcc_enabled, idesc.num_levels);
            }
            return -sr;
        }
        memcpy(rb + NINPIA_RES_TABLE_TEX_SRD_OFF + static_cast<size_t>(slot) * 32u, srd, 32u);
        return 0;
    };
    if (tex0) {
        rc = write_raw_srd(0u, tex0, tex0BaseVa, tex0Write);
        if (rc != 0) return rc;
    }
    if (tex1) {
        rc = write_raw_srd(1u, tex1, tex1BaseVa, tex1Write);
        if (rc != 0) return rc;
    }
    if (useStackRtbl) {
        memcpy(rtblCpu, stackRtbl, effRtblBytes);
    }

    int erc = 0;
    if (bst && bst->dma_dirty) {
        erc = pm4_emit_acquire_mem_gfx11(cb, GFX11_GCR_CNTL_COMPUTE_ALL);
        if (erc != 0) return -erc;
        bst->dma_dirty = false;
        bst->compute_dirty_l2 = false;
    }

    uint32_t ud[5] = {};
    ud[0] = static_cast<uint32_t>(ninpia_va_canonical(rtblVa) & 0xFFFFFFFFu);
    ud[1] = static_cast<uint32_t>(ninpia_va_canonical(rtblVa) >> 32);
    uint32_t numUd = 2u;
    if (sh->user_sgpr_count >= 5u) {
        ud[2] = gridX;
        ud[3] = gridY;
        ud[4] = gridZ;
        numUd = 5u;
    }

    const uint32_t resLimits = gfx11_compute_resource_limits(tgX * tgY * tgZ, sh->wave_size);
    const bool sameState = (bst != nullptr &&
                            bst->matches(isa_va, sh->rsrc1, sh->rsrc2, sh->rsrc3,
                                         tgX, tgY, tgZ, resLimits));
    if (sameState) {
        erc = pm4_emit_compute_user_data(cb, ud, numUd);
    } else {
        gfx11_compute_state_t cst{};
        cst.pgm_va = isa_va;
        cst.pgm_rsrc1 = sh->rsrc1;
        cst.pgm_rsrc2 = sh->rsrc2;
        cst.pgm_rsrc3 = sh->rsrc3;
        cst.num_thread_x = tgX;
        cst.num_thread_y = tgY;
        cst.num_thread_z = tgZ;
        cst.resource_limits = resLimits;
        cst.emit_static_mgmt = !(bst && bst->emitted_static_mgmt);
        cst.cu_en_se0 = 0xFFFFFFFFu;
        memcpy(cst.user_data, ud, numUd * sizeof(uint32_t));
        cst.num_user_data = numUd;
        erc = pm4_emit_compute_state(cb, &cst);
        if (erc == 0 && bst) {
            bst->record(isa_va, sh->rsrc1, sh->rsrc2, sh->rsrc3,
                        tgX, tgY, tgZ, resLimits);
        }
    }

    uint32_t blitInit = GFX11_TEST_KERNEL_DISPATCH_INITIATOR;
    if (sh->wave_size == 64u) {
        blitInit &= ~GFX11_CDI_CS_W32_EN;
    }
    if (erc == 0) erc = pm4_emit_dispatch_direct(cb, gridX, gridY, gridZ, blitInit);
    if (erc == 0) erc = pm4_emit_cs_partial_flush(cb);
    if (erc == 0) erc = pm4_emit_acquire_mem_gfx11(cb, acquireGcrCntl);
    if (erc == 0 && bst) {
        bst->compute_dirty_l2 = ((acquireGcrCntl & GFX11_GCR_GL2_WB) == 0u);
    }
    return (erc == 0) ? 0 : -erc;
}

static int ninpia_emit_shadow_iosurface_xfer(NinpiaExecCtx &ctx,
                                          pm4_cmdbuf_t *cb,
                                          NinpiaMTLTexture *tex,
                                          bool isUpload,
                                          uint32_t acquireGcrCntl,
                                          NinpiaBlitIbState *bst) {
    if (!tex || !tex->_device || !tex->_iosurfaceShadow) {
        return ENOTSUP;
    }
    NinpiaIOSurfaceBacking *bk = [tex ninpiaSyncBacking];
    if (!bk || !bk->_isShadow || !bk->_hostBo || bk->_gpuVA == 0u ||
        bk->_bpe == 0u || bk->_width == 0u || bk->_height == 0u ||
        bk->_hostSpan == 0u || bk->_hostBpr == 0u || bk->_hostBpr > UINT32_MAX ||
        bk->_width > UINT32_MAX || bk->_height > UINT32_MAX) {
        return ENOTSUP;
    }
    if (cb->cap_dw - cb->len_dw < 160u) {
        return ENOBUFS;
    }
    gfx11_color_format_t rawFmt = GFX11_FMT_R32_UINT;
    const int bidx = ninpia_bpe_to_blit_idx(bk->_bpe, &rawFmt);
    if (bidx < 0 || !ninpia_ensure_blit_kernels(tex->_device)) {
        return ENOTSUP;
    }
    NinpiaMTLComputePipelineState *pso =
        static_cast<NinpiaMTLComputePipelineState *>(isUpload ? tex->_device->_blitB2TPso[bidx]
                                                           : tex->_device->_blitT2BPso[bidx]);
    if (!pso) {
        return ENOTSUP;
    }
    NinpiaBlitComputeParams cp{};
    cp.width = static_cast<uint32_t>(bk->_width);
    cp.height = static_cast<uint32_t>(bk->_height);
    cp.bpr = static_cast<uint32_t>(bk->_hostBpr);
    const uint64_t hostVa = ninpia_va_canonical(bk->_hostBo->gpu_va + bk->_hostOff);
    if (ninpia_diag_level() >= 3 &&
        (ninpia_diag_level() >= 4 || bk->_width >= 400u || bk->_height >= 400u) &&
        ninpia_diag3_budget_take()) {
        ninpia_diag_log("shadow-gpu %s tex=%p res=%llu %lux%lu bpe=%u hostBpr=%zu swz=%u seed=%u",
                     isUpload ? "in" : "out",
                     (__bridge const void *)tex, (unsigned long long)tex->_resId,
                     (unsigned long)bk->_width, (unsigned long)bk->_height,
                     static_cast<unsigned>(bk->_bpe), bk->_hostBpr,
                     tex->_swizzleMode,
                     bk->_iosurface ? IOSurfaceGetSeed(bk->_iosurface) : 0u);
    }
    return ninpia_emit_blit_compute_dispatch(ctx, cb, pso, cp,
                                          hostVa, bk->_hostSpan,
                                          tex, bk->_gpuVA, isUpload,
                                          nullptr, 0u, false,
                                          rawFmt, acquireGcrCntl, bst);
}

int ninpia_tiled_texture_transfer_ex(NinpiaMTLDevice *dev,
                                  NinpiaMTLTexture *tex,
                                  bool isUpload,
                                  MTLRegion region,
                                  NSUInteger level,
                                  NSUInteger slice,
                                  void *hostBytes,
                                  size_t callerBpr,
                                  size_t callerBpi)
{
    if (!dev || !dev->_dev || !dev->_gpuLockInit || !tex ||
        tex->_swizzleMode == 0u || tex->_gpuVA == 0u || tex->_bpe == 0u ||
        tex->_isDepthStencil || tex->_textureType == MTLTextureType2DMultisample ||
        !hostBytes) {
        return EINVAL;
    }
    const NSUInteger numLevels = tex->_mipmapLevelCount ? tex->_mipmapLevelCount : 1u;
    if (level >= numLevels) {
        return EINVAL;
    }
    const bool is3D = (tex->_textureType == MTLTextureType3D);
    const NSUInteger mipW = [tex ninpiaMipWidth:level];
    const NSUInteger mipH = [tex ninpiaMipHeight:level];
    const NSUInteger mipD = [tex ninpiaMipDepth:level];
    if (region.size.width == 0u || region.size.height == 0u || region.size.depth == 0u) {
        return EINVAL;
    }
    if (region.origin.x > mipW || region.size.width > mipW - region.origin.x ||
        region.origin.y > mipH || region.size.height > mipH - region.origin.y) {
        return EINVAL;
    }
    if (is3D) {
        if (slice != 0u || region.origin.z > mipD || region.size.depth > mipD - region.origin.z) {
            return EINVAL;
        }
    } else {
        if (region.origin.z != 0u || region.size.depth != 1u || slice >= [tex ninpiaTotalSlices]) {
            return EINVAL;
        }
    }

    const bool isBC = tex->_isBC ? true : false;
    if (isBC && ((region.origin.x & 3u) != 0u || (region.origin.y & 3u) != 0u)) {
        return EINVAL;
    }
    const NSUInteger effOrigX = isBC ? (region.origin.x / 4u) : region.origin.x;
    const NSUInteger effOrigY = isBC ? (region.origin.y / 4u) : region.origin.y;
    const NSUInteger effW = isBC ? ((region.size.width + 3u) / 4u) : region.size.width;
    const NSUInteger effH = isBC ? ((region.size.height + 3u) / 4u) : region.size.height;

    uint64_t rowBytes = 0u;
    if (!mul_u64_checked(effW, tex->_bpe, &rowBytes) ||
        rowBytes == 0u || rowBytes > UINT64_MAX - 255ull) {
        return EINVAL;
    }
    const bool is1DLike = (tex->_textureType == MTLTextureType1D ||
                           tex->_textureType == MTLTextureType1DArray);
    const size_t effCallerBpr = (callerBpr > 0u) ? callerBpr : static_cast<size_t>(rowBytes);
    if (effH > 1u && effCallerBpr < rowBytes) {
        return EINVAL;
    }
    if (is1DLike && effCallerBpr < rowBytes) {
        return EINVAL;
    }
    const uint64_t stageBpr = (rowBytes + 255ull) & ~255ull;
    uint64_t stageBpi = 0u;
    uint64_t stageSize = 0u;
    if (!mul_u64_checked(stageBpr, effH, &stageBpi) ||
        !mul_u64_checked(stageBpi, region.size.depth, &stageSize) ||
        stageSize == 0u || stageSize > UINT32_MAX) {
        return EINVAL;
    }
    uint64_t minCallerBpi = 0u;
    if (region.size.depth > 1u) {
        if (!mul_u64_checked(effH - 1u, effCallerBpr, &minCallerBpi) ||
            !add_u64_checked(minCallerBpi, rowBytes, &minCallerBpi) ||
            callerBpi < minCallerBpi) {
            return EINVAL;
        }
    }

    gfx11_color_format_t rawFmt = GFX11_FMT_R32_UINT;
    const int bidx = ninpia_bpe_to_blit_idx(tex->_bpe, &rawFmt);
    if (bidx < 0) {
        return ENOTSUP;
    }

    const NSUInteger absLevel = tex->_baseMipLevel + level;
    const NSUInteger absSlice = tex->_baseArraySlice + slice;
    const bool isRoot2D = (!isBC &&
                           tex->_textureType == MTLTextureType2D &&
                           [tex ninpiaRootTotalSlices] == 1u &&
                           tex->_rootMipmapLevelCount <= 1u &&
                           absSlice == 0u);

    NinpiaMTLComputePipelineState *pso = nil;
    gfx11_img_dim_t srvDim = GFX11_IMG_DIM_2D;
    uint32_t tgX = 8u, tgY = 8u, tgZ = 1u;
    uint32_t gridX = 1u, gridY = 1u, gridZ = 1u;

    if (isRoot2D) {
        if (!ninpia_ensure_blit_kernels(dev)) return EIO;
        pso = static_cast<NinpiaMTLComputePipelineState *>(isUpload ? dev->_blitB2TPso[bidx]
                                                                 : dev->_blitT2BPso[bidx]);
        srvDim = GFX11_IMG_DIM_2D;
    } else if (isBC) {
        if (!ninpia_ensure_ext_blit_kernels(dev)) return EIO;
        pso = static_cast<NinpiaMTLComputePipelineState *>(isUpload ? dev->_blitB2T2DAPso[bidx]
                                                                 : dev->_blitT2B2DAPso[bidx]);
        srvDim = GFX11_IMG_DIM_2D_ARRAY;
        tgX = 8u; tgY = 8u; tgZ = 1u;
        gridX = (static_cast<uint32_t>(effW) + tgX - 1u) / tgX;
        gridY = (static_cast<uint32_t>(effH) + tgY - 1u) / tgY;
    } else {
        if (!ninpia_ensure_ext_blit_kernels(dev)) return EIO;
        switch (tex->_textureType) {
        case MTLTextureType1D:
            pso = static_cast<NinpiaMTLComputePipelineState *>(isUpload ? dev->_blitB2T1DPso[bidx]
                                                                     : dev->_blitT2B1DPso[bidx]);
            srvDim = GFX11_IMG_DIM_1D;
            tgX = 64u; tgY = 1u; tgZ = 1u;
            gridX = (static_cast<uint32_t>(region.size.width) + tgX - 1u) / tgX;
            break;
        case MTLTextureType1DArray:
            pso = static_cast<NinpiaMTLComputePipelineState *>(isUpload ? dev->_blitB2T1DAPso[bidx]
                                                                     : dev->_blitT2B1DAPso[bidx]);
            srvDim = GFX11_IMG_DIM_1D_ARRAY;
            tgX = 64u; tgY = 1u; tgZ = 1u;
            gridX = (static_cast<uint32_t>(region.size.width) + tgX - 1u) / tgX;
            break;
        case MTLTextureType2D:
        case MTLTextureType2DArray:
        case MTLTextureTypeCube:
        case MTLTextureTypeCubeArray:
            pso = static_cast<NinpiaMTLComputePipelineState *>(isUpload ? dev->_blitB2T2DAPso[bidx]
                                                                     : dev->_blitT2B2DAPso[bidx]);
            srvDim = GFX11_IMG_DIM_2D_ARRAY;
            tgX = 8u; tgY = 8u; tgZ = 1u;
            gridX = (static_cast<uint32_t>(region.size.width) + tgX - 1u) / tgX;
            gridY = (static_cast<uint32_t>(region.size.height) + tgY - 1u) / tgY;
            break;
        case MTLTextureType3D:
            pso = static_cast<NinpiaMTLComputePipelineState *>(isUpload ? dev->_blitB2T3DPso[bidx]
                                                                     : dev->_blitT2B3DPso[bidx]);
            srvDim = GFX11_IMG_DIM_3D;
            tgX = 8u; tgY = 4u; tgZ = 1u;
            gridX = (static_cast<uint32_t>(region.size.width) + tgX - 1u) / tgX;
            gridY = (static_cast<uint32_t>(region.size.height) + tgY - 1u) / tgY;
            gridZ = static_cast<uint32_t>(region.size.depth);
            break;
        default:
            return ENOTSUP;
        }
    }
    if (!pso) {
        return EIO;
    }

    const uint64_t tgen = dev->_gpuTimeoutGen.load(std::memory_order_acquire);
    ninpia_bo_t *stageBo = nullptr;
    int rc = ninpia_alloc_mtl_bo_for_device(dev, stageSize, 4096ull,
                                         MTLStorageModeShared, NINPIA_BO_CPU_MAP,
                                         /*needZero=*/false, &stageBo);
    if (rc != 0 || !stageBo || !stageBo->cpu_ptr) {
        if (stageBo) {
            [dev ninpiaRecycleOrFreeBo:stageBo storageMode:MTLStorageModeShared timeoutGen:tgen];
        }
        return rc ? rc : ENOMEM;
    }

    if (isUpload) {
        const uint8_t *src = static_cast<const uint8_t *>(hostBytes);
        uint8_t *dst = static_cast<uint8_t *>(stageBo->cpu_ptr);
        for (NSUInteger z = 0u; z < region.size.depth; ++z) {
            const uint8_t *srcZ = src + static_cast<size_t>(z) * callerBpi;
            uint8_t *dstZ = dst + static_cast<size_t>(z) * static_cast<size_t>(stageBpi);
            for (NSUInteger y = 0u; y < effH; ++y) {
                memcpy(dstZ + static_cast<size_t>(y) * static_cast<size_t>(stageBpr),
                       srcZ + static_cast<size_t>(y) * effCallerBpr,
                       static_cast<size_t>(rowBytes));
            }
        }
        __asm__ __volatile__("sfence" ::: "memory");
    }

    pthread_mutex_lock(&dev->_gpuSubmitLock);
    {
        NinpiaExecCtx ctx(dev);
        rc = ctx.init();
        if (rc == 0) {
            rc = ctx.drain_all_slots();
        }
        if (rc == 0) {
            pm4_cmdbuf_t cb{};
            uint64_t ib_va = 0u;
            rc = ctx.begin_ib_slot(&cb, &ib_va);
            if (rc == 0) {
                int erc = ctx.emit_leading_acquire_if_needed(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
                if (erc != 0) rc = -erc;
            }
            if (rc == 0) {
                if (isRoot2D && absLevel == 0u) {
                    NinpiaBlitComputeParams cp{};
                    cp.width = static_cast<uint32_t>(effW);
                    cp.height = static_cast<uint32_t>(effH);
                    if (isUpload) {
                        cp.dst_x = static_cast<uint32_t>(effOrigX);
                        cp.dst_y = static_cast<uint32_t>(effOrigY);
                    } else {
                        cp.src_x = static_cast<uint32_t>(effOrigX);
                        cp.src_y = static_cast<uint32_t>(effOrigY);
                    }
                    cp.bpr = static_cast<uint32_t>(stageBpr);
                    rc = ninpia_emit_blit_compute_dispatch(
                        ctx, &cb, pso, cp,
                        stageBo->gpu_va, stageSize,
                        tex, tex->_gpuVA, isUpload, nullptr, 0u, false, rawFmt,
                        GFX11_GCR_CNTL_COMPUTE_ALL, /*bst=*/nullptr);
                } else {
                    gfx11_image2d_desc_t tdesc{};
                    if (isBC) {
                        if (!ninpia_fill_bc_nbc_tex_desc(dev, &tdesc, tex, absLevel, absSlice,
                                                      isUpload, &rawFmt)) {
                            rc = EIO;
                        }
                    } else {
                        ninpia_fill_ext_tex_desc(&tdesc, tex, srvDim, rawFmt,
                                              absLevel, absSlice, 1u, isUpload);
                    }
                    if (rc == 0) {
                        NinpiaBlitExtParams ep{};
                        ep.w = static_cast<uint32_t>(effW);
                        ep.h = static_cast<uint32_t>(effH);
                        ep.d = static_cast<uint32_t>(region.size.depth);
                        ep.bpr = static_cast<uint32_t>(stageBpr);
                        ep.bpi = static_cast<uint32_t>(stageBpi);
                        if (isUpload) {
                            ep.dx = static_cast<uint32_t>(effOrigX);
                            ep.dy = static_cast<uint32_t>(effOrigY);
                            ep.dz = is3D ? static_cast<uint32_t>(region.origin.z) : 0u;
                        } else {
                            ep.sx = static_cast<uint32_t>(effOrigX);
                            ep.sy = static_cast<uint32_t>(effOrigY);
                            ep.sz = is3D ? static_cast<uint32_t>(region.origin.z) : 0u;
                        }
                        rc = ninpia_emit_blit_compute_dispatch_ex(
                            ctx, &cb, pso, ep, tgX, tgY, tgZ, gridX, gridY, gridZ,
                            stageBo->gpu_va, stageSize,
                            &tdesc, nullptr, GFX11_GCR_CNTL_COMPUTE_ALL, /*bst=*/nullptr);
                    }
                }
            }
            if (rc == 0) {
                int erc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
                if (erc != 0) rc = -erc;
            }
            if (rc == 0) {
                rc = ctx.submit_and_wait(NINPIA_AMDGPU_HW_IP_GFX, ib_va, &cb);
            }
        }
        /* ~NinpiaExecCtx() runs strictly inside _gpuSubmitLock. */
    }
    pthread_mutex_unlock(&dev->_gpuSubmitLock);

    if (!isUpload && rc == 0) {
        const uint8_t *src = static_cast<const uint8_t *>(stageBo->cpu_ptr);
        uint8_t *dst = static_cast<uint8_t *>(hostBytes);
        for (NSUInteger z = 0u; z < region.size.depth; ++z) {
            const uint8_t *srcZ = src + static_cast<size_t>(z) * static_cast<size_t>(stageBpi);
            uint8_t *dstZ = dst + static_cast<size_t>(z) * callerBpi;
            for (NSUInteger y = 0u; y < effH; ++y) {
                memcpy(dstZ + static_cast<size_t>(y) * effCallerBpr,
                       srcZ + static_cast<size_t>(y) * static_cast<size_t>(stageBpr),
                       static_cast<size_t>(rowBytes));
            }
        }
    }

    if (rc != 0 && (rc == ETIMEDOUT || tgen != dev->_gpuTimeoutGen.load(std::memory_order_acquire))) {
        pthread_mutex_lock(&dev->_gpuSubmitLock);
        [dev ninpiaQuarantineBo:stageBo];
        pthread_mutex_unlock(&dev->_gpuSubmitLock);
    } else {
        [dev ninpiaRecycleOrFreeBo:stageBo storageMode:MTLStorageModeShared timeoutGen:tgen];
    }
    return rc;
}

int ninpia_tiled_texture_transfer(NinpiaMTLDevice *dev,
                               NinpiaMTLTexture *tex,
                               bool isUpload,
                               MTLRegion region,
                               NSUInteger slice,
                               void *hostBytes,
                               size_t callerBpr)
{
    return ninpia_tiled_texture_transfer_ex(dev, tex, isUpload, region,
                                         /*level=*/0u, slice, hostBytes,
                                         callerBpr, /*callerBpi=*/0u);
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"

/* --------------------------------------------------------------------------
 * NinpiaMTLCommandQueue
 * -------------------------------------------------------------------------- */
static const void *const kNinpiaExecQueueSpecificKey = &kNinpiaExecQueueSpecificKey;
static const void *const kNinpiaWaitQueueSpecificKey = &kNinpiaWaitQueueSpecificKey;

static inline bool ninpia_async_waitq_enabled() {
    const char *e = getenv("NINPIA_NO_ASYNC_WAITQ");
    return !(e && e[0] == '1' && e[1] == '\0');
}

@implementation NinpiaMTLLogState

- (instancetype)initWithDescriptor:(MTLLogStateDescriptor *)descriptor {
    self = [super init];
    if (self) {
        _level = descriptor ? descriptor.level : MTLLogLevelNotice;
        _bufferSize = descriptor ? descriptor.bufferSize : 1024;
        _handlers = [NSMutableArray array];
        if (pthread_mutex_init(&_lock, nullptr) == 0) {
            _lockInit = true;
        }
    }
    return self;
}

- (void)dealloc {
    if (_lockInit) {
        pthread_mutex_lock(&_lock);
        [_handlers removeAllObjects];
        _handlers = nil;
        pthread_mutex_unlock(&_lock);
        pthread_mutex_destroy(&_lock);
        _lockInit = false;
    }
}

- (void)addLogHandler:(NinpiaMTLLogHandlerBlock)block {
    if (!block || !_lockInit) return;
    pthread_mutex_lock(&_lock);
    [_handlers addObject:[block copy]];
    pthread_mutex_unlock(&_lock);
}

- (void)ninpiaEmitSubsystem:(NSString *)subSystem
                category:(NSString *)category
                   level:(MTLLogLevel)level
                 message:(NSString *)message {
    if (!message || level < _level || !_lockInit) return;
    NSArray<NinpiaMTLLogHandlerBlock> *snap = nil;
    pthread_mutex_lock(&_lock);
    if (_handlers.count > 0u) {
        snap = [_handlers copy];
    }
    pthread_mutex_unlock(&_lock);
    for (NinpiaMTLLogHandlerBlock h in snap) {
        h(subSystem, category, level, message);
    }
}

@end

struct NinpiaPendingCbItem {
    NinpiaMTLCommandBuffer *cb = nil;
    NSArray *batches = nil;
    NSMutableSet<NinpiaMTLTexture *> *directMultiPlaneOuts = nil;
    std::vector<uint32_t> heldSids;
    bool allowEarlySchedule = false;
    phx::NinpiaCbCoalesceDesc desc{};
};

@interface NinpiaMTLCommandQueue ()
- (void)ninpiaEnqueuePendingCbItem:(NinpiaPendingCbItem &&)item;
@end

@interface NinpiaMTLCommandQueue (NinpiaCoalescedExec)
- (void)ninpiaDrainPendingCbs;
- (void)ninpiaExecuteCoalescedRun:(std::vector<NinpiaPendingCbItem> &&)items;
@end

@interface NinpiaMTLCommandBuffer (NinpiaPendingExec)
- (void)ninpiaExecutePendingItem:(NinpiaPendingCbItem &&)item;
@end

@implementation NinpiaMTLCommandQueue

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device {
    self = [super init];
    if (self) {
        _device = device;
        _maxCommandBufferCount = 64u;
        _metaLock = OS_UNFAIR_LOCK_INIT;
        _residencySetCount.store(0u, std::memory_order_relaxed);
        _hasCompletionQueue.store(false, std::memory_order_relaxed);
        _pendingWaitCount.store(0u, std::memory_order_relaxed);
        _pendingCount.store(0u, std::memory_order_relaxed);
        _lastGpuSubmitNs.store(0ull, std::memory_order_relaxed);
        dispatch_queue_attr_t qattr =
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
                                                    QOS_CLASS_USER_INITIATED, 0);
        _execQueue = dispatch_queue_create("com.ninpia.metal.cmdqueue", qattr);
        if (!_execQueue) {
            return nil;
        }
        dispatch_queue_set_specific(_execQueue, kNinpiaExecQueueSpecificKey,
                                    (__bridge void *)self, nullptr);
        _waitQueue = dispatch_queue_create("com.ninpia.metal.cmdqueue.wait", qattr);
        if (!_waitQueue) {
            return nil;
        }
        dispatch_queue_set_specific(_waitQueue, kNinpiaWaitQueueSpecificKey,
                                    (__bridge void *)self, nullptr);
        _handlerQueue = dispatch_queue_create("com.ninpia.metal.cmdqueue.cb", qattr);
        if (!_handlerQueue) {
            return nil;
        }
        if (pthread_mutex_init(&_poolLock, nullptr) == 0) {
            _poolLockInit = true;
            _renderBatchPool = [NSMutableArray arrayWithCapacity:64u];
            _computeBatchPool = [NSMutableArray arrayWithCapacity:64u];
            _blitBatchPool = [NSMutableArray arrayWithCapacity:64u];
            _encStatePoolCount = 0u;
            _stageBuilderPoolCount = 0u;
        }
        if (pthread_mutex_init(&_pendingLock, nullptr) == 0) {
            _pendingLockInit = true;
            if (pthread_cond_init(&_pendingCond, nullptr) == 0) {
                _pendingCondInit = true;
            }
            _pendingCbs = new std::deque<NinpiaPendingCbItem>();
            _drainScheduled = false;
            _coalesceWaiting = false;
            _coalesceFlushReq = false;
            _lastEnqNs = 0ull;
        }
    }
    return self;
}

- (void)dealloc {
    if (_pendingLockInit) {
        std::deque<NinpiaPendingCbItem> *dq = nullptr;
        pthread_mutex_lock(&_pendingLock);
        dq = static_cast<std::deque<NinpiaPendingCbItem> *>(_pendingCbs);
        _pendingCbs = nullptr;
        _pendingCount.store(0u, std::memory_order_release);
        _drainScheduled = false;
        _coalesceFlushReq = true;
        if (_pendingCondInit) {
            pthread_cond_broadcast(&_pendingCond);
        }
        pthread_mutex_unlock(&_pendingLock);
        delete dq;
        if (_pendingCondInit) {
            pthread_cond_destroy(&_pendingCond);
            _pendingCondInit = false;
        }
        pthread_mutex_destroy(&_pendingLock);
        _pendingLockInit = false;
    }
    if (_poolLockInit) {
        pthread_mutex_lock(&_poolLock);
        [_renderBatchPool removeAllObjects];
        _renderBatchPool = nil;
        [_computeBatchPool removeAllObjects];
        _computeBatchPool = nil;
        [_blitBatchPool removeAllObjects];
        _blitBatchPool = nil;
        for (uint32_t i = 0u; i < _encStatePoolCount; ++i) {
            delete _encStatePool[i];
            _encStatePool[i] = nullptr;
        }
        _encStatePoolCount = 0u;
        for (uint32_t i = 0u; i < _stageBuilderPoolCount; ++i) {
            delete static_cast<NinpiaStageBuilder *>(_stageBuilderPool[i]);
            _stageBuilderPool[i] = nullptr;
        }
        _stageBuilderPoolCount = 0u;
        pthread_mutex_unlock(&_poolLock);
        pthread_mutex_destroy(&_poolLock);
        _poolLockInit = false;
    }
}

- (void)ninpiaWakeCoalesceWait {
    if (!_pendingLockInit || !_pendingCondInit) return;
    if (_pendingCount.load(std::memory_order_acquire) == 0u) return;
    pthread_mutex_lock(&_pendingLock);
    _coalesceFlushReq = true;
    if (_coalesceWaiting) {
        pthread_cond_signal(&_pendingCond);
    }
    pthread_mutex_unlock(&_pendingLock);
}

- (void)ninpiaEnqueuePendingCbItem:(NinpiaPendingCbItem &&)item {
    if (!item.cb || !_pendingLockInit || !_execQueue) return;
    bool shouldDispatch = false;
    const uint64_t enqNs = ninpia_uptime_ns();
    pthread_mutex_lock(&_pendingLock);
    auto *dq = static_cast<std::deque<NinpiaPendingCbItem> *>(_pendingCbs);
    if (dq) {
        const phx::NinpiaCbCoalesceDesc d = item.desc;
        dq->emplace_back(std::move(item));
        const size_t newCnt = dq->size();
        _pendingCount.store(static_cast<uint32_t>(newCnt), std::memory_order_release);
        _lastEnqNs = enqNs;
        if (_coalesceWaiting && _pendingCondInit &&
            phx::ninpia_cb_should_wake_waiter(d, newCnt)) {
            pthread_cond_signal(&_pendingCond);
        }
        if (!_drainScheduled) {
            _drainScheduled = true;
            shouldDispatch = true;
        }
    }
    pthread_mutex_unlock(&_pendingLock);
    if (shouldDispatch) {
        dispatch_async(_execQueue, ^{
            [self ninpiaDrainPendingCbs];
        });
    }
}

- (dispatch_queue_t)ninpiaHandlerQueue {
    dispatch_queue_t compQ = [self completionQueue];
    return compQ ?: (_handlerQueue ?: dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
}

- (NinpiaRenderEncoderState *)ninpiaBorrowEncoderState {
    if (_poolLockInit) {
        NinpiaRenderEncoderState *st = nullptr;
        pthread_mutex_lock(&_poolLock);
        if (_encStatePoolCount > 0u) {
            st = _encStatePool[--_encStatePoolCount];
            _encStatePool[_encStatePoolCount] = nullptr;
        }
        pthread_mutex_unlock(&_poolLock);
        if (st) {
            return st;
        }
    }
    return new NinpiaRenderEncoderState();
}

- (void)ninpiaRecycleEncoderState:(NinpiaRenderEncoderState *)state {
    if (!state) return;
    state->reset();
    if (_poolLockInit) {
        bool stored = false;
        pthread_mutex_lock(&_poolLock);
        if (_encStatePoolCount < 16u) {
            _encStatePool[_encStatePoolCount++] = state;
            stored = true;
        }
        pthread_mutex_unlock(&_poolLock);
        if (stored) return;
    }
    delete state;
}

- (void *)ninpiaBorrowStageBuilder {
    if (_poolLockInit) {
        void *sb = nullptr;
        pthread_mutex_lock(&_poolLock);
        if (_stageBuilderPoolCount > 0u) {
            sb = _stageBuilderPool[--_stageBuilderPoolCount];
            _stageBuilderPool[_stageBuilderPoolCount] = nullptr;
        }
        pthread_mutex_unlock(&_poolLock);
        if (sb) {
            return sb;
        }
    }
    return new NinpiaStageBuilder();
}

- (void)ninpiaRecycleStageBuilder:(void *)sb {
    if (!sb) return;
    auto *b = static_cast<NinpiaStageBuilder *>(sb);
    b->reset();
    if (_poolLockInit) {
        bool stored = false;
        pthread_mutex_lock(&_poolLock);
        if (_stageBuilderPoolCount < 16u) {
            _stageBuilderPool[_stageBuilderPoolCount++] = b;
            stored = true;
        }
        pthread_mutex_unlock(&_poolLock);
        if (stored) return;
    }
    delete b;
}

- (id)ninpiaBorrowRenderBatch {
    static const bool sBatchPoolOn = []() {
        const char *e = getenv("NINPIA_NO_BATCH_POOL");
        return !(e && e[0] == '1' && e[1] == '\0');
    }();
    if (sBatchPoolOn && _poolLockInit) {
        NinpiaRenderBatch *b = nil;
        pthread_mutex_lock(&_poolLock);
        if (_renderBatchPool.count > 0u) {
            b = static_cast<NinpiaRenderBatch *>(_renderBatchPool.lastObject);
            [_renderBatchPool removeLastObject];
        }
        pthread_mutex_unlock(&_poolLock);
        if (b) {
            return b;
        }
    }
    return [[NinpiaRenderBatch alloc] init];
}

- (id)ninpiaBorrowComputeBatch {
    static const bool sBatchPoolOn = []() {
        const char *e = getenv("NINPIA_NO_BATCH_POOL");
        return !(e && e[0] == '1' && e[1] == '\0');
    }();
    if (sBatchPoolOn && _poolLockInit) {
        NinpiaComputeBatch *b = nil;
        pthread_mutex_lock(&_poolLock);
        if (_computeBatchPool.count > 0u) {
            b = static_cast<NinpiaComputeBatch *>(_computeBatchPool.lastObject);
            [_computeBatchPool removeLastObject];
        }
        pthread_mutex_unlock(&_poolLock);
        if (b) {
            return b;
        }
    }
    return [[NinpiaComputeBatch alloc] init];
}

- (id)ninpiaBorrowBlitBatch {
    static const bool sBatchPoolOn = []() {
        const char *e = getenv("NINPIA_NO_BATCH_POOL");
        return !(e && e[0] == '1' && e[1] == '\0');
    }();
    if (sBatchPoolOn && _poolLockInit) {
        NinpiaBlitBatch *b = nil;
        pthread_mutex_lock(&_poolLock);
        if (_blitBatchPool.count > 0u) {
            b = static_cast<NinpiaBlitBatch *>(_blitBatchPool.lastObject);
            [_blitBatchPool removeLastObject];
        }
        pthread_mutex_unlock(&_poolLock);
        if (b) {
            return b;
        }
    }
    return [[NinpiaBlitBatch alloc] init];
}

- (void)ninpiaRecycleRenderBatches:(NSArray *)batches {
    static const bool sBatchPoolOn = []() {
        const char *e = getenv("NINPIA_NO_BATCH_POOL");
        return !(e && e[0] == '1' && e[1] == '\0');
    }();
    if (!sBatchPoolOn || !_poolLockInit || batches.count == 0u) return;
    static constexpr NSUInteger kMaxPooledBatches = 64u;
    for (id obj in batches) {
        if ([obj isKindOfClass:[NinpiaRenderBatch class]]) {
            NinpiaRenderBatch *rb = static_cast<NinpiaRenderBatch *>(obj);
            [rb ninpiaResetForReuse];
            pthread_mutex_lock(&_poolLock);
            if (_renderBatchPool && _renderBatchPool.count < kMaxPooledBatches) {
                [_renderBatchPool addObject:rb];
            }
            pthread_mutex_unlock(&_poolLock);
        } else if ([obj isKindOfClass:[NinpiaComputeBatch class]]) {
            NinpiaComputeBatch *cb = static_cast<NinpiaComputeBatch *>(obj);
            [cb ninpiaResetForReuse];
            pthread_mutex_lock(&_poolLock);
            if (_computeBatchPool && _computeBatchPool.count < kMaxPooledBatches) {
                [_computeBatchPool addObject:cb];
            }
            pthread_mutex_unlock(&_poolLock);
        } else if ([obj isKindOfClass:[NinpiaBlitBatch class]]) {
            NinpiaBlitBatch *bb = static_cast<NinpiaBlitBatch *>(obj);
            [bb ninpiaResetForReuse];
            pthread_mutex_lock(&_poolLock);
            if (_blitBatchPool && _blitBatchPool.count < kMaxPooledBatches) {
                [_blitBatchPool addObject:bb];
            }
            pthread_mutex_unlock(&_poolLock);
        }
    }
}

- (void)ninpiaDrainWaitQueue {
    if (!_waitQueue ||
        dispatch_get_specific(kNinpiaWaitQueueSpecificKey) == (__bridge void *)self) {
        return;
    }
    if (_pendingWaitCount.load(std::memory_order_acquire) == 0u) {
        return;
    }
    dispatch_sync(_waitQueue, ^{});
}

- (id<MTLDevice>)device {
    return _device;
}

- (NSString *)label {
    os_unfair_lock_lock(&_metaLock);
    NSString *lbl = _label;
    os_unfair_lock_unlock(&_metaLock);
    return lbl;
}

- (void)setLabel:(NSString *)label {
    NSString *cp = [label copy];
    os_unfair_lock_lock(&_metaLock);
    _label = cp;
    os_unfair_lock_unlock(&_metaLock);
}

- (id<MTLCommandBuffer>)commandBuffer {
    return [[NinpiaMTLCommandBuffer alloc] initWithQueue:self retainedReferences:YES];
}

- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences {
    return [[NinpiaMTLCommandBuffer alloc] initWithQueue:self retainedReferences:NO];
}

- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)descriptor {
    const BOOL retained = descriptor ? descriptor.retainedReferences : YES;
    return [[NinpiaMTLCommandBuffer alloc] initWithQueue:self retainedReferences:retained];
}

- (void)insertDebugCaptureBoundary {
}

- (NSUInteger)getGPUPriority { return 1u; }
- (NSUInteger)getBackgroundGPUPriority { return 2u; }
- (BOOL)setGPUPriority:(NSUInteger)priority { (void)priority; return NO; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority { (void)priority; return NO; }
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(unsigned short)offset {
    (void)priority; (void)offset; return NO;
}
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(unsigned short)offset {
    (void)priority; (void)offset; return NO;
}
- (void)setSubmissionQueue:(dispatch_queue_t)q { (void)q; }
- (dispatch_queue_t)completionQueue {
    if (!_hasCompletionQueue.load(std::memory_order_acquire)) {
        return nil;
    }
    os_unfair_lock_lock(&_metaLock);
    dispatch_queue_t q = _completionQueue;
    os_unfair_lock_unlock(&_metaLock);
    return q;
}
- (void)setCompletionQueue:(dispatch_queue_t)q {
    os_unfair_lock_lock(&_metaLock);
    _completionQueue = q;
    _hasCompletionQueue.store(q != nil, std::memory_order_release);
    os_unfair_lock_unlock(&_metaLock);
}
- (NSUInteger)maxCommandBufferCount { return _maxCommandBufferCount ? _maxCommandBufferCount : 64u; }
- (void)addResidencySet:(id<MTLResidencySet>)r {
    if (![r isKindOfClass:[NinpiaMTLResidencySet class]]) return;
    os_unfair_lock_lock(&_metaLock);
    if (!_residencySets) _residencySets = [NSMutableSet set];
    [_residencySets addObject:static_cast<NinpiaMTLResidencySet *>(r)];
    _residencySetCount.store(static_cast<uint32_t>(_residencySets.count), std::memory_order_release);
    os_unfair_lock_unlock(&_metaLock);
}
- (void)addResidencySets:(const id<MTLResidencySet> __unsafe_unretained [])r count:(NSUInteger)n {
    if (!r || n == 0u) return;
    os_unfair_lock_lock(&_metaLock);
    if (!_residencySets) _residencySets = [NSMutableSet set];
    for (NSUInteger i = 0u; i < n; ++i) {
        if ([r[i] isKindOfClass:[NinpiaMTLResidencySet class]]) {
            [_residencySets addObject:static_cast<NinpiaMTLResidencySet *>(r[i])];
        }
    }
    _residencySetCount.store(static_cast<uint32_t>(_residencySets.count), std::memory_order_release);
    os_unfair_lock_unlock(&_metaLock);
}
- (void)removeResidencySet:(id<MTLResidencySet>)r {
    if (!r) return;
    os_unfair_lock_lock(&_metaLock);
    [_residencySets removeObject:static_cast<NinpiaMTLResidencySet *>(r)];
    _residencySetCount.store(static_cast<uint32_t>(_residencySets ? _residencySets.count : 0u),
                             std::memory_order_release);
    os_unfair_lock_unlock(&_metaLock);
}
- (void)removeResidencySets:(const id<MTLResidencySet> __unsafe_unretained [])r count:(NSUInteger)n {
    if (!r || n == 0u) return;
    os_unfair_lock_lock(&_metaLock);
    for (NSUInteger i = 0u; i < n; ++i) {
        if (r[i]) [_residencySets removeObject:static_cast<NinpiaMTLResidencySet *>(r[i])];
    }
    _residencySetCount.store(static_cast<uint32_t>(_residencySets ? _residencySets.count : 0u),
                             std::memory_order_release);
    os_unfair_lock_unlock(&_metaLock);
}
- (NSArray<NinpiaMTLResidencySet *> *)ninpiaResidencySetsSnapshot {
    if (_residencySetCount.load(std::memory_order_acquire) == 0u) {
        return nil;
    }
    os_unfair_lock_lock(&_metaLock);
    NSArray<NinpiaMTLResidencySet *> *snap =
        (_residencySets && _residencySets.count > 0u) ? [_residencySets allObjects] : nil;
    os_unfair_lock_unlock(&_metaLock);
    return snap;
}
- (void)setSkipRender:(BOOL)v { (void)v; }
- (BOOL)skipRender { return NO; }
- (void)setExecutionEnabled:(BOOL)v { (void)v; }
- (BOOL)executionEnabled { return YES; }
- (void)setProfilingEnabled:(BOOL)v { (void)v; }
- (BOOL)isProfilingEnabled { return NO; }
- (void)finish {
    if (_execQueue &&
        dispatch_get_specific(kNinpiaExecQueueSpecificKey) != (__bridge void *)self &&
        dispatch_get_specific(kNinpiaWaitQueueSpecificKey) != (__bridge void *)self) {
        dispatch_sync(_execQueue, ^{});
    }
    if (_waitQueue &&
        dispatch_get_specific(kNinpiaWaitQueueSpecificKey) != (__bridge void *)self) {
        dispatch_sync(_waitQueue, ^{});
    }
}
- (int)backgroundTrackingPID {
    os_unfair_lock_lock(&_metaLock);
    const int pid = _backgroundTrackingPID;
    os_unfair_lock_unlock(&_metaLock);
    return pid;
}
- (void)setBackgroundTrackingPID:(int)pid {
    os_unfair_lock_lock(&_metaLock);
    _backgroundTrackingPID = pid;
    os_unfair_lock_unlock(&_metaLock);
}
- (NSUInteger)qosLevel { return 2u; }
- (BOOL)commitsWithQoS { return NO; }
- (BOOL)commitSynchronously { return NO; }
- (BOOL)disableCrossQueueHazardTracking { return NO; }
- (BOOL)isOpenGLQueue { return NO; }
- (dispatch_queue_t)commitQueue { return nil; }

@end

/* --------------------------------------------------------------------------
 * NinpiaMTLCommandBuffer
 * -------------------------------------------------------------------------- */
@implementation NinpiaMTLCommandBuffer

- (instancetype)initWithQueue:(NinpiaMTLCommandQueue *)queue
           retainedReferences:(BOOL)retained {
    self = [super init];
    if (self) {
        _queue = queue;
        _device = queue ? queue->_device : nil;
        _batches = [NSMutableArray array];
        _scheduledHandlers = nil;
        _completedHandlers = nil;
        _presentations = nil;
        _status = MTLCommandBufferStatusNotEnqueued;
        _retainedReferences = retained;
        _committed = NO;
        if (pthread_mutex_init(&_stateLock, nullptr) != 0) {
            return nil;
        }
        if (pthread_cond_init(&_doneCond, nullptr) != 0) {
            pthread_mutex_destroy(&_stateLock);
            return nil;
        }
        _syncInit = true;
    }
    return self;
}

- (void)dealloc {
    if (_syncInit) {
        pthread_cond_destroy(&_doneCond);
        pthread_mutex_destroy(&_stateLock);
        _syncInit = false;
    }
}

- (id<MTLDevice>)device {
    return _device;
}

- (id<MTLCommandQueue>)commandQueue {
    return _queue;
}

- (BOOL)retainedReferences {
    return _retainedReferences;
}

- (NSString *)label {
    pthread_mutex_lock(&_stateLock);
    NSString *lbl = _label;
    pthread_mutex_unlock(&_stateLock);
    return lbl;
}

- (void)setLabel:(NSString *)label {
    NSString *copy = [label copy];
    pthread_mutex_lock(&_stateLock);
    _label = copy;
    pthread_mutex_unlock(&_stateLock);
}

- (MTLCommandBufferStatus)status {
    pthread_mutex_lock(&_stateLock);
    const MTLCommandBufferStatus st = _status;
    pthread_mutex_unlock(&_stateLock);
    return st;
}

- (NSError *)error {
    pthread_mutex_lock(&_stateLock);
    NSError *err = _error;
    pthread_mutex_unlock(&_stateLock);
    return err;
}

- (MTLCommandBufferErrorOption)errorOptions {
    return MTLCommandBufferErrorOptionNone;
}

- (id<MTLLogContainer>)logs {
    return nil;
}

- (CFTimeInterval)kernelStartTime {
    pthread_mutex_lock(&_stateLock);
    const CFTimeInterval t = _kernelStartTime;
    pthread_mutex_unlock(&_stateLock);
    return t;
}

- (CFTimeInterval)kernelEndTime {
    pthread_mutex_lock(&_stateLock);
    const CFTimeInterval t = _kernelEndTime;
    pthread_mutex_unlock(&_stateLock);
    return t;
}

- (CFTimeInterval)GPUStartTime {
    pthread_mutex_lock(&_stateLock);
    const CFTimeInterval t = _gpuStartTime;
    pthread_mutex_unlock(&_stateLock);
    return t;
}

- (CFTimeInterval)GPUEndTime {
    pthread_mutex_lock(&_stateLock);
    const CFTimeInterval t = _gpuEndTime;
    pthread_mutex_unlock(&_stateLock);
    return t;
}

- (void)enqueue {
    pthread_mutex_lock(&_stateLock);
    if (_status == MTLCommandBufferStatusNotEnqueued) {
        _status = MTLCommandBufferStatusEnqueued;
    }
    pthread_mutex_unlock(&_stateLock);
}

- (void)commitAndHold {
    [self commit];
}

- (BOOL)commitAndWaitUntilSubmitted {
    [self commit];
    if (ninpia_is_windowserver()) {
        const char *envWait = getenv("NINPIA_WS_WAIT_COMPLETION");
        const bool forceWait = (envWait && envWait[0] != '\0' && strcmp(envWait, "0") != 0);
        const bool kernelWaits = ninpia_ws_kernel_waits(_device ? _device->_dev : nullptr);
        pthread_mutex_lock(&_stateLock);
        const bool writesSurf = _writesIOSurfaces ? true : false;
        const bool allowEarly = _wsAllowEarlySchedule ? true : false;
        pthread_mutex_unlock(&_stateLock);
        if (phx::ninpia_ws_commit_must_wait_completed(true, forceWait, kernelWaits,
                                                      writesSurf, allowEarly)) {
            [self waitUntilCompleted];
            return self.status != MTLCommandBufferStatusError;
        }
    }
    [self waitUntilScheduled];
    return self.status != MTLCommandBufferStatusError;
}

- (unsigned long long)protectionOptions { return 0ull; }
- (void)setProtectionOptions:(unsigned long long)opts { (void)opts; }
- (unsigned long long)globalTraceObjectID {
    return static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(self));
}
- (void)setProfilingEnabled:(BOOL)v { (void)v; }
- (BOOL)isProfilingEnabled { return NO; }
- (void)useResidencySet:(id<MTLResidencySet>)r {
    if (![r isKindOfClass:[NinpiaMTLResidencySet class]]) return;
    NinpiaMTLResidencySet *rs = static_cast<NinpiaMTLResidencySet *>(r);
    NSArray<id<MTLAllocation>> *snap = [rs ninpiaCommittedSnapshot];
    pthread_mutex_lock(&_stateLock);
    if (!_committed) {
        if (!_residencyRetained) _residencyRetained = [NSMutableArray array];
        [_residencyRetained addObject:rs];
        if (snap.count > 0u) [_residencyRetained addObject:snap];
    }
    pthread_mutex_unlock(&_stateLock);
}
- (void)useResidencySets:(const id<MTLResidencySet> __unsafe_unretained [])r count:(NSUInteger)n {
    if (!r || n == 0u) return;
    for (NSUInteger i = 0u; i < n; ++i) {
        if (r[i]) [self useResidencySet:r[i]];
    }
}
- (NSMutableDictionary *)userDictionary {
    pthread_mutex_lock(&_stateLock);
    if (!_userDictionary) {
        _userDictionary = [NSMutableDictionary dictionary];
    }
    NSMutableDictionary *d = _userDictionary;
    pthread_mutex_unlock(&_stateLock);
    return d;
}

- (void)addScheduledHandler:(MTLCommandBufferHandler)block {
    if (!block) return;
    MTLCommandBufferHandler cbBlock = [block copy];
    bool alreadyScheduled = false;
    pthread_mutex_lock(&_stateLock);
    if (_status >= MTLCommandBufferStatusScheduled) {
        alreadyScheduled = true;
    } else {
        if (!_scheduledHandlers) _scheduledHandlers = [NSMutableArray array];
        [_scheduledHandlers addObject:cbBlock];
    }
    pthread_mutex_unlock(&_stateLock);
    if (alreadyScheduled) {
        dispatch_queue_t q = _queue ? [_queue ninpiaHandlerQueue]
                                    : dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
        dispatch_async(q, ^{
            cbBlock(self);
        });
    }
}

- (void)addCompletedHandler:(MTLCommandBufferHandler)block {
    if (!block) return;
    MTLCommandBufferHandler cbBlock = [block copy];
    bool alreadyDone = false;
    pthread_mutex_lock(&_stateLock);
    if (_status >= MTLCommandBufferStatusCompleted) {
        alreadyDone = true;
    } else {
        if (!_completedHandlers) _completedHandlers = [NSMutableArray array];
        [_completedHandlers addObject:cbBlock];
    }
    pthread_mutex_unlock(&_stateLock);
    if (alreadyDone) {
        dispatch_queue_t q = _queue ? [_queue ninpiaHandlerQueue]
                                    : dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
        dispatch_async(q, ^{
            cbBlock(self);
        });
    }
}

- (void)ninpiaRecordPresentation:(dispatch_block_t)block {
    if (!block) return;
    dispatch_block_t copy = [block copy];
    pthread_mutex_lock(&_stateLock);
    if (!_committed) {
        if (!_presentations) _presentations = [NSMutableArray array];
        [_presentations addObject:copy];
    }
    pthread_mutex_unlock(&_stateLock);
}

- (void)presentDrawable:(id<MTLDrawable>)drawable {
    if (!drawable) return;
    [self ninpiaRecordPresentation:^{
        [drawable present];
    }];
}

- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)presentationTime {
    if (!drawable) return;
    [self ninpiaRecordPresentation:^{
        [drawable presentAtTime:presentationTime];
    }];
}

- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration {
    if (!drawable) return;
    [self ninpiaRecordPresentation:^{
        [drawable presentAfterMinimumDuration:duration];
    }];
}

- (void)pushDebugGroup:(NSString *)string {
    (void)string;
}

- (void)popDebugGroup {
}

- (void)ninpiaAppendBatch:(id)batch {
    if (!batch) return;
    pthread_mutex_lock(&_stateLock);
    if (!_committed) {
        [_batches addObject:batch];
    }
    pthread_mutex_unlock(&_stateLock);
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoder {
    return [[NinpiaMTLComputeCommandEncoder alloc] initWithCommandBuffer:self
                                                         dispatchType:MTLDispatchTypeSerial];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)dispatchType {
    return [[NinpiaMTLComputeCommandEncoder alloc] initWithCommandBuffer:self
                                                         dispatchType:dispatchType];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)computePassDescriptor {
    return [[NinpiaMTLComputeCommandEncoder alloc] initWithCommandBuffer:self
                                                           descriptor:computePassDescriptor];
}

- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)renderPassDescriptor {
    return [[NinpiaMTLRenderCommandEncoder alloc] initWithCommandBuffer:self
                                                          descriptor:renderPassDescriptor];
}

- (id<MTLParallelRenderCommandEncoder>)parallelRenderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)renderPassDescriptor {
    return [[NinpiaMTLParallelRenderCommandEncoder alloc] initWithCommandBuffer:self
                                                                  descriptor:renderPassDescriptor];
}

- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
    return [[NinpiaMTLBlitCommandEncoder alloc] initWithCommandBuffer:self];
}

- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoder {
    return [[NinpiaMTLResourceStateCommandEncoder alloc] initWithCommandBuffer:self];
}

- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoderWithDescriptor:(MTLResourceStatePassDescriptor *)descriptor {
    (void)descriptor;
    return [[NinpiaMTLResourceStateCommandEncoder alloc] initWithCommandBuffer:self];
}

- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoder {
    return [[NinpiaMTLAccelerationStructureCommandEncoder alloc] initWithCommandBuffer:self];
}

- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoderWithDescriptor:(MTLAccelerationStructurePassDescriptor *)descriptor {
    (void)descriptor;
    return [[NinpiaMTLAccelerationStructureCommandEncoder alloc] initWithCommandBuffer:self];
}

- (id<MTLBlitCommandEncoder>)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)blitPassDescriptor {
    return [[NinpiaMTLBlitCommandEncoder alloc] initWithCommandBuffer:self
                                                        descriptor:blitPassDescriptor];
}

- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (!event) return;
    NinpiaEventBatch *b = [[NinpiaEventBatch alloc] init];
    b->_event = event;
    b->_value = value;
    b->_isSignal = YES;
    [self ninpiaAppendBatch:b];
}

- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (!event) return;
    NinpiaEventBatch *b = [[NinpiaEventBatch alloc] init];
    b->_event = event;
    b->_value = value;
    b->_isSignal = NO;
    [self ninpiaAppendBatch:b];
}

- (void)waitUntilScheduled {
    if (_queue) {
        [_queue ninpiaWakeCoalesceWait];
    }
    pthread_mutex_lock(&_stateLock);
    const pthread_t selfThr = pthread_self();
    while (_committed &&
           ((_status < MTLCommandBufferStatusScheduled &&
             _status != MTLCommandBufferStatusError) ||
            (!_schedHandlersDone &&
             !(_hasSchedHandlerThread && pthread_equal(_schedHandlerThread, selfThr)) &&
             !(_hasCompHandlerThread && pthread_equal(_compHandlerThread, selfThr))))) {
        pthread_cond_wait(&_doneCond, &_stateLock);
    }
    pthread_mutex_unlock(&_stateLock);
}

- (void)waitUntilCompleted {
    if (_queue) {
        [_queue ninpiaWakeCoalesceWait];
    }
    pthread_mutex_lock(&_stateLock);
    const pthread_t selfThr = pthread_self();
    while (_committed &&
           ((_status < MTLCommandBufferStatusCompleted &&
             _status != MTLCommandBufferStatusError) ||
            (!_compHandlersDone &&
             !(_hasCompHandlerThread && pthread_equal(_compHandlerThread, selfThr)) &&
             !(_hasSchedHandlerThread && pthread_equal(_schedHandlerThread, selfThr))))) {
        pthread_cond_wait(&_doneCond, &_stateLock);
    }
    pthread_mutex_unlock(&_stateLock);
}

/* --------------------------------------------------------------------------
 * M9A ICB expansion helpers (called under _device->_gpuSubmitLock)
 * -------------------------------------------------------------------------- */
static int ninpia_read_icb_exec_range(NinpiaExecCtx &ctx,
                                   NinpiaMTLIndirectCommandBuffer *icb,
                                   NSRange directRange,
                                   NinpiaMTLBuffer *rangeBuf,
                                   NSUInteger rangeOff,
                                   uint32_t *outLoc,
                                   uint32_t *outLen,
                                   NSString **outErr) {
    if (!icb || !icb->_slotBo || !icb->_slotBo->cpu_ptr) {
        if (outErr) *outErr = @"executeCommandsInBuffer: invalid indirect command buffer";
        return EINVAL;
    }
    uint32_t loc = 0u, len = 0u;
    if (rangeBuf) {
        if (!rangeBuf->_bo) {
            if (outErr) *outErr = @"executeCommandsInBuffer: indirect range buffer missing BO";
            return EINVAL;
        }
        if ((rangeOff & 3u) != 0u) {
            if (outErr) *outErr = @"executeCommandsInBuffer: indirectBufferOffset must be 4-byte aligned";
            return EINVAL;
        }
        uint64_t endOff = 0ull;
        if (!add_u64_checked(rangeOff, 8ull, &endOff) || endOff > rangeBuf->_length) {
            if (outErr) *outErr = @"executeCommandsInBuffer: indirect range buffer out of bounds";
            return EINVAL;
        }
        uint8_t *cpu = ninpia_buf_cpu_ptr(rangeBuf);
        if (cpu) {
            MTLIndirectCommandBufferExecutionRange r{};
            memcpy(&r, cpu + rangeOff, sizeof(r));
            loc = r.location;
            len = r.length;
        } else {
            /* VRAM-only StorageModePrivate indirect range buffer: 8-byte CP DMA readback. */
            void *stgCpu = nullptr;
            uint64_t stgVa = 0ull;
            int rc = ctx.alloc_ring(16u, 16u, &stgCpu, &stgVa);
            if (rc != 0) return rc;
            memset(stgCpu, 0, 16u);
            pm4_cmdbuf_t rcb{};
            uint64_t rib_va = 0ull;
            rc = ctx.begin_ib_slot(&rcb, &rib_va);
            if (rc != 0) return rc;
            int erc = pm4_emit_acquire_mem_gfx11(&rcb, GFX11_GCR_CNTL_COMPUTE_ALL);
            if (erc == 0) {
                erc = pm4_emit_dma_data_copy(&rcb, ninpia_va_canonical(stgVa),
                                             ninpia_va_canonical(ninpia_buf_gpu_va(rangeBuf, rangeOff)), 8u);
            }
            if (erc == 0) {
                erc = pm4_emit_acquire_mem_gfx11(&rcb, GFX11_GCR_CNTL_COMPUTE_ALL);
            }
            if (erc != 0) return -erc;
            rc = ctx.submit_and_wait(NINPIA_AMDGPU_HW_IP_GFX, rib_va, &rcb);
            if (rc != 0) return rc;
            MTLIndirectCommandBufferExecutionRange r{};
            memcpy(&r, stgCpu, sizeof(r));
            loc = r.location;
            len = r.length;
        }
    } else {
        loc = (directRange.location > UINT32_MAX) ? UINT32_MAX : static_cast<uint32_t>(directRange.location);
        len = (directRange.length > UINT32_MAX) ? UINT32_MAX : static_cast<uint32_t>(directRange.length);
    }
    const uint32_t maxSz = static_cast<uint32_t>(icb->_size);
    if (loc >= maxSz || len == 0u) {
        *outLoc = 0u;
        *outLen = 0u;
        return 0;
    }
    if (len > maxSz - loc) {
        len = maxSz - loc;
    }
    *outLoc = loc;
    *outLen = len;
    return 0;
}

static int ninpia_expand_compute_icb(NinpiaMTLDevice *dev,
                                  const NinpiaComputeDispatchRec &tmpl,
                                  uint32_t loc,
                                  uint32_t len,
                                  std::vector<NinpiaComputeDispatchRec> &outList,
                                  NSString **outErr) {
    NinpiaMTLIndirectCommandBuffer *icb = tmpl.icb;
    const uint8_t *slotBase = static_cast<const uint8_t *>(icb->_slotBo->cpu_ptr) + NINPIA_ICB_HEADER_BYTES;
    outList.reserve(outList.size() + len);
    for (uint32_t i = 0u; i < len; ++i) {
        ninpia_icb_slot_t s{};
        memcpy(&s, slotBase + static_cast<size_t>(loc + i) * NINPIA_ICB_SLOT_SIZE, sizeof(s));
        if (s.cmd_type != NINPIA_ICB_CMD_DISPATCH_TG &&
            s.cmd_type != NINPIA_ICB_CMD_DISPATCH_THREADS) {
            continue;
        }
        NinpiaMTLComputePipelineState *pso = nil;
        if (icb->_inheritPipelineState) {
            pso = tmpl.pso;
        } else if ((s.flags & NINPIA_ICB_FLAG_HAS_PSO) != 0u && s.pso_id != 0ull) {
            pso = [dev ninpiaLookupGpuHandle:s.pso_id expectedClass:[NinpiaMTLComputePipelineState class]];
        } else {
            pso = tmpl.pso;
        }
        if (!pso) {
            if (outErr) *outErr = @"compute ICB slot missing valid compute pipeline state";
            return EINVAL;
        }
        NinpiaComputeDispatchRec c{};
        c.pso = pso;
        c.gridDim = MTLSizeMake(s.count_or_gx, s.start_or_gy, s.inst_or_gz);
        c.threadsPerTG = MTLSizeMake(s.base_inst_or_tx, s.ty, s.tz);
        c.isDispatchThreads = (s.cmd_type == NINPIA_ICB_CMD_DISPATCH_THREADS);
        c.imageblockWidth = tmpl.imageblockWidth;
        c.imageblockHeight = tmpl.imageblockHeight;
        if (s.stage2.compute.stage_in_size[0] != 0u || s.stage2.compute.stage_in_size[1] != 0u ||
            s.stage2.compute.stage_in_size[2] != 0u || s.stage2.compute.stage_in_origin[0] != 0u ||
            s.stage2.compute.stage_in_origin[1] != 0u || s.stage2.compute.stage_in_origin[2] != 0u) {
            c.hasStageInRegion = YES;
            for (int si = 0; si < 3; ++si) {
                c.stageInOrigin[si] = s.stage2.compute.stage_in_origin[si];
                c.stageInSize[si] = s.stage2.compute.stage_in_size[si];
            }
        } else {
            c.hasStageInRegion = tmpl.hasStageInRegion;
            for (int si = 0; si < 3; ++si) {
                c.stageInOrigin[si] = tmpl.stageInOrigin[si];
                c.stageInSize[si] = tmpl.stageInSize[si];
            }
        }
        c.barrierBeforeDispatch = ((s.flags & NINPIA_ICB_FLAG_BARRIER) != 0u) ||
                                  (i == 0u && tmpl.barrierBeforeDispatch);
        if (s.buf_mask == 0u && s.fs_or_tg_mask == 0u && icb->_inheritBuffers) {
            c.state = tmpl.state ? tmpl.state : ninpia_empty_stage_snapshot();
        } else {
            NinpiaStageBuilder sb;
            sb.copyFromSnapshot(tmpl.state.get(),
                                icb->_inheritBuffers ? true : false,
                                icb->_inheritBuffers ? true : false);
            for (uint32_t bm = s.buf_mask; bm; ) {
                const uint32_t b = static_cast<uint32_t>(__builtin_ctz(bm));
                bm &= (bm - 1u);
                if (s.buf_va[b] != 0ull) {
                    const NSUInteger st =
                        ((s.stride_mask & (1u << b)) != 0u && s.buf_stride[b] != NINPIA_ICB_STRIDE_UNSET)
                            ? s.buf_stride[b]
                            : 0u;
                    sb.setRawVa(ninpia_va_canonical(s.buf_va[b]),
                                s.buf_size[b] ? static_cast<uint64_t>(s.buf_size[b])
                                              : NINPIA_ICB_DEFAULT_RAW_BUF_SIZE,
                                st, nil, b);
                }
            }
            for (uint32_t tgm = s.fs_or_tg_mask; tgm; ) {
                const uint32_t b = static_cast<uint32_t>(__builtin_ctz(tgm));
                tgm &= (tgm - 1u);
                sb.setTgMem(s.stage2.compute.tg_mem_len[b], b);
            }
            c.state = sb.snapshot();
        }
        if (ninpia_diag_level() >= 2 && i < 16u) {
            NSString *fnName = (pso && pso->_function && pso->_function->_name)
                                   ? pso->_function->_name
                                   : @"?";
            ninpia_diag_log("icb compute[%u/%u] fn=%s grid=%ux%ux%u tg=%ux%ux%u bufMask=0x%x barrier=%d inhPso=%d inhBuf=%d",
                         loc + i, len, fnName.UTF8String,
                         s.count_or_gx, s.start_or_gy, s.inst_or_gz,
                         s.base_inst_or_tx, s.ty, s.tz,
                         s.buf_mask, (int)c.barrierBeforeDispatch,
                         (int)icb->_inheritPipelineState, (int)icb->_inheritBuffers);
        }
        outList.push_back(std::move(c));
    }
    return 0;
}

static int ninpia_expand_render_icb(NinpiaMTLDevice *dev,
                                 const NinpiaRenderDrawRec &tmpl,
                                 uint32_t loc,
                                 uint32_t len,
                                 std::vector<NinpiaRenderDrawRec> &outList,
                                 NSString **outErr) {
    NinpiaMTLIndirectCommandBuffer *icb = tmpl.icb;
    const uint8_t *slotBase = static_cast<const uint8_t *>(icb->_slotBo->cpu_ptr) + NINPIA_ICB_HEADER_BYTES;
    outList.reserve(outList.size() + len);
    for (uint32_t i = 0u; i < len; ++i) {
        ninpia_icb_slot_t s{};
        memcpy(&s, slotBase + static_cast<size_t>(loc + i) * NINPIA_ICB_SLOT_SIZE, sizeof(s));
        if (s.cmd_type != NINPIA_ICB_CMD_DRAW && s.cmd_type != NINPIA_ICB_CMD_DRAW_INDEXED) {
            continue;
        }
        NinpiaMTLRenderPipelineState *pso = nil;
        if (icb->_inheritPipelineState) {
            pso = tmpl.pso;
        } else if ((s.flags & NINPIA_ICB_FLAG_HAS_PSO) != 0u && s.pso_id != 0ull) {
            pso = [dev ninpiaLookupGpuHandle:s.pso_id expectedClass:[NinpiaMTLRenderPipelineState class]];
        } else {
            pso = tmpl.pso;
        }
        if (!pso) {
            if (outErr) *outErr = @"render ICB slot missing valid render pipeline state";
            return EINVAL;
        }
        NinpiaRenderDrawRec d{};
        d.pso = pso;
        d.primType = static_cast<MTLPrimitiveType>(s.prim_type);
        d.instanceCount = s.inst_or_gz;
        d.baseInstance = s.base_inst_or_tx;
        if (s.cmd_type == NINPIA_ICB_CMD_DRAW_INDEXED) {
            d.isIndexed = YES;
            d.indexType = ((s.flags & NINPIA_ICB_FLAG_INDEX_U32) != 0u)
                              ? MTLIndexTypeUInt32
                              : MTLIndexTypeUInt16;
            d.indexCount = s.count_or_gx;
            d.baseVertex = static_cast<int32_t>(s.start_or_gy);
            d.rawIndexBufVA = ninpia_va_canonical(s.index_buf_va);
            d.rawIndexMaxCount = s.index_max_count ? s.index_max_count : 0x3FFFFFFFu;
        } else {
            d.isIndexed = NO;
            d.vertexStart = s.start_or_gy;
            d.vertexCount = s.count_or_gx;
        }

        if (s.buf_mask == 0u && icb->_inheritBuffers) {
            d.vsState = tmpl.vsState ? tmpl.vsState : ninpia_empty_stage_snapshot();
        } else {
            NinpiaStageBuilder vsb;
            vsb.copyFromSnapshot(tmpl.vsState.get(), icb->_inheritBuffers ? true : false, false);
            for (uint32_t bm = s.buf_mask; bm; ) {
                const uint32_t b = static_cast<uint32_t>(__builtin_ctz(bm));
                bm &= (bm - 1u);
                if (s.buf_va[b] != 0ull) {
                    const NSUInteger st =
                        ((s.stride_mask & (1u << b)) != 0u && s.buf_stride[b] != NINPIA_ICB_STRIDE_UNSET)
                            ? s.buf_stride[b]
                            : 0u;
                    vsb.setRawVa(ninpia_va_canonical(s.buf_va[b]),
                                 s.buf_size[b] ? static_cast<uint64_t>(s.buf_size[b])
                                               : NINPIA_ICB_DEFAULT_RAW_BUF_SIZE,
                                 st, nil, b);
                }
            }
            d.vsState = vsb.snapshot();
        }
        if (s.fs_or_tg_mask == 0u && icb->_inheritBuffers) {
            d.fsState = tmpl.fsState ? tmpl.fsState : ninpia_empty_stage_snapshot();
        } else {
            NinpiaStageBuilder fsb;
            fsb.copyFromSnapshot(tmpl.fsState.get(), icb->_inheritBuffers ? true : false, false);
            for (uint32_t fm = s.fs_or_tg_mask; fm; ) {
                const uint32_t b = static_cast<uint32_t>(__builtin_ctz(fm));
                fm &= (fm - 1u);
                if (s.stage2.fs_buf_va[b] != 0ull) {
                    fsb.setRawVa(ninpia_va_canonical(s.stage2.fs_buf_va[b]),
                                 s.fs_buf_size[b] ? static_cast<uint64_t>(s.fs_buf_size[b])
                                                  : NINPIA_ICB_DEFAULT_RAW_BUF_SIZE,
                                 0u, nil, b);
                }
            }
            d.fsState = fsb.snapshot();
        }
        d.hasBlendColor = tmpl.hasBlendColor;
        memcpy(d.blendColor, tmpl.blendColor, sizeof(d.blendColor));
        d.depthStencilState = tmpl.depthStencilState;
        if (!icb->_inheritDepthStencilState && (s.flags & NINPIA_ICB_FLAG_HAS_DSS) != 0u) {
            d.depthStencilState =
                s.dss_id ? [dev ninpiaLookupGpuHandle:s.dss_id expectedClass:[NinpiaMTLDepthStencilState class]] : nil;
        }
        d.stencilRefFront = tmpl.stencilRefFront;
        d.stencilRefBack = tmpl.stencilRefBack;
        d.hasViewport = tmpl.hasViewport;
        d.viewport = tmpl.viewport;
        d.hasScissor = tmpl.hasScissor;
        d.scissor = tmpl.scissor;
        d.cullMode = (!icb->_inheritCullMode && (s.flags & NINPIA_ICB_FLAG_HAS_CULL) != 0u)
                         ? static_cast<MTLCullMode>(s.cull_mode)
                         : tmpl.cullMode;
        d.frontFacingWinding = (!icb->_inheritFrontFacingWinding && (s.flags & NINPIA_ICB_FLAG_HAS_WINDING) != 0u)
                                   ? static_cast<MTLWinding>(s.front_winding)
                                   : tmpl.frontFacingWinding;
        d.triangleFillMode = (!icb->_inheritTriangleFillMode && (s.flags & NINPIA_ICB_FLAG_HAS_FILL) != 0u)
                                 ? static_cast<MTLTriangleFillMode>(s.fill_mode)
                                 : tmpl.triangleFillMode;
        d.depthClipMode = (!icb->_inheritDepthClipMode && (s.flags & NINPIA_ICB_FLAG_HAS_DEPTH_CLIP) != 0u)
                              ? static_cast<MTLDepthClipMode>(s.depth_clip_mode)
                              : tmpl.depthClipMode;
        if (!icb->_inheritDepthBias && (s.flags & NINPIA_ICB_FLAG_HAS_DEPTH_BIAS) != 0u) {
            d.depthBias = s.depth_bias;
            d.depthBiasSlopeScale = s.depth_bias_slope;
            d.depthBiasClamp = s.depth_bias_clamp;
        } else {
            d.depthBias = tmpl.depthBias;
            d.depthBiasSlopeScale = tmpl.depthBiasSlopeScale;
            d.depthBiasClamp = tmpl.depthBiasClamp;
        }
        d.barrierBeforeDraw = ((s.flags & NINPIA_ICB_FLAG_BARRIER) != 0u) ||
                              (i == 0u && tmpl.barrierBeforeDraw);
        outList.push_back(std::move(d));
    }
    return 0;
}

/* M9C: Lazy-compile precompiled compute tessellator PSO from kNinpiaBlitExtMetallib. */
struct NinpiaTessKernelParams {
    uint32_t patch_count;
    uint32_t instance_count;
    uint32_t patch_start;
    uint32_t base_instance;
    uint32_t has_patch_idx_buf;
    uint32_t has_indirect_args;
    uint32_t factor_step_func;
    uint32_t factor_inst_stride;
    uint32_t partition_mode;
    uint32_t output_winding_cw;
    float max_factor;
    float factor_scale;
    uint32_t max_out_verts;
    uint32_t pad0;
    uint32_t pad1;
    uint32_t pad2;
};
static_assert(sizeof(NinpiaTessKernelParams) == 64u, "NinpiaTessKernelParams must be 64 bytes");

static NinpiaMTLComputePipelineState *ninpia_get_tess_pso(NinpiaMTLDevice *dev, bool isTri) {
    if (!dev) return nil;
    NSString *key = isTri ? @"ninpia_tess_tri_kernel" : @"ninpia_tess_quad_kernel";
    id cached = ninpia_get_ext_aux_pso(dev, key);
    if (cached && [cached isKindOfClass:[NinpiaMTLComputePipelineState class]]) {
        return static_cast<NinpiaMTLComputePipelineState *>(cached);
    }
    if (!ninpia_ensure_ext_blit_kernels(dev)) return nil;
    id<MTLLibrary> lib = nil;
    pthread_mutex_lock(&dev->_lock);
    lib = dev->_blitExtLib;
    pthread_mutex_unlock(&dev->_lock);
    if (!lib) return nil;

    id hit = ninpia_get_ext_aux_pso(dev, key);
    if (hit && [hit isKindOfClass:[NinpiaMTLComputePipelineState class]]) {
        return static_cast<NinpiaMTLComputePipelineState *>(hit);
    }

    id<MTLFunction> fn = [lib newFunctionWithName:key];
    if (!fn) return nil;
    NSError *err = nil;
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!pso || ![pso isKindOfClass:[NinpiaMTLComputePipelineState class]]) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("M9C tess PSO %s compile failed: %s",
                         key.UTF8String, err ? err.localizedDescription.UTF8String : "nil");
        }
        return nil;
    }
    ninpia_set_ext_aux_pso(dev, key, pso);
    return static_cast<NinpiaMTLComputePipelineState *>(pso);
}

static int ninpia_prepare_patch_draws(NinpiaMTLDevice *dev,
                                   NinpiaExecCtx &ctx,
                                   std::vector<NinpiaRenderDrawRec> &draws,
                                   NSString **outErr) {
    bool anyPatch = false;
    for (const NinpiaRenderDrawRec &d : draws) {
        if (d.isPatchDraw) {
            anyPatch = true;
            break;
        }
    }
    if (!anyPatch) return 0;

    pm4_cmdbuf_t tcb{};
    uint64_t tib_va = 0u;
    bool tcb_open = false;

    for (NinpiaRenderDrawRec &d : draws) {
        if (!d.isPatchDraw) continue;
        NinpiaMTLRenderPipelineState *pso = d.pso;
        if (!pso || (pso->_vs.patch_type != 1u && pso->_vs.patch_type != 2u)) {
            if (outErr) *outErr = @"drawPatches requires a [[patch(quad/triangle, N)]] vertex shader";
            return EINVAL;
        }
        if (!d.tessFactorBuffer || !d.tessFactorBuffer->_bo ||
            d.tessFactorOffset >= d.tessFactorBuffer->_length) {
            if (outErr) *outErr = @"drawPatches missing valid tessellation factor buffer";
            return EINVAL;
        }

        if (!d.isIndirect &&
            (d.patchCount > UINT32_MAX || d.instanceCount > UINT32_MAX ||
             d.patchStart > UINT32_MAX || d.baseInstance > UINT32_MAX)) {
            if (outErr) *outErr = @"drawPatches counts exceed 32-bit range";
            return EINVAL;
        }
        uint32_t patchCount = static_cast<uint32_t>(d.patchCount);
        uint32_t instCount  = static_cast<uint32_t>(d.instanceCount);
        uint32_t patchStart = static_cast<uint32_t>(d.patchStart);
        uint32_t baseInst   = static_cast<uint32_t>(d.baseInstance);
        uint64_t indArgsVa  = 0ull;
        uint64_t indArgsLen = 0ull;

        if (d.isIndirect) {
            NinpiaMTLBuffer *ib = d.indirectBuffer;
            uint64_t indEnd = 0ull;
            if (!ib || !ib->_bo || (d.indirectOffset & 3u) != 0u ||
                !add_u64_checked(d.indirectOffset, sizeof(MTLDrawPatchIndirectArguments), &indEnd) ||
                indEnd > ib->_length) {
                if (outErr) *outErr = @"indirect drawPatches invalid indirectBuffer range";
                return EINVAL;
            }
            if (tcb_open && tcb.len_dw > 0u) {
                int src = ctx.submit_async(NINPIA_AMDGPU_HW_IP_GFX, tib_va, &tcb, nullptr);
                if (src != 0) return src;
                tcb_open = false;
            }
            {
                int wrc = ctx.drain_all_slots();
                if (wrc != 0) return wrc;
            }
            MTLDrawPatchIndirectArguments ia{};
            uint8_t *cpu = ninpia_buf_cpu_ptr(ib);
            if (cpu) {
                memcpy(&ia, cpu + d.indirectOffset, sizeof(ia));
            } else {
                void *stgCpu = nullptr;
                uint64_t stgVa = 0u;
                int arc = ctx.alloc_ring(16u, 16u, &stgCpu, &stgVa);
                if (arc != 0) return arc;
                pm4_cmdbuf_t rcb{};
                uint64_t rib_va = 0u;
                arc = ctx.begin_ib_slot(&rcb, &rib_va);
                if (arc != 0) return arc;
                int erc = pm4_emit_acquire_mem_gfx11(&rcb, GFX11_GCR_CNTL_COMPUTE_ALL);
                if (erc == 0) {
                    erc = pm4_emit_dma_data_copy(&rcb, ninpia_va_canonical(stgVa),
                                                 ninpia_va_canonical(ninpia_buf_gpu_va(ib, d.indirectOffset)),
                                                 static_cast<uint32_t>(sizeof(ia)));
                }
                if (erc == 0) {
                    erc = pm4_emit_acquire_mem_gfx11(&rcb, GFX11_GCR_CNTL_COMPUTE_ALL);
                }
                if (erc != 0) return -erc;
                arc = ctx.submit_and_wait(NINPIA_AMDGPU_HW_IP_GFX, rib_va, &rcb);
                if (arc != 0) return arc;
                memcpy(&ia, stgCpu, sizeof(ia));
            }
            patchCount = ia.patchCount;
            instCount  = ia.instanceCount;
            patchStart = ia.patchStart;
            baseInst   = ia.baseInstance;
            d.patchCount = patchCount;
            indArgsVa = ninpia_va_canonical(ninpia_buf_gpu_va(ib, d.indirectOffset));
            indArgsLen = ib->_length - d.indirectOffset;
        }

        const uint64_t totalPatches = static_cast<uint64_t>(patchCount) * static_cast<uint64_t>(instCount);
        if (totalPatches == 0ull) {
            d.tessSkipped = YES;
            continue;
        }
        if (totalPatches > UINT32_MAX) {
            if (outErr) *outErr = @"drawPatches total patch*instance count exceeds 32-bit range";
            return EINVAL;
        }

        const bool isTri = (pso->_vs.patch_type == 2u);
        NinpiaMTLComputePipelineState *tessPso = ninpia_get_tess_pso(dev, isTri);
        if (!tessPso) {
            if (outErr) *outErr = @"failed to load builtin compute tessellator PSO";
            return EIO;
        }

        const uint64_t maxF = std::max<uint64_t>(1ull, std::min<uint64_t>(64ull, pso->_maxTessellationFactor));
        const uint64_t perPatchVerts = isTri
                                           ? (5ull * maxF * maxF + 12ull * maxF + 9ull)
                                           : (6ull * maxF * maxF + 12ull * maxF + 6ull);
        uint64_t wantVerts = 0ull;
        if (!mul_u64_checked(totalPatches, perPatchVerts, &wantVerts) || wantVerts > 1048576ull) {
            wantVerts = 1048576ull;
        }
        const uint32_t maxOutVerts = static_cast<uint32_t>(wantVerts);
        const uint64_t vbBytes = (static_cast<uint64_t>(maxOutVerts) * 32ull + 4095ull) & ~4095ull;

        ninpia_bo_t *outVb = nullptr;
        int brc = ninpia_bo_alloc(dev->_dev, vbBytes, 4096ull,
                               NINPIA_AMDGPU_GEM_DOMAIN_GTT, 0u, 0u, 0u, &outVb);
        if (brc == ENOMEM || brc == ENOSPC) {
            [dev ninpiaDrainCachesForBoPressure];
            brc = ninpia_bo_alloc(dev->_dev, vbBytes, 4096ull,
                               NINPIA_AMDGPU_GEM_DOMAIN_GTT, 0u, 0u, 0u, &outVb);
        }
        if (brc != 0 || !outVb) {
            if (outErr) *outErr = @"failed to allocate tessellation vertex scratch BO";
            return brc ? brc : ENOMEM;
        }
        ctx.extra_bos.push_back(outVb);

        void *drawArgsCpu = nullptr;
        uint64_t drawArgsVa = 0u;
        int rc = ctx.alloc_ring(16u, 16u, &drawArgsCpu, &drawArgsVa);
        if (rc != 0) return rc;
        uint32_t initArgs[4] = { 0u, 1u, 0u, 0u };
        memcpy(drawArgsCpu, initArgs, sizeof(initArgs));

        NinpiaTessKernelParams kp{};
        kp.patch_count        = patchCount;
        kp.instance_count     = instCount;
        kp.patch_start        = patchStart;
        kp.base_instance      = baseInst;
        kp.has_patch_idx_buf  = (d.patchIndexBuffer && d.patchIndexBuffer->_bo) ? 1u : 0u;
        kp.has_indirect_args  = d.isIndirect ? 1u : 0u;
        kp.factor_step_func   = static_cast<uint32_t>(pso->_tessFactorStepFunction);
        kp.factor_inst_stride = static_cast<uint32_t>(d.tessFactorInstanceStride);
        kp.partition_mode     = static_cast<uint32_t>(pso->_tessPartitionMode);
        kp.output_winding_cw  = (pso->_tessOutputWindingOrder == MTLWindingClockwise) ? 1u : 0u;
        kp.max_factor         = static_cast<float>(maxF);
        kp.factor_scale       = pso->_tessFactorScaleEnabled ? d.tessFactorScale : 1.0f;
        kp.max_out_verts      = maxOutVerts;

        void *paramCpu = nullptr;
        uint64_t paramVa = 0u;
        rc = ctx.alloc_ring(sizeof(kp), 16u, &paramCpu, &paramVa);
        if (rc != 0) return rc;
        memcpy(paramCpu, &kp, sizeof(kp));

        void *rtblCpu = nullptr;
        uint64_t rtblVa = 0u;
        rc = ctx.alloc_ring(NINPIA_RES_TABLE_MIN_BYTES, 256u, &rtblCpu, &rtblVa);
        if (rc != 0) return rc;
        memset(rtblCpu, 0, NINPIA_RES_TABLE_MIN_BYTES);
        uint64_t *tbl64 = static_cast<uint64_t *>(rtblCpu);

        const uint64_t factorVa = ninpia_va_canonical(ninpia_buf_gpu_va(d.tessFactorBuffer, d.tessFactorOffset));
        const uint64_t factorLen = d.tessFactorBuffer->_length - d.tessFactorOffset;
        uint64_t patchIdxVa = ninpia_va_canonical(paramVa);
        uint64_t patchIdxLen = sizeof(kp);
        if (kp.has_patch_idx_buf) {
            if (d.patchIndexBufferOffset >= d.patchIndexBuffer->_length) {
                if (outErr) *outErr = @"patchIndexBufferOffset out of bounds";
                return EINVAL;
            }
            patchIdxVa = ninpia_va_canonical(ninpia_buf_gpu_va(d.patchIndexBuffer, d.patchIndexBufferOffset));
            patchIdxLen = d.patchIndexBuffer->_length - d.patchIndexBufferOffset;
        }
        if (indArgsVa == 0ull) {
            indArgsVa = ninpia_va_canonical(paramVa);
            indArgsLen = sizeof(kp);
        }

        tbl64[0] = ninpia_va_canonical(paramVa); tbl64[32] = sizeof(kp);
        tbl64[1] = factorVa;                  tbl64[33] = factorLen;
        tbl64[2] = patchIdxVa;                tbl64[34] = patchIdxLen;
        tbl64[3] = indArgsVa;                 tbl64[35] = indArgsLen;
        tbl64[4] = ninpia_va_canonical(outVb->gpu_va); tbl64[36] = outVb->size;
        tbl64[5] = ninpia_va_canonical(drawArgsVa);    tbl64[37] = 16u;

        const uint32_t tgX = 32u;
        const uint32_t gridX = static_cast<uint32_t>((totalPatches + tgX - 1ull) / tgX);
        const ninpia_compiled_shader_t *sh = nullptr;
        uint64_t isaVa = 0ull;
        NSError *varErr = nil;
        if (![tessPso ninpiaVariantForWGX:tgX y:1u z:1u outShader:&sh outIsaVa:&isaVa error:&varErr] ||
            !sh || isaVa == 0ull) {
            if (outErr) *outErr = @"failed to obtain tessellator compute shader variant";
            return EIO;
        }

        if (!tcb_open || (tcb.cap_dw - tcb.len_dw < 128u)) {
            if (tcb_open && tcb.len_dw > 0u) {
                rc = ctx.submit_async(NINPIA_AMDGPU_HW_IP_GFX, tib_va, &tcb, nullptr);
                if (rc != 0) return rc;
            }
            rc = ctx.begin_ib_slot(&tcb, &tib_va);
            if (rc != 0) return rc;
            int aerc = ctx.emit_leading_acquire_if_needed(&tcb, GFX11_GCR_CNTL_COMPUTE_ALL);
            if (aerc != 0) return -aerc;
            tcb_open = true;
        }

        gfx11_compute_state_t cst{};
        cst.pgm_va = isaVa;
        cst.pgm_rsrc1 = sh->rsrc1;
        cst.pgm_rsrc2 = sh->rsrc2;
        cst.pgm_rsrc3 = sh->rsrc3;
        cst.num_thread_x = tgX;
        cst.num_thread_y = 1u;
        cst.num_thread_z = 1u;
        cst.emit_static_mgmt = true;
        cst.cu_en_se0 = 0xFFFFFFFFu;
        cst.user_data[0] = static_cast<uint32_t>(ninpia_va_canonical(rtblVa) & 0xFFFFFFFFu);
        cst.user_data[1] = static_cast<uint32_t>(ninpia_va_canonical(rtblVa) >> 32);
        cst.num_user_data = 2u;
        if (sh->user_sgpr_count >= 5u) {
            cst.user_data[2] = gridX;
            cst.user_data[3] = 1u;
            cst.user_data[4] = 1u;
            cst.num_user_data = 5u;
        }
        uint32_t dispInit = GFX11_TEST_KERNEL_DISPATCH_INITIATOR;
        if (sh->wave_size == 64u) dispInit &= ~GFX11_CDI_CS_W32_EN;

        int erc = pm4_emit_compute_state(&tcb, &cst);
        if (erc == 0) erc = pm4_emit_dispatch_direct(&tcb, gridX, 1u, 1u, dispInit);
        if (erc == 0) erc = pm4_emit_cs_partial_flush(&tcb);
        if (erc == 0) erc = pm4_emit_acquire_mem_gfx11(&tcb, GFX11_GCR_CNTL_COMPUTE_ALL);
        if (erc != 0) return -erc;

        d.tessOutVertsVA = ninpia_va_canonical(outVb->gpu_va);
        d.tessMaxOutVerts = maxOutVerts;
        d.tessIndirectDrawVA = ninpia_va_canonical(drawArgsVa);
        d.primType = MTLPrimitiveTypeTriangle;
    }

    if (tcb_open && tcb.len_dw > 0u) {
        int rc = ctx.submit_async(NINPIA_AMDGPU_HW_IP_GFX, tib_va, &tcb, nullptr);
        if (rc != 0) return rc;
    }
    return 0;
}

static int ninpia_prepare_mesh_draws(NinpiaMTLDevice *dev,
                                  NinpiaExecCtx &ctx,
                                  std::vector<NinpiaRenderDrawRec> &draws,
                                  NSString **outErr) {
    bool anyMesh = false;
    for (const NinpiaRenderDrawRec &d : draws) {
        if (d.isMeshDraw) {
            anyMesh = true;
            break;
        }
    }
    if (!anyMesh) return 0;

    for (NinpiaRenderDrawRec &d : draws) {
        if (!d.isMeshDraw) continue;
        NinpiaMTLRenderPipelineState *pso = d.pso;
        if (!pso || !pso->_isMeshPipeline) {
            if (outErr) *outErr = @"drawMesh requires a mesh render pipeline state";
            return EINVAL;
        }
        if (d.threadsPerMeshTG.width == 0u || d.threadsPerMeshTG.height == 0u ||
            d.threadsPerMeshTG.depth == 0u ||
            d.threadsPerMeshTG.width > 256u || d.threadsPerMeshTG.height > 256u ||
            d.threadsPerMeshTG.depth > 256u) {
            if (outErr) *outErr = @"threadsPerMeshThreadgroup must be 1..256 on GFX11";
            return EINVAL;
        }
        const uint64_t mProd = static_cast<uint64_t>(d.threadsPerMeshTG.width) *
                               static_cast<uint64_t>(d.threadsPerMeshTG.height) *
                               static_cast<uint64_t>(d.threadsPerMeshTG.depth);
        if (mProd == 0ull || mProd > 256ull) {
            if (outErr) *outErr = @"threadsPerMeshThreadgroup must be 1..256 on GFX11";
            return EINVAL;
        }

        if (!pso->_objFn) {
            if (!d.isIndirect) {
                uint64_t gx = d.meshGridDim.width;
                uint64_t gy = d.meshGridDim.height;
                uint64_t gz = d.meshGridDim.depth;
                if (d.isMeshThreads) {
                    /* Metal spec: without an object shader, drawMeshThreads rounds DOWN. */
                    gx /= d.threadsPerMeshTG.width;
                    gy /= d.threadsPerMeshTG.height;
                    gz /= d.threadsPerMeshTG.depth;
                }
                if (gx == 0ull || gy == 0ull || gz == 0ull) {
                    d.meshSkipped = YES;
                    continue;
                }
                if (gx > UINT32_MAX || gy > UINT32_MAX || gz > UINT32_MAX) {
                    if (outErr) *outErr = @"mesh grid dimensions exceed 32-bit range";
                    return EINVAL;
                }
                d.meshResolvedGrid[0] = static_cast<uint32_t>(gx);
                d.meshResolvedGrid[1] = static_cast<uint32_t>(gy);
                d.meshResolvedGrid[2] = static_cast<uint32_t>(gz);
            }
            continue;
        }

        /* Object + Mesh pipeline: run Object shader as a GFX11 Compute pre-pass. */
        const uint64_t otx = d.threadsPerObjTG.width;
        const uint64_t oty = d.threadsPerObjTG.height;
        const uint64_t otz = d.threadsPerObjTG.depth;
        if (otx == 0ull || oty == 0ull || otz == 0ull ||
            otx > 1024ull || oty > 1024ull || otz > 1024ull ||
            (otx * oty * otz) > 1024ull) {
            if (outErr) *outErr = @"threadsPerObjectThreadgroup must be 1..1024";
            return EINVAL;
        }

        uint32_t gx = 0u, gy = 0u, gz = 0u;
        uint32_t partX = 0u, partY = 0u, partZ = 0u;
        bool usePartialTG = false;
        if (d.isIndirect) {
            NinpiaMTLBuffer *ib = d.indirectBuffer;
            uint64_t indEnd = 0ull;
            if (!ib || !ib->_bo || (d.indirectOffset & 3u) != 0u ||
                !add_u64_checked(d.indirectOffset, sizeof(MTLDispatchThreadgroupsIndirectArguments), &indEnd) ||
                indEnd > ib->_length) {
                if (outErr) *outErr = @"indirect drawMesh invalid indirectBuffer range";
                return EINVAL;
            }
            {
                int wrc = ctx.drain_all_slots();
                if (wrc != 0) return wrc;
            }
            MTLDispatchThreadgroupsIndirectArguments ia{};
            uint8_t *cpu = ninpia_buf_cpu_ptr(ib);
            if (cpu) {
                memcpy(&ia, cpu + d.indirectOffset, sizeof(ia));
            } else {
                void *stgCpu = nullptr;
                uint64_t stgVa = 0u;
                int arc = ctx.alloc_ring(16u, 16u, &stgCpu, &stgVa);
                if (arc != 0) return arc;
                pm4_cmdbuf_t rcb{};
                uint64_t rib_va = 0u;
                arc = ctx.begin_ib_slot(&rcb, &rib_va);
                if (arc != 0) return arc;
                int erc = pm4_emit_acquire_mem_gfx11(&rcb, GFX11_GCR_CNTL_COMPUTE_ALL);
                if (erc == 0) {
                    erc = pm4_emit_dma_data_copy(&rcb, ninpia_va_canonical(stgVa),
                                                 ninpia_va_canonical(ninpia_buf_gpu_va(ib, d.indirectOffset)),
                                                 static_cast<uint32_t>(sizeof(ia)));
                }
                if (erc == 0) erc = pm4_emit_acquire_mem_gfx11(&rcb, GFX11_GCR_CNTL_COMPUTE_ALL);
                if (erc != 0) return -erc;
                arc = ctx.submit_and_wait(NINPIA_AMDGPU_HW_IP_GFX, rib_va, &rcb);
                if (arc != 0) return arc;
                memcpy(&ia, stgCpu, sizeof(ia));
            }
            gx = ia.threadgroupsPerGrid[0];
            gy = ia.threadgroupsPerGrid[1];
            gz = ia.threadgroupsPerGrid[2];
        } else if (d.isMeshThreads) {
            if (d.meshGridDim.width == 0u || d.meshGridDim.height == 0u || d.meshGridDim.depth == 0u) {
                d.meshSkipped = YES;
                continue;
            }
            if (d.meshGridDim.width > UINT32_MAX || d.meshGridDim.height > UINT32_MAX ||
                d.meshGridDim.depth > UINT32_MAX) {
                if (outErr) *outErr = @"object grid thread dimensions exceed 32-bit range";
                return EINVAL;
            }
            const uint64_t cgx = ((d.meshGridDim.width  - 1ull) / otx) + 1ull;
            const uint64_t cgy = ((d.meshGridDim.height - 1ull) / oty) + 1ull;
            const uint64_t cgz = ((d.meshGridDim.depth  - 1ull) / otz) + 1ull;
            if (cgx > UINT32_MAX || cgy > UINT32_MAX || cgz > UINT32_MAX) {
                if (outErr) *outErr = @"object grid dimensions exceed 32-bit range";
                return EINVAL;
            }
            gx = static_cast<uint32_t>(cgx);
            gy = static_cast<uint32_t>(cgy);
            gz = static_cast<uint32_t>(cgz);
            const uint32_t remX = static_cast<uint32_t>(d.meshGridDim.width  % otx);
            const uint32_t remY = static_cast<uint32_t>(d.meshGridDim.height % oty);
            const uint32_t remZ = static_cast<uint32_t>(d.meshGridDim.depth  % otz);
            usePartialTG = (remX != 0u || remY != 0u || remZ != 0u);
            if (usePartialTG) {
                /* GFX11 PARTIAL_TG_EN requires non-zero partial count on every axis. */
                partX = remX ? remX : static_cast<uint32_t>(otx);
                partY = remY ? remY : static_cast<uint32_t>(oty);
                partZ = remZ ? remZ : static_cast<uint32_t>(otz);
            }
        } else {
            if (d.meshGridDim.width > UINT32_MAX || d.meshGridDim.height > UINT32_MAX ||
                d.meshGridDim.depth > UINT32_MAX) {
                if (outErr) *outErr = @"object grid dimensions exceed 32-bit range";
                return EINVAL;
            }
            gx = static_cast<uint32_t>(d.meshGridDim.width);
            gy = static_cast<uint32_t>(d.meshGridDim.height);
            gz = static_cast<uint32_t>(d.meshGridDim.depth);
        }

        uint64_t totalObjTGs = 0ull;
        if (!mul_u64_checked(gx, gy, &totalObjTGs) || !mul_u64_checked(totalObjTGs, gz, &totalObjTGs)) {
            if (outErr) *outErr = @"object grid threadgroup count overflow";
            return EINVAL;
        }
        if (totalObjTGs == 0ull) {
            d.meshSkipped = YES;
            continue;
        }
        if (totalObjTGs > 65536ull) {
            if (outErr) *outErr = @"object grid exceeds 65536 threadgroups";
            return ENOTSUP;
        }

        const ninpia_compiled_shader_t *objSh = nullptr;
        uint64_t objVa = 0ull;
        NSError *varErr = nil;
        if (![pso ninpiaObjVariantForWGX:static_cast<uint32_t>(otx)
                                    y:static_cast<uint32_t>(oty)
                                    z:static_cast<uint32_t>(otz)
                               outObj:&objSh
                                outVa:&objVa
                                error:&varErr] ||
            !objSh || objVa == 0ull) {
            if (outErr) *outErr = varErr ? varErr.localizedDescription : @"failed compiling object shader variant";
            return EIO;
        }

        const NinpiaStageSnapshot *objSnap = d.objState.get();
        uint64_t totalLds = objSh->lds_bytes;
        if (objSnap && objSnap->tgMemMask != 0u) {
            const NinpiaTgEntry *tgd = objSnap->tgData();
            const uint32_t ntg = objSnap->numTgs();
            for (uint32_t ti = 0u; ti < ntg; ++ti) {
                if (tgd[ti].len > 0u) {
                    totalLds = (totalLds + 15ull) & ~15ull;
                    if (!add_u64_checked(totalLds, static_cast<uint64_t>(tgd[ti].len), &totalLds) ||
                        totalLds > 65536ull) {
                        if (outErr) *outErr = @"object threadgroup memory exceeds 64 KiB LDS limit";
                        return ENOTSUP;
                    }
                }
            }
        }
        const uint32_t ldsAlloc = static_cast<uint32_t>((totalLds + 1023ull) & ~1023ull) / 512u;
        const uint32_t rsrc2WithLds = (objSh->rsrc2 & ~(0x1FFu << 15)) | GFX11_RSRC2_LDS_SIZE(ldsAlloc);

        if (objSh->scratch_bytes_per_wave > 0u) {
            const uint32_t needWaveBytes = (objSh->scratch_bytes_per_wave + 255u) & ~255u;
            if (needWaveBytes > NINPIA_MAX_SCRATCH_BYTES_PER_WAVE) {
                if (outErr) *outErr = @"object shader scratch exceeds limit";
                return ENOTSUP;
            }
            if (!dev->_computeScratchBo || needWaveBytes > dev->_computeScratchWaveBytes) {
                if (ctx.has_pending_work()) {
                    int wrc = ctx.wait_pending_slot();
                    if (wrc != 0) return wrc;
                }
                if (dev->_computeScratchBo) {
                    int drc = ctx.drain_all_slots();
                    if (drc != 0) {
                        [dev ninpiaQuarantineBo:dev->_computeScratchBo];
                        dev->_computeScratchBo = nullptr;
                        dev->_computeScratchWaveBytes = 0u;
                        return drc;
                    }
                }
                const uint64_t boBytes = (static_cast<uint64_t>(kNinpiaPhoenixScratchWaves) * needWaveBytes + 4095ull) & ~4095ull;
                ninpia_bo_t *newScratch = nullptr;
                int src = ninpia_bo_alloc(dev->_dev, boBytes, 4096ull, NINPIA_AMDGPU_GEM_DOMAIN_GTT, 0u, 0u, 0u, &newScratch);
                if (src != 0 || !newScratch) {
                    if (outErr) *outErr = @"failed to allocate object shader scratch BO";
                    return src ? src : ENOMEM;
                }
                if (dev->_computeScratchBo) ninpia_bo_free(dev->_dev, dev->_computeScratchBo);
                dev->_computeScratchBo = newScratch;
                dev->_computeScratchWaveBytes = needWaveBytes;
            }
        }

        if (pso->_payloadMemoryLength > 32768u) {
            if (outErr) *outErr = @"object->mesh payloadMemoryLength exceeds 32 KiB limit";
            return ENOTSUP;
        }
        const uint32_t rawPayload = static_cast<uint32_t>(std::max<NSUInteger>(pso->_payloadMemoryLength, 256u));
        const uint32_t payloadStride = (rawPayload + 255u) & ~255u;
        const uint64_t payloadBoBytes = (totalObjTGs * static_cast<uint64_t>(payloadStride) + 4095ull) & ~4095ull;
        const uint64_t gridBoBytes = (totalObjTGs * 16ull + 4095ull) & ~4095ull;

        ninpia_bo_t *payloadBo = nullptr;
        int brc = ninpia_bo_alloc(dev->_dev, payloadBoBytes, 4096ull,
                               NINPIA_AMDGPU_GEM_DOMAIN_GTT, 0u, 0u, 0u, &payloadBo);
        if (brc == ENOMEM || brc == ENOSPC) {
            [dev ninpiaDrainCachesForBoPressure];
            brc = ninpia_bo_alloc(dev->_dev, payloadBoBytes, 4096ull,
                               NINPIA_AMDGPU_GEM_DOMAIN_GTT, 0u, 0u, 0u, &payloadBo);
        }
        if (brc != 0 || !payloadBo) {
            if (outErr) *outErr = @"failed to allocate object->mesh payload BO";
            return brc ? brc : ENOMEM;
        }
        ctx.extra_bos.push_back(payloadBo);

        ninpia_bo_t *gridBo = nullptr;
        brc = ninpia_bo_alloc(dev->_dev, gridBoBytes, 4096ull,
                           NINPIA_AMDGPU_GEM_DOMAIN_GTT, NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED, 1u, 0u, &gridBo);
        if (brc != 0 || !gridBo || !gridBo->cpu_ptr) {
            if (gridBo) ninpia_bo_free(dev->_dev, gridBo);
            if (outErr) *outErr = @"failed to allocate object mesh_grid_properties BO";
            return brc ? brc : ENOMEM;
        }
        memset(gridBo->cpu_ptr, 0, static_cast<size_t>(totalObjTGs * 16ull));
        ctx.extra_bos.push_back(gridBo);

        uint32_t objTexWriteMask[NINPIA_GFX_IMAGE_MASK_WORDS] = {};
        for (uint32_t bi = 0u; bi < objSh->num_bindings && bi < NINPIA_MAX_SHADER_BINDINGS; ++bi) {
            if (objSh->bindings[bi].kind == NINPIA_BIND_TEXTURE &&
                (objSh->bindings[bi].access_flags & 2u) != 0u &&
                objSh->bindings[bi].metal_index < NINPIA_GFX_MAX_TEX_SLOTS) {
                ninpia_tex_mask_set(objTexWriteMask, objSh->bindings[bi].metal_index);
            }
        }

        ninpia_mesh_info_t objInfo{};
        objInfo.payload_va = ninpia_va_canonical(payloadBo->gpu_va);
        objInfo.grid_out_va = ninpia_va_canonical(gridBo->gpu_va);
        objInfo.payload_stride = payloadStride;

        const uint32_t objGridThreads[3] = {
            static_cast<uint32_t>(d.meshGridDim.width),
            static_cast<uint32_t>(d.meshGridDim.height),
            static_cast<uint32_t>(d.meshGridDim.depth),
        };
        uint64_t objRtblVa = 0u;
        int rc = ninpia_populate_gfx_res_table(ctx,
                                            objSnap,
                                            objSh->inline_sampler_srds,
                                            objSh->num_inline_samplers,
                                            objTexWriteMask,
                                            /*write_attr_srd=*/false,
                                            0u, 0u,
                                            nullptr, nullptr, nullptr, 0u,
                                            /*write_vtx_strides=*/false,
                                            objSh->res_table_bytes,
                                            objSh->res_table_tex_slots,
                                            &objRtblVa,
                                            reinterpret_cast<const ninpia_tess_info_t *>(&objInfo),
                                            (d.isMeshThreads && objSh->uses_global_size) ? objGridThreads : nullptr);
        if (rc != 0) {
            if (outErr) *outErr = @"failed to populate object shader resource table";
            return rc;
        }

        pm4_cmdbuf_t ocb{};
        uint64_t oib_va = 0u;
        rc = ctx.begin_ib_slot(&ocb, &oib_va);
        if (rc != 0) return rc;
        int erc = ctx.emit_leading_acquire_if_needed(&ocb, GFX11_GCR_CNTL_COMPUTE_ALL);
        gfx11_compute_state_t cst{};
        cst.pgm_va = objVa;
        cst.pgm_rsrc1 = objSh->rsrc1;
        cst.pgm_rsrc2 = rsrc2WithLds;
        cst.pgm_rsrc3 = objSh->rsrc3;
        cst.num_thread_x = static_cast<uint32_t>(otx);
        cst.num_thread_y = static_cast<uint32_t>(oty);
        cst.num_thread_z = static_cast<uint32_t>(otz);
        cst.partial_thread_x = partX;
        cst.partial_thread_y = partY;
        cst.partial_thread_z = partZ;
        cst.emit_static_mgmt = true;
        cst.cu_en_se0 = 0xFFFFFFFFu;
        cst.user_data[0] = static_cast<uint32_t>(objRtblVa & 0xFFFFFFFFu);
        cst.user_data[1] = static_cast<uint32_t>(objRtblVa >> 32);
        cst.num_user_data = 2u;
        if (objSh->user_sgpr_count >= 5u) {
            cst.user_data[2] = gx;
            cst.user_data[3] = gy;
            cst.user_data[4] = gz;
            cst.num_user_data = 5u;
        }
        if (objSh->scratch_bytes_per_wave > 0u) {
            cst.scratch_va = dev->_computeScratchBo->gpu_va;
            cst.tmpring_size =
                GFX11_TMPRING_WAVES(kNinpiaPhoenixScratchWaves) |
                GFX11_TMPRING_WAVESIZE(dev->_computeScratchWaveBytes >> 8u);
        }
        uint32_t dispInit = GFX11_TEST_KERNEL_DISPATCH_INITIATOR;
        if (objSh->wave_size == 64u) dispInit &= ~GFX11_CDI_CS_W32_EN;
        if (usePartialTG) dispInit |= GFX11_CDI_PARTIAL_TG_EN;

        if (erc == 0) erc = pm4_emit_compute_state(&ocb, &cst);
        if (erc == 0) erc = pm4_emit_dispatch_direct(&ocb, gx, gy, gz, dispInit);
        if (erc == 0) erc = pm4_emit_cs_partial_flush(&ocb);
        if (erc == 0) erc = pm4_emit_acquire_mem_gfx11(&ocb, GFX11_GCR_CNTL_COMPUTE_ALL);
        if (erc != 0) return -erc;

        rc = ctx.submit_and_wait(NINPIA_AMDGPU_HW_IP_GFX, oib_va, &ocb);
        if (rc != 0) {
            if (outErr) *outErr = [NSString stringWithFormat:@"object shader dispatch failed (%d)", rc];
            return rc;
        }

        const uint32_t *gridOut = static_cast<const uint32_t *>(gridBo->cpu_ptr);
        std::vector<NinpiaMeshSubDispatch> subs;
        for (uint32_t oz = 0u; oz < gz; ++oz) {
            for (uint32_t oy = 0u; oy < gy; ++oy) {
                for (uint32_t ox = 0u; ox < gx; ++ox) {
                    const uint64_t oid = static_cast<uint64_t>(ox) +
                                         static_cast<uint64_t>(gx) * (static_cast<uint64_t>(oy) +
                                                                      static_cast<uint64_t>(gy) * oz);
                    const uint32_t mx = gridOut[oid * 4u + 0u];
                    const uint32_t my = gridOut[oid * 4u + 1u];
                    const uint32_t mz = gridOut[oid * 4u + 2u];
                    if (mx > 0u && my > 0u && mz > 0u) {
                        NinpiaMeshSubDispatch sd{};
                        sd.payloadVa = ninpia_va_canonical(payloadBo->gpu_va + oid * static_cast<uint64_t>(payloadStride));
                        sd.ox = ox; sd.oy = oy; sd.oz = oz;
                        sd.mx = mx; sd.my = my; sd.mz = mz;
                        subs.push_back(sd);
                    }
                }
            }
        }
        if (subs.empty()) {
            d.meshSkipped = YES;
        } else {
            d.meshSubDispatches = [NSData dataWithBytes:subs.data()
                                                 length:subs.size() * sizeof(NinpiaMeshSubDispatch)];
            d.meshPayloadStride = payloadStride;
        }
    }
    return 0;
}

/* --------------------------------------------------------------------------
 * Hardware Async Compute (Comp0 / MEC) eligibility helper
 * Opt-in via NINPIA_ASYNC_COMPUTE=1 (default OFF: universal Gfx0 already runs
 * compute across all 12 CUs with zero cross-queue/IOSurface/MEC ordering risk).
 * -------------------------------------------------------------------------- */
static bool ninpia_async_compute_enabled(NinpiaMTLDevice *dev) {
    static const bool sOptIn = []() {
        const char *dis = getenv("NINPIA_NO_ASYNC_COMPUTE");
        if (dis && dis[0] == '1' && dis[1] == '\0') return false;
        const char *en = getenv("NINPIA_ASYNC_COMPUTE");
        return (en && en[0] == '1' && en[1] == '\0');
    }();
    if (!sOptIn || !dev || !dev->_dev || ninpia_is_windowserver()) {
        return false;
    }
    if (dev->_compQueueDisabled.load(std::memory_order_acquire)) {
        return false;
    }
    const struct phxn_info *inf = ninpia_dev_info(dev->_dev);
    return (inf != nullptr && ((inf->flags & NINPIAN_INFO_COMP_READY) != 0u));
}

static bool ninpia_batches_can_use_comp0(NinpiaMTLDevice *dev,
                                         NSArray *batches,
                                         NSRange range,
                                         NSMutableSet<NinpiaMTLTexture *> *dirtyShadowOuts) {
    if (!ninpia_async_compute_enabled(dev) || !batches || range.length == 0u) {
        return false;
    }
    if (dirtyShadowOuts && dirtyShadowOuts.count > 0u) {
        return false;
    }
    /* MEC does not accept PKT3_SET_UCONFIG_REG (TA_CS_BC_BASE_ADDR). */
    if (dev->_borderColorBaseVa.load(std::memory_order_acquire) != 0ull) {
        return false;
    }
    const NSUInteger endBi = range.location + range.length;
    bool hasAnyDispatch = false;
    for (NSUInteger i = range.location; i < endBi; ++i) {
        id b = batches[i];
        if (![b isKindOfClass:[NinpiaComputeBatch class]]) {
            return false;
        }
        NinpiaComputeBatch *cb = static_cast<NinpiaComputeBatch *>(b);
        if (cb->_hasIcbExec || cb->_usedResources.count > 0u ||
            cb->_usedWriteShadowTextures.count > 0u) {
            return false;
        }
        for (const NinpiaComputeDispatchRec &d : cb->_dispatches) {
            if (d.isCounterSample || d.isIcbExec || d.isIndirect) {
                return false;
            }
            if (d.state) {
                if (d.state->hasShadowTex) {
                    return false;
                }
                const NinpiaTexEntry *texs = d.state->texData();
                const uint32_t nt = d.state->numTexs();
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    NinpiaMTLTexture *t = texs[ti].tex;
                    if (t && (t->_iosurface != nullptr || t->_iosurfaceShadow)) {
                        return false;
                    }
                }
            }
            hasAnyDispatch = true;
        }
    }
    return hasAnyDispatch;
}

/* --------------------------------------------------------------------------
 * Batch executors (called inside commit under _device->_gpuSubmitLock)
 * -------------------------------------------------------------------------- */
- (int)ninpiaExecComputeBatches:(NSArray *)batches
                       range:(NSRange)range
                         ctx:(NinpiaExecCtx &)ctx
             dirtyShadowOuts:(NSMutableSet<NinpiaMTLTexture *> *__strong &)dirtyShadowOuts
             useAsyncCompute:(BOOL)useAsyncCompute
                      errMsg:(NSString **)outErr {
    pm4_cmdbuf_t cb{};
    uint64_t ib_va = 0u;
    bool ib_open = false;
    bool emitted_static_mgmt = false;
    bool has_cur_state = false;
    uint64_t cur_pgm_va = 0u;
    uint32_t cur_rsrc1 = 0u, cur_rsrc2 = 0u, cur_rsrc3 = 0u;
    uint32_t cur_tgx = 0u, cur_tgy = 0u, cur_tgz = 0u;
    uint32_t cur_partx = 0u, cur_party = 0u, cur_partz = 0u;
    uint32_t cur_res_limits = 0u;
    uint64_t cur_scratch_va = 0u;
    uint32_t cur_tmpring = 0u;
    uint32_t cur_cs_ud[8] = {};
    uint32_t cur_cs_num_ud = 0u;
    /* M12E: Consecutive-dispatch compute resource-table deduplication via immutable NinpiaStageSnapshot. */
    bool has_prev_cs_rtbl = false;
    uint64_t prev_ctbl_va = 0u;
    uint32_t prev_cs_rtbl_bytes = 0u;
    uint32_t prev_cs_rtbl_tex_slots = 0u;
    const NinpiaStageSnapshot *prev_cs_snap = nullptr;
    uint32_t prev_cs_tex_wmask[NINPIA_GFX_IMAGE_MASK_WORDS] = {};
    uint32_t prev_cs_inline_srds[NINPIA_MAX_INLINE_SAMPLERS][4] = {};
    uint32_t prev_cs_num_inline = 0u;
    bool prev_cs_has_grid = false;
    uint32_t prev_cs_grid[3] = {};
    bool prev_cs_has_ib = false;
    uint32_t prev_cs_ib[4] = {};
    bool prev_cs_has_dyn_tg = false;
    uint32_t prev_cs_dyn_tg[NINPIA_GFX_MAX_BUF_SLOTS] = {};
    bool prev_cs_has_stage_in = false;
    uint32_t prev_cs_stage_in[8] = {};
    uint32_t ib_dispatches = 0u;
    uint64_t ib_wgs = 0u;
    NSString *last_fn = nil;
    uint32_t last_dw = 0u, last_vgpr = 0u, last_scr = 0u, last_rsrc2 = 0u;
    uint32_t last_gx = 0u, last_gy = 0u, last_gz = 0u;
    uint32_t last_tx = 0u, last_ty = 0u, last_tz = 0u;
    uint64_t last_lds = 0u;
    double ib_start_sec = 0.0;
    NSMutableSet<NSValue *> *batchSyncedKeys = nil;
    NSMutableArray<NinpiaMTLTexture *> *batchSyncedPending = nil;

    const bool isAsyncComp = useAsyncCompute ? true : false;
    const uint32_t computeIp = isAsyncComp ? NINPIA_AMDGPU_HW_IP_COMPUTE : NINPIA_AMDGPU_HW_IP_GFX;
    ninpia_bo_t *&devScratchBo = isAsyncComp ? self->_device->_asyncComputeScratchBo
                                             : self->_device->_computeScratchBo;
    uint32_t &devScratchWaveBytes = isAsyncComp ? self->_device->_asyncComputeScratchWaveBytes
                                                : self->_device->_computeScratchWaveBytes;

    auto flush_compute_ib = [&](bool sync) -> int {
        if (!ib_open) {
            return sync ? ctx.drain_all_slots() : 0;
        }
        const uint32_t saved_dispatches = ib_dispatches;
        const uint64_t saved_wgs = ib_wgs;
        const double saved_start = ib_start_sec;
        int frc = 0;
        if (saved_dispatches > 0u) {
            if (cb.err == 0) {
                int erc = pm4_emit_cs_partial_flush(&cb);
                if (erc == 0) {
                    /* Always flush GL2 on compute IB close so CPU, DCN scanout, and
                     * cross-queue consumers see coherent DRAM; intra-IB dispatches stay hot. */
                    erc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
                }
                if (erc != 0) {
                    frc = -erc;
                }
            }
            if (frc == 0) {
                if (ctx.cur_ib_tag[0] == '\0') {
                    snprintf(ctx.cur_ib_tag, sizeof(ctx.cur_ib_tag),
                             "compute disp=%u wgs=%llu fn=%s grid=%ux%ux%u tg=%ux%ux%u",
                             saved_dispatches,
                             static_cast<unsigned long long>(saved_wgs),
                             (last_fn && last_fn.length > 0) ? [last_fn UTF8String] : "-",
                             last_gx, last_gy, last_gz, last_tx, last_ty, last_tz);
                }
                if (sync) {
                    frc = ctx.submit_and_wait(computeIp, ib_va, &cb);
                } else {
                    frc = ctx.submit_async(computeIp, ib_va, &cb, nullptr);
                }
            }
        } else if (sync) {
            frc = ctx.drain_all_slots();
        }
        if (frc == 0 && saved_dispatches > 0u && batchSyncedPending.count > 0u) {
            for (NinpiaMTLTexture *st in batchSyncedPending) {
                [st ninpiaMarkShadowSyncedFromGpu];
            }
            [batchSyncedPending removeAllObjects];
        } else if (frc != 0) {
            [batchSyncedPending removeAllObjects];
            [batchSyncedKeys removeAllObjects];
        }
        if (frc != 0 && ninpia_diag_level() >= 1) {
            ninpia_diag_log("compute IB failed rc=%d sync=%d dispatches=%u wgs=%llu elapsed_ms=%.1f fn=%s dw=%u vgpr=%u grid=%ux%ux%u tg=%ux%ux%u totalLds=%llu rsrc2=0x%08x scr=%u",
                         frc,
                         (int)sync,
                         saved_dispatches,
                         static_cast<unsigned long long>(saved_wgs),
                         (ninpia_monotonic_sec() - saved_start) * 1000.0,
                         last_fn ? [last_fn UTF8String] : "?",
                         last_dw, last_vgpr,
                         last_gx, last_gy, last_gz,
                         last_tx, last_ty, last_tz,
                         static_cast<unsigned long long>(last_lds),
                         last_rsrc2, last_scr);
        }
        ib_open = false;
        emitted_static_mgmt = false;
        has_cur_state = false;
        cur_pgm_va = 0u;
        cur_rsrc1 = cur_rsrc2 = cur_rsrc3 = 0u;
        cur_tgx = cur_tgy = cur_tgz = 0u;
        cur_partx = cur_party = cur_partz = 0u;
        cur_res_limits = 0u;
        cur_scratch_va = 0u;
        cur_tmpring = 0u;
        cur_cs_num_ud = 0u;
        has_prev_cs_rtbl = false;
        prev_ctbl_va = 0u;
        prev_cs_rtbl_bytes = 0u;
        prev_cs_rtbl_tex_slots = 0u;
        prev_cs_snap = nullptr;
        prev_cs_num_inline = 0u;
        prev_cs_has_grid = false;
        prev_cs_has_ib = false;
        prev_cs_has_dyn_tg = false;
        ib_dispatches = 0u;
        ib_wgs = 0u;
        last_fn = nil;
        last_dw = last_vgpr = last_scr = last_rsrc2 = 0u;
        last_gx = last_gy = last_gz = 0u;
        last_tx = last_ty = last_tz = 0u;
        last_lds = 0u;
        ib_start_sec = 0.0;
        if (frc != 0 && outErr) {
            *outErr = [NSString stringWithFormat:@"compute submit%s failed (%d)",
                       sync ? "/wait" : "", frc];
        }
        return frc;
    };

    const NSUInteger endBi = range.location + range.length;
    for (NSUInteger cbi = range.location; cbi < endBi; ++cbi) {
        NinpiaComputeBatch *batch = static_cast<NinpiaComputeBatch *>(batches[cbi]);
        if (!batch) continue;

        /* M8C: Sync any IOSurface/buffer-shadow textures declared via useResource:/useHeap:
         * before executing dispatches that may access them through Argument Buffers. */
        if (batch->_usedResources.count > 0u) {
            bool needWait = false;
            for (id res in batch->_usedResources) {
                if ([res isKindOfClass:[NinpiaMTLTexture class]]) {
                    NinpiaMTLTexture *ut = static_cast<NinpiaMTLTexture *>(res);
                    if ((ut->_iosurfaceShadow && [ut ninpiaShadowNeedsSyncFromIOSurface]) ||
                        ut->_bufferShadow) {
                        needWait = true;
                        break;
                    }
                }
            }
            if (needWait) {
                int frc = flush_compute_ib(/*sync=*/true);
                if (frc != 0) return frc;
                for (id res in batch->_usedResources) {
                    if ([res isKindOfClass:[NinpiaMTLTexture class]]) {
                        NinpiaMTLTexture *ut = static_cast<NinpiaMTLTexture *>(res);
                        if (ut->_iosurfaceShadow) [ut ninpiaSyncFromIOSurfaceIfNeeded];
                        if (ut->_bufferShadow) [ut ninpiaSyncFromParentBuffer];
                    }
                }
            }
        }
        if (batch->_usedWriteShadowTextures.count > 0u) {
            for (NinpiaMTLTexture *wt in batch->_usedWriteShadowTextures) {
                if (wt && (wt->_iosurfaceShadow || wt->_bufferShadow)) {
                    if (!dirtyShadowOuts) dirtyShadowOuts = [NSMutableSet set];
                    [dirtyShadowOuts addObject:wt];
                }
            }
        }

        std::vector<NinpiaComputeDispatchRec> *workVec = &batch->_dispatches;
        if (batch->_hasIcbExec && !batch->_dispatches.empty()) {
            batch->_expandedDispatches = batch->_dispatches;
            workVec = &batch->_expandedDispatches;
        }
        const bool isConcurrentBatch = (batch->_dispatchType == MTLDispatchTypeConcurrent);
        bool batchNeedsBarrier = true;
        for (size_t wi = 0u; wi < workVec->size(); ++wi) {
            const NinpiaComputeDispatchRec &cmd = (*workVec)[wi];
            if (cmd.isCounterSample) {
                const uint64_t tsVa = cmd.counterBuf ? [cmd.counterBuf ninpiaSampleGpuVA:cmd.counterIndex] : 0ull;
                if (tsVa != 0ull) {
                    if (!ib_open || (cb.cap_dw - cb.len_dw) < 24u) {
                        int frc = flush_compute_ib(/*sync=*/false);
                        if (frc != 0) return frc;
                        int brc = ctx.begin_ib_slot(&cb, &ib_va);
                        if (brc != 0) return brc;
                        int lerc = ctx.emit_leading_acquire_if_needed(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
                        if (lerc != 0) return -lerc;
                        const uint64_t bcVa = [self->_device ninpiaBorderColorBaseVA];
                        if (bcVa != 0ull) {
                            int bcrc = pm4_emit_compute_border_color_base(&cb, bcVa);
                            if (bcrc != 0) return -bcrc;
                        }
                        ib_open = true;
                        emitted_static_mgmt = false;
                        has_cur_state = false;
                        cur_cs_num_ud = 0u;
                        has_prev_cs_rtbl = false;
                        prev_cs_snap = nullptr;
                        ib_start_sec = ninpia_monotonic_sec();
                    }
                    int trc = 0;
                    if (cmd.counterBarrier) {
                        trc = pm4_emit_cs_partial_flush(&cb);
                        if (trc == 0) trc = pm4_emit_timestamp_eop(&cb, tsVa);
                    } else {
                        trc = pm4_emit_timestamp_top(&cb, tsVa);
                    }
                    if (trc != 0) return -trc;
                    ib_dispatches++;
                }
                continue;
            }
            if (cmd.isIcbExec) {
                /* Drain any prior GPU writes (in this encoder or earlier batches) before reading ICB. */
                int frc = flush_compute_ib(/*sync=*/true);
                if (frc != 0) return frc;
                batchNeedsBarrier = true;
                uint32_t loc = 0u, len = 0u;
                int rrc = ninpia_read_icb_exec_range(ctx, cmd.icb, cmd.icbRange,
                                                  cmd.icbRangeBuf, cmd.icbRangeOff,
                                                  &loc, &len, outErr);
                if (rrc != 0) return rrc;
                if (len > 0u) {
                    std::vector<NinpiaComputeDispatchRec> expanded;
                    int erc = ninpia_expand_compute_icb(self->_device, cmd, loc, len, expanded, outErr);
                    if (erc != 0) return erc;
                    if (!expanded.empty()) {
                        workVec->insert(workVec->begin() + static_cast<ptrdiff_t>(wi + 1u),
                                        std::make_move_iterator(expanded.begin()),
                                        std::make_move_iterator(expanded.end()));
                    }
                }
                continue;
            }
            NinpiaMTLComputePipelineState *pso = cmd.pso;
            if (!pso || pso->_isaAlloc.gpu_va == 0ull) {
                if (outErr) *outErr = @"compute dispatch missing pipeline state or ISA VA";
                return EINVAL;
            }
            const NSUInteger tgX = cmd.threadsPerTG.width;
            const NSUInteger tgY = cmd.threadsPerTG.height;
            const NSUInteger tgZ = cmd.threadsPerTG.depth;
            if (tgX == 0u || tgY == 0u || tgZ == 0u ||
                tgX > 1024u || tgY > 1024u || tgZ > 1024u) {
                if (outErr) *outErr = @"invalid threadsPerThreadgroup dimensions";
                return EINVAL;
            }
            const uint64_t tgProd = static_cast<uint64_t>(tgX) *
                                    static_cast<uint64_t>(tgY) *
                                    static_cast<uint64_t>(tgZ);
            if (tgProd == 0u || tgProd > 1024u) {
                if (outErr) *outErr = @"threadsPerThreadgroup exceeds 1024";
                return EINVAL;
            }

            uint32_t gridX = 0u, gridY = 0u, gridZ = 0u;
            uint32_t partX = 0u, partY = 0u, partZ = 0u;
            bool usePartialTG = false;
            uint64_t indirectVa = 0u;
            if (cmd.isIndirect) {
                NinpiaMTLBuffer *indBuf = cmd.indirectBuffer;
                if (!indBuf || !indBuf->_bo) {
                    if (outErr) *outErr = @"compute indirect dispatch missing buffer BO";
                    return EINVAL;
                }
                if ((cmd.indirectOffset & 3u) != 0u) {
                    if (outErr) *outErr = @"compute indirectBufferOffset must be 4-byte aligned";
                    return EINVAL;
                }
                uint64_t indEnd = 0u;
                if (!add_u64_checked(cmd.indirectOffset, 12ull, &indEnd) ||
                    indEnd > indBuf->_length) {
                    if (outErr) *outErr = @"compute indirectBuffer range out of bounds";
                    return EINVAL;
                }
                indirectVa = ninpia_va_canonical(ninpia_buf_gpu_va(indBuf, cmd.indirectOffset));
                gridX = 1u;
                gridY = 1u;
                gridZ = 1u;
                usePartialTG = false;
            } else if (cmd.isDispatchThreads) {
                if (cmd.gridDim.width == 0u || cmd.gridDim.height == 0u || cmd.gridDim.depth == 0u) {
                    continue;
                }
                if (cmd.gridDim.width > UINT32_MAX || cmd.gridDim.height > UINT32_MAX ||
                    cmd.gridDim.depth > UINT32_MAX) {
                    if (outErr) *outErr = @"compute grid thread dimensions overflow uint32";
                    return EINVAL;
                }
                const uint64_t gx = ((static_cast<uint64_t>(cmd.gridDim.width) - 1ull) / tgX) + 1ull;
                const uint64_t gy = ((static_cast<uint64_t>(cmd.gridDim.height) - 1ull) / tgY) + 1ull;
                const uint64_t gz = ((static_cast<uint64_t>(cmd.gridDim.depth) - 1ull) / tgZ) + 1ull;
                if (gx == 0u || gy == 0u || gz == 0u ||
                    gx > UINT32_MAX || gy > UINT32_MAX || gz > UINT32_MAX) {
                    if (outErr) *outErr = @"compute grid dimensions overflow uint32";
                    return EINVAL;
                }
                gridX = static_cast<uint32_t>(gx);
                gridY = static_cast<uint32_t>(gy);
                gridZ = static_cast<uint32_t>(gz);

                const uint64_t remX = static_cast<uint64_t>(cmd.gridDim.width) % tgX;
                const uint64_t remY = static_cast<uint64_t>(cmd.gridDim.height) % tgY;
                const uint64_t remZ = static_cast<uint64_t>(cmd.gridDim.depth) % tgZ;
                if (remX != 0u || remY != 0u || remZ != 0u) {
                    partX = static_cast<uint32_t>(remX ? remX : tgX);
                    partY = static_cast<uint32_t>(remY ? remY : tgY);
                    partZ = static_cast<uint32_t>(remZ ? remZ : tgZ);
                    usePartialTG = true;
                }
            } else {
                if (cmd.gridDim.width == 0u || cmd.gridDim.height == 0u || cmd.gridDim.depth == 0u) {
                    continue;
                }
                if (cmd.gridDim.width > UINT32_MAX || cmd.gridDim.height > UINT32_MAX ||
                    cmd.gridDim.depth > UINT32_MAX) {
                    if (outErr) *outErr = @"threadgroup grid dimensions overflow uint32";
                    return EINVAL;
                }
                gridX = static_cast<uint32_t>(cmd.gridDim.width);
                gridY = static_cast<uint32_t>(cmd.gridDim.height);
                gridZ = static_cast<uint32_t>(cmd.gridDim.depth);
            }

            /* Resolve compiled compute shader + ISA BO specialized for (tgX, tgY, tgZ, usePartialTG). */
            const ninpia_compiled_shader_t *sh = nullptr;
            uint64_t isa_va = 0ull;
            if (!usePartialTG &&
                static_cast<uint32_t>(tgX) == pso->_primaryWG[0] &&
                static_cast<uint32_t>(tgY) == pso->_primaryWG[1] &&
                static_cast<uint32_t>(tgZ) == pso->_primaryWG[2]) {
                sh = &pso->_compiled;
                isa_va = pso->_isaAlloc.gpu_va;
            } else {
                NSError *varErr = nil;
                if (![pso ninpiaVariantForWGX:static_cast<uint32_t>(tgX)
                                         y:static_cast<uint32_t>(tgY)
                                         z:static_cast<uint32_t>(tgZ)
                                 partialTg:usePartialTG ? YES : NO
                                 outShader:&sh
                                  outIsaVa:&isa_va
                                     error:&varErr] ||
                    !sh || isa_va == 0ull) {
                    if (outErr) {
                        *outErr = varErr ? varErr.localizedDescription
                                         : @"failed to specialize compute shader for threadgroup size";
                    }
                    return EIO;
                }
            }

            const NinpiaStageSnapshot *snap = cmd.state ? cmd.state.get() : ninpia_empty_stage_snapshot().get();

            /* Compute total LDS size = static sh->lds_bytes + packed 16B-aligned dynamic threadgroup
             * allocations (v67: unlimited multi-slot dynamic [[threadgroup(0..31)]] up to 64 KiB LDS
             * via res_table[NINPIA_RES_TABLE_DYN_TG_BASE_OFF + slot*4], unlocking MetalFX TemporalScaler). */
            uint64_t totalLds = static_cast<uint64_t>(sh->lds_bytes);
            uint32_t dynTgBases[NINPIA_GFX_MAX_BUF_SLOTS] = {};
            bool hasDynTgBases = false;
            if (snap->tgMemMask != 0u) {
                uint64_t curLds = (totalLds + 15ull) & ~15ull;
                uint32_t tgSlotsSeen = 0u;
                const NinpiaTgEntry *tgd = snap->tgData();
                const uint32_t ntg = snap->numTgs();
                for (uint32_t k = 0u; k < ntg; ++k) {
                    const uint32_t slot = tgd[k].slot;
                    const uint64_t len = tgd[k].len;
                    if (slot < NINPIA_GFX_MAX_BUF_SLOTS) {
                        dynTgBases[slot] = static_cast<uint32_t>(curLds);
                        tgSlotsSeen++;
                    }
                    if (len > 0u) {
                        uint64_t nextEnd = 0ull;
                        if (!add_u64_checked(curLds, len, &nextEnd)) {
                            if (outErr) *outErr = @"threadgroup memory size overflow";
                            return EINVAL;
                        }
                        curLds = (nextEnd + 15ull) & ~15ull;
                        if (curLds < nextEnd) {
                            if (outErr) *outErr = @"threadgroup memory size overflow";
                            return EINVAL;
                        }
                    }
                }
                totalLds = curLds;
                if (tgSlotsSeen >= 2u) {
                    hasDynTgBases = true;
                }
            }
            uint32_t computeImageblock[4] = {};
            const bool hasImageblock = (sh->imageblock_stride > 0u);
            if (hasImageblock) {
                const uint64_t ibW = cmd.imageblockWidth ? static_cast<uint64_t>(cmd.imageblockWidth)
                                                         : static_cast<uint64_t>(tgX);
                const uint64_t ibH = cmd.imageblockHeight ? static_cast<uint64_t>(cmd.imageblockHeight)
                                                          : static_cast<uint64_t>(tgY);
                if (ibW == 0ull || ibH == 0ull || ibW > 1024ull || ibH > 1024ull) {
                    if (outErr) *outErr = @"invalid compute imageblock dimensions";
                    return EINVAL;
                }
                const uint64_t ibBase = (totalLds + 15ull) & ~15ull;
                uint64_t ibPixels = 0ull, ibBytes = 0ull;
                if (!mul_u64_checked(ibW, ibH, &ibPixels) ||
                    !mul_u64_checked(ibPixels, static_cast<uint64_t>(sh->imageblock_stride), &ibBytes) ||
                    !add_u64_checked(ibBase, ibBytes, &totalLds)) {
                    if (outErr) *outErr = @"compute imageblock LDS size overflow";
                    return EINVAL;
                }
                computeImageblock[0] = static_cast<uint32_t>(ibW);
                computeImageblock[1] = static_cast<uint32_t>(ibH);
                computeImageblock[2] = static_cast<uint32_t>(ibBase);
                computeImageblock[3] = sh->imageblock_stride;
            }
            if (totalLds > 65536ull) {
                if (outErr) *outErr = @"total threadgroup memory exceeds 64 KiB Phoenix LDS limit";
                return ENOTSUP;
            }
            const uint32_t ldsAligned = static_cast<uint32_t>((totalLds + 1023ull) & ~1023ull);
            const uint32_t ldsAlloc = ldsAligned / 512u;
            const uint32_t rsrc2WithLds =
                (sh->rsrc2 & ~(0x1FFu << 15)) | GFX11_RSRC2_LDS_SIZE(ldsAlloc);

            /* Compute per-slot access flags ONLY when textures are actually bound. */
            uint32_t texWriteMask[NINPIA_GFX_IMAGE_MASK_WORDS] = {};
            uint64_t texReadBits[2] = { 0ull, 0ull };
            bool has_shadow_in = false;
            const bool hasBoundTex = ninpia_texmask128_any(snap->texMask);
            if (hasBoundTex) {
                const NinpiaTexEntry *texs = snap->texData();
                const uint32_t nt = snap->numTexs();
                for (uint32_t k = 0u; k < nt; ++k) {
                    const uint32_t ti = texs[k].slot;
                    NinpiaMTLTexture *t = texs[k].tex;
                    if (!t) continue;
                    const bool found = (ti < 128u) &&
                        (((sh->tex_found_mask[ti >> 6] >> (ti & 63u)) & 1ull) != 0ull);
                    const bool isRead = !found ||
                        (((sh->tex_read_mask[ti >> 6] >> (ti & 63u)) & 1ull) != 0ull);
                    const bool isWrite = !found
                        ? (((t->_usage & MTLTextureUsageShaderWrite) != 0u) || (t->_usage == MTLTextureUsageUnknown))
                        : (((sh->tex_write_mask[ti >> 6] >> (ti & 63u)) & 1ull) != 0ull);
                    if (isRead) ninpia_texmask128_set(texReadBits, ti, true);
                    if (isWrite) ninpia_tex_mask_set(texWriteMask, ti);
                    if (snap->hasShadowTex) {
                        if (t->_iosurfaceShadow && isRead && [t ninpiaShadowNeedsSyncFromIOSurface]) {
                            has_shadow_in = true;
                        }
                        if (t->_bufferShadow && isRead &&
                            ![dirtyShadowOuts containsObject:[t ninpiaSyncRoot]]) {
                            int frc = flush_compute_ib(/*sync=*/true);
                            if (frc != 0) return frc;
                            [t ninpiaSyncFromParentBuffer];
                        }
                    }
                }
            }
            /* Flush any dirty _bufferShadow textures whose _parentBuffer is directly bound here. */
            if (dirtyShadowOuts.count > 0u) {
                NSMutableArray<NinpiaMTLTexture *> *parentFlushes = nil;
                auto check_parent_buf = [&](NinpiaMTLBuffer *b) {
                    if (!b) return;
                    for (NinpiaMTLTexture *st in dirtyShadowOuts) {
                        if (st->_bufferShadow && st->_parentBuffer == b) {
                            if (!parentFlushes) parentFlushes = [NSMutableArray array];
                            if (![parentFlushes containsObject:st]) [parentFlushes addObject:st];
                        }
                    }
                };
                if (snap->bufMask != 0u) {
                    const NinpiaBufEntry *bufs = snap->bufData();
                    const uint32_t nb = snap->numBufs();
                    for (uint32_t bi = 0u; bi < nb; ++bi) {
                        if (bufs[bi].kind == NinpiaBufKindBuffer && bufs[bi].buffer()) {
                            check_parent_buf(bufs[bi].buffer());
                        }
                    }
                }
                if (cmd.isIndirect && cmd.indirectBuffer) {
                    check_parent_buf(cmd.indirectBuffer);
                }
                if (parentFlushes.count > 0u) {
                    int frc = flush_compute_ib(/*sync=*/true);
                    if (frc != 0) return frc;
                    for (NinpiaMTLTexture *st in parentFlushes) {
                        [st ninpiaSyncToParentBuffer];
                        [dirtyShadowOuts removeObject:st];
                    }
                }
            }
            if (has_shadow_in) {
                if (!batchSyncedKeys) batchSyncedKeys = [NSMutableSet set];
                if (!batchSyncedPending) batchSyncedPending = [NSMutableArray array];
                NSMutableSet<NSValue *> *seenRoots = [NSMutableSet set];
                NSMutableArray<NinpiaMTLTexture *> *gpuShadowIns = [NSMutableArray array];
                NSMutableArray<NinpiaMTLTexture *> *cpuShadowIns = [NSMutableArray array];
                const NinpiaTexEntry *texs = snap->texData();
                const uint32_t nt = snap->numTexs();
                for (uint32_t k = 0u; k < nt; ++k) {
                    const uint32_t ti = texs[k].slot;
                    NinpiaMTLTexture *t = texs[k].tex;
                    if (!t || !t->_iosurfaceShadow || ((texReadBits[ti >> 6] >> (ti & 63u)) & 1ull) == 0ull) {
                        continue;
                    }
                    NinpiaIOSurfaceBacking *bk = [t ninpiaSyncBacking];
                    NSValue *key = [NSValue valueWithPointer:bk ? (__bridge const void *)bk
                                                                : (__bridge const void *)[t ninpiaSyncRoot]];
                    if ([batchSyncedKeys containsObject:key] ||
                        ![t ninpiaShadowNeedsSyncFromIOSurface] ||
                        [seenRoots containsObject:key]) {
                        continue;
                    }
                    [seenRoots addObject:key];
                    if (bk && bk->_hostBo) {
                        [gpuShadowIns addObject:t];
                    } else {
                        [cpuShadowIns addObject:t];
                    }
                }
                if (cpuShadowIns.count > 0u) {
                    int frc = flush_compute_ib(/*sync=*/true);
                    if (frc != 0) return frc;
                    for (NinpiaMTLTexture *t in cpuShadowIns) {
                        [t ninpiaSyncFromIOSurfaceIfNeeded];
                    }
                }
                for (NinpiaMTLTexture *t in gpuShadowIns) {
                    if (!ib_open || (cb.cap_dw - cb.len_dw) < 160u || ib_dispatches >= 512u) {
                        int frc = flush_compute_ib(/*sync=*/false);
                        if (frc != 0) return frc;
                        int brc = ctx.begin_ib_slot(&cb, &ib_va);
                        if (brc != 0) return brc;
                        int lerc = ctx.emit_leading_acquire_if_needed(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
                        if (lerc != 0) return -lerc;
                        const uint64_t bcVa = [self->_device ninpiaBorderColorBaseVA];
                        if (bcVa != 0ull) {
                            int bcrc = pm4_emit_compute_border_color_base(&cb, bcVa);
                            if (bcrc != 0) return -bcrc;
                        }
                        ib_open = true;
                        emitted_static_mgmt = false;
                        has_cur_state = false;
                        cur_cs_num_ud = 0u;
                        has_prev_cs_rtbl = false;
                        prev_cs_snap = nullptr;
                        ib_start_sec = ninpia_monotonic_sec();
                    }
                    int xrc = ninpia_emit_shadow_iosurface_xfer(
                        ctx, &cb, t, /*isUpload=*/true,
                        ninpia_hot_gl2_enabled() ? GFX11_GCR_CNTL_COMPUTE_L1_ONLY : GFX11_GCR_CNTL_COMPUTE_ALL,
                        /*bst=*/nullptr);
                    if (xrc == 0) {
                        NinpiaIOSurfaceBacking *bk = [t ninpiaSyncBacking];
                        NSValue *key = [NSValue valueWithPointer:bk ? (__bridge const void *)bk
                                                                    : (__bridge const void *)[t ninpiaSyncRoot]];
                        [batchSyncedKeys addObject:key];
                        [batchSyncedPending addObject:t];
                        ib_dispatches++;
                        has_cur_state = false;
                        emitted_static_mgmt = false;
                        cur_cs_num_ud = 0u;
                    } else {
                        int frc = flush_compute_ib(/*sync=*/true);
                        if (frc != 0) return frc;
                        [t ninpiaSyncFromIOSurfaceIfNeeded];
                    }
                }
            }
            if (snap->hasShadowTex && hasBoundTex) {
                const NinpiaTexEntry *texs = snap->texData();
                const uint32_t nt = snap->numTexs();
                for (uint32_t k = 0u; k < nt; ++k) {
                    const uint32_t ti = texs[k].slot;
                    NinpiaMTLTexture *t = texs[k].tex;
                    const bool isRead = ((texReadBits[ti >> 6] >> (ti & 63u)) & 1ull) != 0ull;
                    const bool isWrite = ninpia_tex_mask_get(texWriteMask, ti);
                    if (t && t->_iosurfaceShadow && isWrite && !isRead) {
                        if (!batchSyncedKeys) batchSyncedKeys = [NSMutableSet set];
                        if (!batchSyncedPending) batchSyncedPending = [NSMutableArray array];
                        NinpiaIOSurfaceBacking *bk = [t ninpiaSyncBacking];
                        NSValue *key = [NSValue valueWithPointer:bk ? (__bridge const void *)bk
                                                                    : (__bridge const void *)[t ninpiaSyncRoot]];
                        if (![batchSyncedKeys containsObject:key]) {
                            [batchSyncedKeys addObject:key];
                            [batchSyncedPending addObject:t];
                        }
                    }
                }
            }

            /* Allocate or grow per-device GFX11 compute scratch BO (protected by _gpuSubmitLock;
             * dedicated _asyncComputeScratchBo on Comp0 prevents overlap races with Gfx0). */
            if (sh->scratch_bytes_per_wave > 0u) {
                const uint32_t needWaveBytes = (sh->scratch_bytes_per_wave + 255u) & ~255u;
                if (needWaveBytes > NINPIA_MAX_SCRATCH_BYTES_PER_WAVE) {
                    if (outErr) {
                        *outErr = [NSString stringWithFormat:
                            @"compute scratch %u B/wave exceeds limit %u B",
                            needWaveBytes, NINPIA_MAX_SCRATCH_BYTES_PER_WAVE];
                    }
                    return ENOTSUP;
                }
                if (!devScratchBo ||
                    needWaveBytes > devScratchWaveBytes) {
                    int frc = flush_compute_ib(/*sync=*/true);
                    if (frc != 0) return frc;
                    if (devScratchBo) {
                        int drc = ctx.drain_all_slots();
                        if (drc != 0) {
                            [self->_device ninpiaQuarantineBo:devScratchBo];
                            devScratchBo = nullptr;
                            devScratchWaveBytes = 0u;
                            if (outErr) {
                                *outErr = [NSString stringWithFormat:
                                    @"failed draining in-flight slots before scratch resize (%d)", drc];
                            }
                            return drc;
                        }
                    }
                    const uint64_t boBytes =
                        (static_cast<uint64_t>(kNinpiaPhoenixScratchWaves) *
                         static_cast<uint64_t>(needWaveBytes) + 4095ull) & ~4095ull;
                    ninpia_bo_t *newScratch = nullptr;
                    int src = ninpia_bo_alloc(self->_device->_dev,
                                           boBytes,
                                           4096ull,
                                           NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                                           0u,
                                           0u,
                                           0u,
                                           &newScratch);
                    if (src != 0 || !newScratch || (newScratch->gpu_va & 0xFFull) != 0ull) {
                        if (newScratch) {
                            ninpia_bo_free(self->_device->_dev, newScratch);
                        }
                        if (outErr) {
                            *outErr = [NSString stringWithFormat:
                                @"failed to allocate compute scratch BO (%llu B, rc=%d)",
                                static_cast<unsigned long long>(boBytes), src];
                        }
                        return src ? src : ENOMEM;
                    }
                    if (devScratchBo) {
                        ninpia_bo_free(self->_device->_dev, devScratchBo);
                    }
                    devScratchBo = newScratch;
                    devScratchWaveBytes = needWaveBytes;
                }
            }

            /* M12E: Pack up to 512 dispatches (bounded by 4M WGs or 32 KiB IB slot) per IB
             * with hot-GL2 inter-dispatch barriers across coalesced compute encoders. */
            uint64_t dispatch_wgs = 0u;
            if (!mul_u64_checked(static_cast<uint64_t>(gridX), static_cast<uint64_t>(gridY), &dispatch_wgs) ||
                !mul_u64_checked(dispatch_wgs, static_cast<uint64_t>(gridZ), &dispatch_wgs)) {
                dispatch_wgs = UINT64_MAX;
            }
            const uint32_t minNeedDw = cmd.isIndirect ? 140u : 112u;
            if (!ib_open || (cb.cap_dw - cb.len_dw) < minNeedDw ||
                ib_dispatches >= 512u || (ib_dispatches > 0u && ib_wgs >= 4194304ull)) {
                int frc = flush_compute_ib(/*sync=*/false);
                if (frc != 0) return frc;
                int brc = ctx.begin_ib_slot(&cb, &ib_va, computeIp);
                if (brc != 0) {
                    if (outErr) *outErr = @"IB slot allocation failed for compute";
                    return brc;
                }
                int lerc = ctx.emit_leading_acquire_if_needed(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
                if (lerc != 0) {
                    if (outErr) *outErr = [NSString stringWithFormat:@"compute leading ACQUIRE_MEM failed (%d)", lerc];
                    return -lerc;
                }
                if (!isAsyncComp) {
                    const uint64_t bcVa = [self->_device ninpiaBorderColorBaseVA];
                    if (bcVa != 0ull) {
                        int bcrc = pm4_emit_compute_border_color_base(&cb, bcVa);
                        if (bcrc != 0) {
                            if (outErr) *outErr = [NSString stringWithFormat:@"compute border color base failed (%d)", bcrc];
                            return -bcrc;
                        }
                    }
                }
                ib_open = true;
                emitted_static_mgmt = false;
                has_cur_state = false;
                cur_cs_num_ud = 0u;
                has_prev_cs_rtbl = false;
                prev_cs_snap = nullptr;
                ib_start_sec = ninpia_monotonic_sec();
            }

            /* M12E: Compact resource table + O(1) NinpiaStageSnapshot pointer dedup (same_cs_rtbl). */
            const uint32_t computeGridThreads[3] = {
                static_cast<uint32_t>(cmd.gridDim.width),
                static_cast<uint32_t>(cmd.gridDim.height),
                static_cast<uint32_t>(cmd.gridDim.depth),
            };
            const bool need_compute_grid = (!cmd.isIndirect && cmd.isDispatchThreads && sh->uses_global_size);
            const bool need_stage_in = (cmd.pso->_hasStageInDesc || cmd.hasStageInRegion);
            const uint32_t computeStageIn[8] = {
                cmd.stageInOrigin[0], cmd.stageInOrigin[1], cmd.stageInOrigin[2],
                cmd.hasStageInRegion ? 1u : 0u,
                cmd.stageInSize[0], cmd.stageInSize[1], cmd.stageInSize[2],
                0u,
            };
            const uint32_t cs_num_inline =
                (sh->num_inline_samplers < NINPIA_MAX_INLINE_SAMPLERS)
                    ? sh->num_inline_samplers
                    : NINPIA_MAX_INLINE_SAMPLERS;
            const uint32_t cs_rtbl_bytes = ninpia_compute_eff_res_table_bytes(
                sh->res_table_bytes, cs_num_inline, /*write_attr_srd=*/false, 0u,
                /*write_vtx_strides=*/hasDynTgBases,
                need_compute_grid || hasImageblock || need_stage_in);
            const uint32_t cs_rtbl_tex_slots =
                sh->res_table_bytes ? std::min<uint32_t>(sh->res_table_tex_slots, NINPIA_GFX_MAX_TEX_SLOTS)
                                    : NINPIA_GFX_MAX_TEX_SLOTS;

            bool same_cs_rtbl = has_prev_cs_rtbl &&
                                (cs_rtbl_bytes == prev_cs_rtbl_bytes) &&
                                (cs_rtbl_tex_slots == prev_cs_rtbl_tex_slots) &&
                                (cs_num_inline == prev_cs_num_inline) &&
                                (need_compute_grid == prev_cs_has_grid) &&
                                (hasImageblock == prev_cs_has_ib) &&
                                (hasDynTgBases == prev_cs_has_dyn_tg) &&
                                (need_stage_in == prev_cs_has_stage_in) &&
                                ninpia_tex_mask_eq(texWriteMask, prev_cs_tex_wmask) &&
                                ninpia_stage_snap_eq(prev_cs_snap, snap);
            if (same_cs_rtbl && hasDynTgBases &&
                memcmp(prev_cs_dyn_tg, dynTgBases, sizeof(dynTgBases)) != 0) {
                same_cs_rtbl = false;
            }
            if (same_cs_rtbl && need_compute_grid &&
                memcmp(prev_cs_grid, computeGridThreads, sizeof(computeGridThreads)) != 0) {
                same_cs_rtbl = false;
            }
            if (same_cs_rtbl && hasImageblock &&
                memcmp(prev_cs_ib, computeImageblock, sizeof(computeImageblock)) != 0) {
                same_cs_rtbl = false;
            }
            if (same_cs_rtbl && need_stage_in &&
                memcmp(prev_cs_stage_in, computeStageIn, sizeof(computeStageIn)) != 0) {
                same_cs_rtbl = false;
            }
            if (same_cs_rtbl && cs_num_inline > 0u &&
                memcmp(prev_cs_inline_srds, sh->inline_sampler_srds,
                       static_cast<size_t>(cs_num_inline) * 16u) != 0) {
                same_cs_rtbl = false;
            }

            uint64_t ctbl_va = prev_ctbl_va;
            if (!same_cs_rtbl) {
                int rc = ninpia_populate_gfx_res_table(ctx,
                                                    snap,
                                                    sh->inline_sampler_srds,
                                                    cs_num_inline,
                                                    texWriteMask,
                                                    /*write_attr_srd=*/false,
                                                    0u, 0u,
                                                    nullptr, nullptr, nullptr, 0u,
                                                    /*write_vtx_strides=*/false,
                                                    cs_rtbl_bytes,
                                                    cs_rtbl_tex_slots,
                                                    &ctbl_va,
                                                    nullptr,
                                                    need_compute_grid ? computeGridThreads : nullptr,
                                                    hasImageblock ? computeImageblock : nullptr,
                                                    hasDynTgBases ? dynTgBases : nullptr,
                                                    need_stage_in ? computeStageIn : nullptr);
                if (rc != 0) {
                    if (outErr) *outErr = @"failed to populate compute resource table";
                    return rc;
                }
                has_prev_cs_rtbl = true;
                prev_ctbl_va = ctbl_va;
                prev_cs_rtbl_bytes = cs_rtbl_bytes;
                prev_cs_rtbl_tex_slots = cs_rtbl_tex_slots;
                prev_cs_snap = snap;
                memcpy(prev_cs_tex_wmask, texWriteMask, sizeof(prev_cs_tex_wmask));
                prev_cs_num_inline = cs_num_inline;
                if (cs_num_inline > 0u) {
                    memcpy(prev_cs_inline_srds, sh->inline_sampler_srds,
                           static_cast<size_t>(cs_num_inline) * 16u);
                }
                prev_cs_has_grid = need_compute_grid;
                if (need_compute_grid) memcpy(prev_cs_grid, computeGridThreads, sizeof(prev_cs_grid));
                prev_cs_has_ib = hasImageblock;
                if (hasImageblock) memcpy(prev_cs_ib, computeImageblock, sizeof(prev_cs_ib));
                prev_cs_has_dyn_tg = hasDynTgBases;
                if (hasDynTgBases) memcpy(prev_cs_dyn_tg, dynTgBases, sizeof(prev_cs_dyn_tg));
                prev_cs_has_stage_in = need_stage_in;
                if (need_stage_in) memcpy(prev_cs_stage_in, computeStageIn, sizeof(prev_cs_stage_in));
            }
            gfx11_compute_state_t cst{};
            cst.pgm_va = isa_va;
            cst.pgm_rsrc1 = sh->rsrc1;
            cst.pgm_rsrc2 = rsrc2WithLds;
            cst.pgm_rsrc3 = sh->rsrc3;
            cst.num_thread_x = static_cast<uint32_t>(tgX);
            cst.num_thread_y = static_cast<uint32_t>(tgY);
            cst.num_thread_z = static_cast<uint32_t>(tgZ);
            cst.partial_thread_x = partX;
            cst.partial_thread_y = partY;
            cst.partial_thread_z = partZ;
            static const bool sNoResLimits = []() {
                const char *e = getenv("NINPIA_NO_RES_LIMITS");
                return (e && e[0] == '1' && e[1] == '\0');
            }();
            cst.resource_limits = sNoResLimits
                ? 0u
                : gfx11_compute_resource_limits(static_cast<uint32_t>(tgProd), sh->wave_size);
            cst.emit_static_mgmt = !emitted_static_mgmt;
            cst.cu_en_se0 = 0xFFFFFFFFu;
            cst.user_data[0] = static_cast<uint32_t>(ctbl_va & 0xFFFFFFFFu);
            cst.user_data[1] = static_cast<uint32_t>(ctbl_va >> 32);
            cst.num_user_data = 2u;
            if (!cmd.isIndirect && sh->user_sgpr_count >= 5u) {
                cst.user_data[2] = gridX;
                cst.user_data[3] = gridY;
                cst.user_data[4] = gridZ;
                cst.num_user_data = 5u;
            }
            if (sh->scratch_bytes_per_wave > 0u) {
                cst.scratch_va = devScratchBo->gpu_va;
                cst.tmpring_size =
                    GFX11_TMPRING_WAVES(kNinpiaPhoenixScratchWaves) |
                    GFX11_TMPRING_WAVESIZE(devScratchWaveBytes >> 8u);
            }

            uint32_t initiator = GFX11_TEST_KERNEL_DISPATCH_INITIATOR;
            if (sh->wave_size == 64u) {
                initiator &= ~GFX11_CDI_CS_W32_EN;
            }
            if (usePartialTG) {
                initiator |= GFX11_CDI_PARTIAL_TG_EN;
            }

            int erc = 0;
            const bool needInterDispatchBarrier =
                (ib_dispatches > 0u) &&
                (!isConcurrentBatch || batchNeedsBarrier || cmd.barrierBeforeDispatch || cmd.isIndirect);
            if (needInterDispatchBarrier) {
                /* Keep unified 2 MiB GL2 hot across consecutive dispatches & coalesced compute encoders;
                 * escalate to full GL2 wb+inv on explicit barriers or CP-read indirect args.
                 * Within a single MTLDispatchTypeConcurrent encoder, omit redundant barriers so
                 * independent dispatches overlap across CUs until an explicit memoryBarrier. */
                erc = pm4_emit_cs_partial_flush(&cb);
                if (erc == 0) {
                    const uint32_t barGcr =
                        cmd.isIndirect
                            ? GFX11_GCR_CNTL_COMPUTE_ALL
                            : (cmd.barrierBeforeDispatch
                                   ? (ninpia_hot_gl2_enabled()
                                          ? GFX11_GCR_CNTL_HOT_GL2_META
                                          : GFX11_GCR_CNTL_COMPUTE_ALL)
                                   : GFX11_GCR_CNTL_COMPUTE_L1_ONLY);
                    erc = pm4_emit_acquire_mem_gfx11(&cb, barGcr);
                }
            }
            const bool same_state =
                has_cur_state &&
                cst.pgm_va == cur_pgm_va &&
                cst.pgm_rsrc1 == cur_rsrc1 &&
                cst.pgm_rsrc2 == cur_rsrc2 &&
                cst.pgm_rsrc3 == cur_rsrc3 &&
                cst.num_thread_x == cur_tgx &&
                cst.num_thread_y == cur_tgy &&
                cst.num_thread_z == cur_tgz &&
                cst.partial_thread_x == cur_partx &&
                cst.partial_thread_y == cur_party &&
                cst.partial_thread_z == cur_partz &&
                cst.resource_limits == cur_res_limits &&
                cst.scratch_va == cur_scratch_va &&
                cst.tmpring_size == cur_tmpring;
            if (erc == 0) {
                if (same_state) {
                    if (cst.num_user_data != cur_cs_num_ud ||
                        memcmp(cst.user_data, cur_cs_ud,
                               static_cast<size_t>(cst.num_user_data) * sizeof(uint32_t)) != 0) {
                        erc = pm4_emit_compute_user_data(&cb, cst.user_data, cst.num_user_data);
                        if (erc == 0) {
                            memcpy(cur_cs_ud, cst.user_data,
                                   static_cast<size_t>(cst.num_user_data) * sizeof(uint32_t));
                            cur_cs_num_ud = cst.num_user_data;
                        }
                    }
                } else {
                    erc = pm4_emit_compute_state(&cb, &cst);
                    if (erc == 0) {
                        has_cur_state = true;
                        cur_pgm_va = cst.pgm_va;
                        cur_rsrc1 = cst.pgm_rsrc1;
                        cur_rsrc2 = cst.pgm_rsrc2;
                        cur_rsrc3 = cst.pgm_rsrc3;
                        cur_tgx = cst.num_thread_x;
                        cur_tgy = cst.num_thread_y;
                        cur_tgz = cst.num_thread_z;
                        cur_partx = cst.partial_thread_x;
                        cur_party = cst.partial_thread_y;
                        cur_partz = cst.partial_thread_z;
                        cur_res_limits = cst.resource_limits;
                        cur_scratch_va = cst.scratch_va;
                        cur_tmpring = cst.tmpring_size;
                        memcpy(cur_cs_ud, cst.user_data,
                               static_cast<size_t>(cst.num_user_data) * sizeof(uint32_t));
                        cur_cs_num_ud = cst.num_user_data;
                    }
                }
            }
            if (erc == 0) {
                if (cmd.isIndirect) {
                    if (sh->user_sgpr_count >= 5u) {
                        erc = pm4_emit_load_sh_reg_index(&cb, indirectVa,
                                                         GFX11_REG_COMPUTE_USER_DATA(2u), 3u);
                        cur_cs_num_ud = 0u;
                    }
                    if (erc == 0) {
                        erc = pm4_emit_dispatch_indirect(&cb, indirectVa, initiator);
                    }
                } else {
                    erc = pm4_emit_dispatch_direct(&cb, gridX, gridY, gridZ, initiator);
                }
            }
            if (erc != 0) {
                if (outErr) *outErr = [NSString stringWithFormat:@"compute PM4 emit failed (%d)", erc];
                return -erc;
            }
            emitted_static_mgmt = true;
            batchNeedsBarrier = false;
            ++ib_dispatches;
            ib_wgs = (dispatch_wgs > UINT64_MAX - ib_wgs) ? UINT64_MAX : (ib_wgs + dispatch_wgs);
            last_fn = (pso->_function && pso->_function->_name) ? pso->_function->_name : nil;
            last_dw = sh->code_dw;
            last_vgpr = sh->num_vgprs;
            last_scr = sh->scratch_bytes_per_wave;
            last_rsrc2 = rsrc2WithLds;
            last_gx = gridX;
            last_gy = gridY;
            last_gz = gridZ;
            last_tx = static_cast<uint32_t>(tgX);
            last_ty = static_cast<uint32_t>(tgY);
            last_tz = static_cast<uint32_t>(tgZ);
            last_lds = totalLds;

            if (snap->hasShadowTex && hasBoundTex) {
                const NinpiaTexEntry *texs = snap->texData();
                const uint32_t nt = snap->numTexs();
                for (uint32_t k = 0u; k < nt; ++k) {
                    const uint32_t ti = texs[k].slot;
                    NinpiaMTLTexture *t = texs[k].tex;
                    if (t && (t->_iosurfaceShadow || t->_bufferShadow) &&
                        ninpia_tex_mask_get(texWriteMask, ti)) {
                        if (!dirtyShadowOuts) dirtyShadowOuts = [NSMutableSet set];
                        [dirtyShadowOuts addObject:[t ninpiaSyncRoot]];
                    }
                }
            }
        }
    }
    return flush_compute_ib(/*sync=*/false);
}

/* M13C (v52): Exact GPU VA range & cross-pass CB/DB dirty tracking for multi-render-pass IB coalescing. */
static inline const void *ninpia_tex_alias_root_key(NinpiaMTLTexture *tex) {
    if (!tex) return nullptr;
    NinpiaIOSurfaceBacking *bk = [tex ninpiaSyncBacking];
    return bk ? (__bridge const void *)bk : (__bridge const void *)[tex ninpiaSyncRoot];
}

static inline NinpiaMTLTexture *ninpia_tex_fast_root(NinpiaMTLTexture *tex) {
    return (tex && tex->_parentTexture) ? [tex ninpiaSyncRoot] : tex;
}

static inline void ninpia_tex_gpu_va_range(NinpiaMTLTexture *tex, uint64_t *outStart, uint64_t *outEnd) {
    if (!tex) {
        *outStart = 0ull;
        *outEnd = 0ull;
        return;
    }
    NinpiaMTLTexture *root = ninpia_tex_fast_root(tex);
    uint64_t va = root->_isDepthStencil
                      ? (root->_zGpuVA ? root->_zGpuVA : root->_sGpuVA)
                      : root->_gpuVA;
    if (va == 0ull) {
        *outStart = 0ull;
        *outEnd = 0ull;
        return;
    }
    va = ninpia_va_canonical(va);
    uint64_t sz = 0ull;
    if (root->_isDepthStencil) {
        sz = root->_dsLayout.total_size;
        if (sz == 0ull) sz = root->_dsLayout.z_size + root->_dsLayout.s_size;
    } else if (root->_heapAllocSize > 0u) {
        sz = root->_heapAllocSize;
    } else if (root->_slabAlloc.size > 0u) {
        sz = root->_slabAlloc.size;
    } else if (root->_sliceBytes > 0u) {
        NSUInteger slices = root->_arrayLength ? root->_arrayLength : 1u;
        if (root->_textureType == MTLTextureTypeCube) {
            slices = 6u;
        } else if (root->_textureType == MTLTextureTypeCubeArray) {
            slices *= 6u;
        }
        sz = static_cast<uint64_t>(root->_sliceBytes) * static_cast<uint64_t>(slices);
    } else if (root->_bo) {
        sz = root->_bo->size;
    }
    if (sz == 0ull) sz = 4096ull;
    *outStart = va;
    *outEnd = (UINT64_MAX - va >= sz) ? (va + sz) : UINT64_MAX;
}

struct NinpiaDirtyRtEntry {
    const void *rootKey = nullptr;
    uint64_t vaStart = 0ull;
    uint64_t vaEnd = 0ull;
    uint32_t pixelFormat = 0u;
    uint16_t sliceStart = 0u;
    uint16_t sliceMax = 0u;
    uint8_t slot = 0u;
    uint8_t mip = 0u;
    bool isDepth = false;
    bool hasDcc = false;
};

struct NinpiaReadResEntry {
    const void *rootKey = nullptr;
    uint64_t vaStart = 0ull;
    uint64_t vaEnd = 0ull;
};

struct NinpiaRenderIbState {
    NinpiaExecCtx &ctx;
    pm4_cmdbuf_t cb{};
    uint64_t ib_va = 0ull;
    bool ib_open = false;
    uint64_t opened_ib_gen = 0ull;
    bool preamble_emitted = false;
    bool ever_drew_in_ib = false;
    bool ever_cleared_in_ib = false;
    bool gl2_dirty = false;
    bool uav_dirty = false;
    NinpiaBlitIbState blit_state{};
    uint32_t ib_pass_count = 0u;
    uint32_t ib_draw_count = 0u;
    char first_pass_tag[192]{};
    NinpiaRenderTagMeta first_pass_meta{};

    bool has_fb_dims = false;
    uint32_t cur_rt_w = 0u;
    uint32_t cur_rt_h = 0u;
    bool has_msaa = false;
    uint32_t cur_samples = 0u;
    bool has_custom_msaa = false;
    ninpia_custom_msaa_t cur_custom_msaa{};
    bool has_cb_slots = false;
    uint8_t cur_cb_valid_mask = 0u;
    uint32_t cur_num_mrts = 0u;
    gfx11_color_target_t cur_ct[8]{};
    MTLPixelFormat cur_cb_pixfmt[8]{};
    uint32_t cur_cb_mip[8]{};
    bool cur_cb_dcc[8]{};
    bool has_dt = false;
    gfx11_depth_target_t cur_dt{};
    uint32_t cur_ds_mip = 0u;

    static constexpr uint32_t kMaxDirtyRts = 32u;
    NinpiaDirtyRtEntry dirty_rts[kMaxDirtyRts]{};
    uint32_t dirty_rt_count = 0u;
    bool dirty_rt_overflow = false;

    static constexpr uint32_t kMaxReadRes = 64u;
    NinpiaReadResEntry read_res[kMaxReadRes]{};
    uint32_t read_res_count = 0u;
    bool read_res_overflow = false;

    explicit NinpiaRenderIbState(NinpiaExecCtx &c) : ctx(c) {}

    ~NinpiaRenderIbState() {
        if (ib_open && ib_va != 0ull) {
            ctx.abandon_ib_slot(ib_va);
            ib_open = false;
        }
    }

    void clear_dirty_rts() {
        dirty_rt_count = 0u;
        dirty_rt_overflow = false;
        read_res_count = 0u;
        read_res_overflow = false;
        uav_dirty = false;
    }

    void reset_fb_state() {
        preamble_emitted = false;
        ever_drew_in_ib = false;
        ever_cleared_in_ib = false;
        gl2_dirty = false;
        blit_state.reset();
        has_fb_dims = false;
        cur_rt_w = 0u;
        cur_rt_h = 0u;
        has_msaa = false;
        cur_samples = 0u;
        has_custom_msaa = false;
        memset(&cur_custom_msaa, 0, sizeof(cur_custom_msaa));
        has_cb_slots = false;
        cur_cb_valid_mask = 0u;
        cur_num_mrts = 0u;
        memset(cur_ct, 0, sizeof(cur_ct));
        memset(cur_cb_pixfmt, 0, sizeof(cur_cb_pixfmt));
        memset(cur_cb_mip, 0, sizeof(cur_cb_mip));
        memset(cur_cb_dcc, 0, sizeof(cur_cb_dcc));
        has_dt = false;
        memset(&cur_dt, 0, sizeof(cur_dt));
        cur_ds_mip = 0u;
        clear_dirty_rts();
    }

    void add_dirty_rt(NinpiaMTLTexture *tex, uint8_t slot, uint8_t mip,
                      uint16_t sliceStart, uint16_t sliceMax, bool isDepth, bool hasDcc) {
        if (!tex) return;
        const void *rk = ninpia_tex_alias_root_key(tex);
        uint64_t va0 = 0ull, va1 = 0ull;
        ninpia_tex_gpu_va_range(tex, &va0, &va1);
        const uint32_t pfmt = static_cast<uint32_t>(tex->_pixelFormat);
        for (uint32_t i = 0u; i < dirty_rt_count; ++i) {
            const NinpiaDirtyRtEntry &e = dirty_rts[i];
            if (e.rootKey == rk && e.slot == slot && e.mip == mip &&
                e.sliceStart == sliceStart && e.sliceMax == sliceMax &&
                e.pixelFormat == pfmt && e.isDepth == isDepth) {
                return;
            }
        }
        if (dirty_rt_count < kMaxDirtyRts) {
            NinpiaDirtyRtEntry &e = dirty_rts[dirty_rt_count++];
            e.rootKey = rk;
            e.vaStart = va0;
            e.vaEnd = va1;
            e.pixelFormat = pfmt;
            e.sliceStart = sliceStart;
            e.sliceMax = sliceMax;
            e.slot = slot;
            e.mip = mip;
            e.isDepth = isDepth;
            e.hasDcc = hasDcc;
        } else {
            dirty_rt_overflow = true;
        }
    }

    bool range_aliases_dirty(uint64_t va0, uint64_t va1) const {
        if (dirty_rt_overflow) return true;
        if (dirty_rt_count == 0u || va0 == 0ull || va1 <= va0) return false;
        for (uint32_t i = 0u; i < dirty_rt_count; ++i) {
            const NinpiaDirtyRtEntry &e = dirty_rts[i];
            if (e.vaStart != 0ull && va0 < e.vaEnd && e.vaStart < va1) {
                return true;
            }
        }
        return false;
    }

    bool tex_aliases_any_dirty(NinpiaMTLTexture *tex) const {
        if (dirty_rt_overflow) return true;
        if (dirty_rt_count == 0u || !tex) return false;
        const void *rk = ninpia_tex_alias_root_key(tex);
        uint64_t va0 = 0ull, va1 = 0ull;
        ninpia_tex_gpu_va_range(tex, &va0, &va1);
        for (uint32_t i = 0u; i < dirty_rt_count; ++i) {
            const NinpiaDirtyRtEntry &e = dirty_rts[i];
            if ((rk && e.rootKey == rk) ||
                (va0 != 0ull && e.vaStart != 0ull && va0 < e.vaEnd && e.vaStart < va1)) {
                return true;
            }
        }
        return false;
    }

    bool buf_aliases_any_dirty(NinpiaMTLBuffer *buf) const {
        if (dirty_rt_overflow) return true;
        if (dirty_rt_count == 0u || !buf || !buf->_bo || buf->_length == 0u) return false;
        const uint64_t va0 = ninpia_va_canonical(ninpia_buf_gpu_va(buf, 0u));
        const uint64_t va1 = (UINT64_MAX - va0 >= buf->_length) ? (va0 + buf->_length) : UINT64_MAX;
        return range_aliases_dirty(va0, va1);
    }

    bool raw_va_aliases_any_dirty(uint64_t va, uint64_t sz) const {
        if (dirty_rt_overflow) return true;
        if (dirty_rt_count == 0u || va == 0ull) return false;
        const uint64_t va0 = ninpia_va_canonical(va);
        const uint64_t len = (sz > 0ull) ? sz : 4096ull;
        const uint64_t va1 = (UINT64_MAX - va0 >= len) ? (va0 + len) : UINT64_MAX;
        return range_aliases_dirty(va0, va1);
    }

    void add_read_tex(NinpiaMTLTexture *tex) {
        if (!tex || read_res_overflow) return;
        const void *rk = ninpia_tex_alias_root_key(tex);
        uint64_t va0 = 0ull, va1 = 0ull;
        ninpia_tex_gpu_va_range(tex, &va0, &va1);
        for (uint32_t i = 0u; i < read_res_count; ++i) {
            if (read_res[i].rootKey == rk && read_res[i].vaStart == va0 && read_res[i].vaEnd == va1) {
                return;
            }
        }
        if (read_res_count < kMaxReadRes) {
            NinpiaReadResEntry &e = read_res[read_res_count++];
            e.rootKey = rk;
            e.vaStart = va0;
            e.vaEnd = va1;
        } else {
            read_res_overflow = true;
        }
    }

    bool tex_aliases_any_read(NinpiaMTLTexture *tex) const {
        if (read_res_overflow) return true;
        if (read_res_count == 0u || !tex) return false;
        const void *rk = ninpia_tex_alias_root_key(tex);
        uint64_t va0 = 0ull, va1 = 0ull;
        ninpia_tex_gpu_va_range(tex, &va0, &va1);
        for (uint32_t i = 0u; i < read_res_count; ++i) {
            const NinpiaReadResEntry &e = read_res[i];
            if ((rk && e.rootKey == rk) ||
                (va0 != 0ull && e.vaStart != 0ull && va0 < e.vaEnd && e.vaStart < va1)) {
                return true;
            }
        }
        return false;
    }

    bool attachment_conflicts_dirty(NinpiaMTLTexture *tex, uint8_t slot, uint8_t mip,
                                    uint16_t sliceStart, uint16_t sliceMax, bool isDepth) const {
        if (dirty_rt_overflow) return true;
        if (dirty_rt_count == 0u || !tex) return false;
        const void *rk = ninpia_tex_alias_root_key(tex);
        uint64_t va0 = 0ull, va1 = 0ull;
        ninpia_tex_gpu_va_range(tex, &va0, &va1);
        const uint32_t pfmt = static_cast<uint32_t>(tex->_pixelFormat);
        for (uint32_t i = 0u; i < dirty_rt_count; ++i) {
            const NinpiaDirtyRtEntry &e = dirty_rts[i];
            const bool sameKey = (rk && e.rootKey == rk);
            const bool overlapVa = (va0 != 0ull && e.vaStart != 0ull && va0 < e.vaEnd && e.vaStart < va1);
            if (sameKey || overlapVa) {
                const bool exactSameTarget =
                    sameKey && e.slot == slot && e.mip == mip &&
                    e.sliceStart == sliceStart && e.sliceMax == sliceMax &&
                    e.pixelFormat == pfmt && e.isDepth == isDepth;
                if (!exactSameTarget) {
                    return true;
                }
            }
        }
        return false;
    }
};

- (int)ninpiaExecRenderBatches:(NSArray *)batches
                      range:(NSRange)range
                        ctx:(NinpiaExecCtx &)ctx
            dirtyShadowOuts:(NSMutableSet<NinpiaMTLTexture *> *__strong &)dirtyShadowOuts
                     errMsg:(NSString **)outErr {
    const bool coalesce = ninpia_rp_coalesce_enabled();
    const bool draw_dedup = ninpia_draw_dedup_enabled();
    NinpiaRenderIbState rs(ctx);
    pm4_cmdbuf_t &cb = rs.cb;
    uint64_t &ib_va = rs.ib_va;

    bool has_cur_vp = false;
    MTLViewport cur_vp{};
    bool has_cur_sc = false;
    MTLScissorRect cur_sc{};
    bool has_cur_cull = false;
    MTLCullMode cur_cull = MTLCullModeNone;
    MTLWinding cur_winding = MTLWindingCounterClockwise;
    MTLTriangleFillMode cur_fill_mode = MTLTriangleFillModeFill;
    bool cur_depth_bias_en = false;
    bool has_cur_depth_bias = false;
    float cur_depth_bias = 0.0f;
    float cur_depth_slope = 0.0f;
    float cur_depth_clamp = 0.0f;
    bool has_cur_bs = false;
    gfx11_blend_state_t cur_bs[8] = {};
    uint32_t cur_bs_mrts = 0u;
    __unsafe_unretained NinpiaMTLRenderPipelineState *cur_blend_pso = nil;
    bool cur_has_blend_color = false;
    float cur_blend_color[4] = {};
    bool has_cur_rbplus = false;
    gfx11_rbplus_mrt_t cur_rbp[8] = {};
    uint32_t cur_rbp_mrts = 0u;
    uint32_t cur_rbplus_spi_fmt = 0u;
    bool has_cur_ds = false;
    gfx11_depth_stencil_state_t cur_ds{};
    __unsafe_unretained NinpiaMTLDepthStencilState *cur_dss_obj = nil;
    uint32_t cur_sref_f = 0u;
    uint32_t cur_sref_b = 0u;
    bool cur_ds_has_d = false;
    bool cur_ds_has_s = false;
    __unsafe_unretained NinpiaMTLRenderPipelineState *cur_pso = nil;
    uint64_t cur_vs_va = 0ull;
    uint32_t cur_gs_ud[16] = {};
    uint32_t cur_gs_num_ud = 0u;
    uint32_t cur_ps_ud[16] = {};
    uint32_t cur_ps_num_ud = 0u;
    bool has_cur_gs_state = false;
    gfx11_ngg_state_t cur_gs_state{};
    bool has_cur_ps_state = false;
    gfx11_ps_state_t cur_ps_state{};
    const char *psoDiffEnv = getenv("NINPIA_NO_PSO_DIFF");
    const bool usePsoDiff = !(psoDiffEnv && psoDiffEnv[0] == '1' && psoDiffEnv[1] == '\0');

    bool has_prev_vs_rtbl = false;
    uint64_t prev_vs_rtbl_va = 0u;
    uint32_t prev_vs_rtbl_bytes = 0u;
    uint32_t prev_vs_rtbl_tex_slots = 0u;
    bool prev_vs_wrote_vtx_strides = false;
    bool prev_vs_wrote_attr = false;
    const NinpiaStageSnapshot *prev_vs_snap = nullptr;
    uint32_t prev_vs_inline_srds[NINPIA_GFX_MAX_INLINE_SAMP_SLOTS][4] = {};
    uint32_t prev_vs_num_inline = 0u;

    bool has_prev_ps_rtbl = false;
    uint64_t prev_ps_rtbl_va = 0u;
    uint32_t prev_ps_rtbl_bytes = 0u;
    uint32_t prev_ps_rtbl_tex_slots = 0u;
    const NinpiaStageSnapshot *prev_ps_snap = nullptr;
    uint32_t prev_ps_inline_srds[NINPIA_GFX_MAX_INLINE_SAMP_SLOTS][4] = {};
    uint32_t prev_ps_num_inline = 0u;
    uint8_t prev_ps_fb_mask = 0u;
    uint32_t prev_ps_img_wmask[NINPIA_GFX_IMAGE_MASK_WORDS] = {};
    bool cur_rast_kill = false;
    MTLDepthClipMode cur_depth_clip = MTLDepthClipModeClip;
    bool cur_a2c = false;
    bool cur_dual_quad_disable = false;
    uint32_t cur_gfx_scratch_wave_bytes = 0u;
    uint32_t cur_prim_type = 0u;
    uint8_t cur_index_type = 0xFFu;
    uint32_t cur_reset_indx = 0u;
    uint32_t cur_num_instances = 0u;

    auto reset_render_state = [&]() {
        has_cur_vp = false;
        has_cur_sc = false;
        has_cur_cull = false;
        cur_fill_mode = MTLTriangleFillModeFill;
        cur_depth_bias_en = false;
        has_cur_depth_bias = false;
        cur_depth_bias = 0.0f;
        cur_depth_slope = 0.0f;
        cur_depth_clamp = 0.0f;
        has_cur_bs = false;
        cur_bs_mrts = 0u;
        cur_blend_pso = nil;
        cur_has_blend_color = false;
        has_cur_rbplus = false;
        cur_rbp_mrts = 0u;
        has_cur_ds = false;
        cur_dss_obj = nil;
        cur_ds_has_d = false;
        cur_ds_has_s = false;
        cur_pso = nil;
        cur_vs_va = 0ull;
        cur_gs_num_ud = 0u;
        cur_ps_num_ud = 0u;
        has_cur_gs_state = false;
        has_cur_ps_state = false;
        has_prev_vs_rtbl = false;
        prev_vs_rtbl_va = 0u;
        prev_vs_rtbl_bytes = 0u;
        prev_vs_rtbl_tex_slots = 0u;
        prev_vs_wrote_vtx_strides = false;
        prev_vs_wrote_attr = false;
        prev_vs_snap = nullptr;
        prev_vs_num_inline = 0u;
        has_prev_ps_rtbl = false;
        prev_ps_rtbl_va = 0u;
        prev_ps_rtbl_bytes = 0u;
        prev_ps_rtbl_tex_slots = 0u;
        prev_ps_snap = nullptr;
        prev_ps_num_inline = 0u;
        prev_ps_fb_mask = 0u;
        memset(prev_ps_img_wmask, 0, sizeof(prev_ps_img_wmask));
        cur_rast_kill = false;
        cur_depth_clip = MTLDepthClipModeClip;
        cur_a2c = false;
        cur_dual_quad_disable = false;
        cur_gfx_scratch_wave_bytes = 0u;
        cur_prim_type = 0u;
        cur_index_type = 0xFFu;
        cur_reset_indx = 0u;
        cur_num_instances = 0u;
    };

    auto reset_all_ib_state = [&]() {
        rs.reset_fb_state();
        reset_render_state();
    };

    auto open_render_ib = [&]() -> int {
        if (rs.ib_open) return 0;
        int brc = ctx.begin_ib_slot(&cb, &ib_va);
        if (brc != 0) return brc;
        rs.ib_open = true;
        rs.opened_ib_gen = ctx.ib_begin_gen;
        rs.ib_pass_count = 0u;
        rs.ib_draw_count = 0u;
        rs.first_pass_tag[0] = '\0';
        rs.first_pass_meta = NinpiaRenderTagMeta{};
        reset_all_ib_state();
        /* v77: Skip redundant leading ACQUIRE_MEM(0xC3B1) on IB 0 of a GFX submission
         * because NinpiaKMD Build 73+ (debug.ninpia_gfx_acquire=7) already emits
         * ACQUIRE_MEM(0xC3B1) + PFP_SYNC_ME immediately before IB 0 on the kernel ring. */
        int lerc = ctx.emit_leading_acquire_if_needed(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
        if (lerc != 0) return -lerc;
        return 0;
    };

    auto close_render_ib = [&](bool sync) -> int {
        if (!rs.ib_open) {
            return sync ? ctx.drain_all_slots() : 0;
        }
        if (cb.err == 0 && cb.len_dw > 0u) {
            if (rs.ever_drew_in_ib || rs.ever_cleared_in_ib ||
                rs.dirty_rt_count > 0u || rs.dirty_rt_overflow || rs.uav_dirty) {
                int ferc = ctx.emit_gfx_flush_cb_db(&cb);
                if (ferc != 0) {
                    if (outErr) *outErr = @"GFX flush CB/DB emit failed";
                    return -ferc;
                }
            } else if (rs.gl2_dirty || rs.blit_state.compute_dirty_l2) {
                /* Hot-GL2 intra-IB flush left clean CB/DB data resident in GL2; write back GL2
                 * before IB close so CPU readbacks and DCN scanout always see coherent DRAM. */
                int aerc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
                if (aerc != 0) {
                    if (outErr) *outErr = @"GFX close GL2 writeback emit failed";
                    return -aerc;
                }
            }
        }
        if (rs.first_pass_tag[0] != '\0') {
            if (rs.ib_pass_count > 1u) {
                snprintf(ctx.cur_ib_tag, sizeof(ctx.cur_ib_tag),
                         "render[rps=%u draws=%u] %.192s",
                         rs.ib_pass_count, rs.ib_draw_count, rs.first_pass_tag);
            } else {
                const size_t tlen = strnlen(rs.first_pass_tag, sizeof(ctx.cur_ib_tag) - 1u);
                memcpy(ctx.cur_ib_tag, rs.first_pass_tag, tlen);
                ctx.cur_ib_tag[tlen] = '\0';
            }
        } else if (rs.first_pass_meta.valid) {
            ctx.cur_ib_meta = rs.first_pass_meta;
            ctx.cur_ib_meta.pass_count = static_cast<uint16_t>(
                (rs.ib_pass_count < 0xFFFFu) ? rs.ib_pass_count : 0xFFFFu);
            ctx.cur_ib_meta.draw_count = rs.ib_draw_count;
        }
        const uint64_t sub_va = ib_va;
        rs.ib_open = false;
        ib_va = 0ull;
        rs.ib_pass_count = 0u;
        rs.ib_draw_count = 0u;
        rs.first_pass_tag[0] = '\0';
        rs.first_pass_meta = NinpiaRenderTagMeta{};
        reset_all_ib_state();
        int src = sync ? ctx.submit_and_wait(NINPIA_AMDGPU_HW_IP_GFX, sub_va, &cb)
                       : ctx.submit_async(NINPIA_AMDGPU_HW_IP_GFX, sub_va, &cb, nullptr);
        return src;
    };

    auto ensure_ib_headroom = [&](uint32_t need_dw) -> int {
        if (!rs.ib_open) return open_render_ib();
        if (cb.cap_dw - cb.len_dw < need_dw) {
            int crc = close_render_ib(/*sync=*/false);
            if (crc != 0) return crc;
            return open_render_ib();
        }
        return 0;
    };

    auto flush_cb_db_in_ib = [&]() -> int {
        if (!rs.ib_open) return 0;
        if (cb.cap_dw - cb.len_dw < 32u) {
            int crc = close_render_ib(/*sync=*/false);
            if (crc != 0) return crc;
            return open_render_ib();
        }
        const bool hotGl2 = ninpia_hot_gl2_enabled();
        int ferc = hotGl2 ? ctx.emit_gfx_flush_cb_db_hot_gl2(&cb)
                          : ctx.emit_gfx_flush_cb_db(&cb);
        if (ferc != 0) {
            if (outErr) *outErr = @"GFX flush CB/DB emit failed";
            return -ferc;
        }
        rs.clear_dirty_rts();
        /* CB/DB/L1 are now drained into GL2 (or DRAM if !hotGl2); track gl2_dirty so
         * close_render_ib() emits a lightweight 8-dw GL2 WB if no new CB/DB draws follow. */
        rs.ever_drew_in_ib = false;
        rs.ever_cleared_in_ib = false;
        rs.gl2_dirty = hotGl2;
        rs.blit_state.compute_dirty_l2 = hotGl2;
        rs.blit_state.dma_dirty = false;
        return 0;
    };

    auto ensure_dma_fill_headroom = [&](uint64_t byte_count) -> int {
        const uint64_t chunks = (byte_count + static_cast<uint64_t>(GFX11_CP_DMA_MAX_BYTES) - 1ull) /
                                static_cast<uint64_t>(GFX11_CP_DMA_MAX_BYTES);
        const uint64_t need_dw = chunks * 7ull + 64ull;
        if (need_dw <= 7680ull) {
            return ensure_ib_headroom(static_cast<uint32_t>(need_dw));
        }
        if (rs.dirty_rt_count > 0u || rs.dirty_rt_overflow || rs.uav_dirty) {
            int frc = flush_cb_db_in_ib();
            if (frc != 0) return frc;
        }
        return ensure_ib_headroom(160u);
    };

    auto sync_ib_gen_after_dma = [&]() {
        if (ctx.ib_begin_gen != rs.opened_ib_gen) {
            rs.opened_ib_gen = ctx.ib_begin_gen;
            reset_all_ib_state();
        }
    };

    /* v74 + v77: Fast 12-CU parallel compute linear fill (>=64 KiB) with &rs.blit_state
     * SH compute state dedup and transparent fallback to dma_fill_chunked. */
    auto emit_fast_fill = [&](uint64_t dst_va, uint32_t fill_val, uint64_t byte_count,
                              bool emit_acquire) -> int {
        if (byte_count == 0ull) return 0;
        if (!ninpia_compute_clear_disabled() &&
            byte_count >= 65536ull &&
            byte_count <= 0xFFFF0000ull &&
            (dst_va & 3ull) == 0ull &&
            (byte_count & 3ull) == 0ull) {
            int hrc = ensure_ib_headroom(160u);
            if (hrc != 0) return hrc;
            const bool hotGl2 = ninpia_hot_gl2_enabled();
            const uint32_t fillGcr =
                emit_acquire
                    ? (hotGl2 ? GFX11_GCR_CNTL_HOT_GL2_META : GFX11_GCR_CNTL_COMPUTE_ALL)
                    : GFX11_GCR_CNTL_COMPUTE_L1_ONLY;
            int crc = ninpia_try_compute_fill_u32(
                ctx, _device, &cb, dst_va, fill_val, byte_count,
                fillGcr, &rs.blit_state);
            if (crc == 0) {
                if (hotGl2 || !emit_acquire) {
                    rs.gl2_dirty = true;
                }
                return 0;
            }
            if (crc != EAGAIN && crc != ENOBUFS) {
                return crc;
            }
        }
        int drc = ensure_dma_fill_headroom(byte_count);
        if (drc != 0) return drc;
        if (rs.gl2_dirty || rs.blit_state.compute_dirty_l2) {
            int gerc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
            if (gerc != 0) return -gerc;
            rs.gl2_dirty = false;
            rs.blit_state.compute_dirty_l2 = false;
        }
        drc = ctx.dma_fill_chunked(&cb, &ib_va, NINPIA_AMDGPU_HW_IP_GFX,
                                   dst_va, fill_val, byte_count);
        sync_ib_gen_after_dma();
        if (drc != 0) return drc;
        if (emit_acquire) {
            int erc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
            if (erc != 0) return -erc;
            rs.gl2_dirty = false;
            rs.blit_state.dma_dirty = false;
            rs.blit_state.compute_dirty_l2 = false;
        } else {
            rs.blit_state.dma_dirty = true;
        }
        return 0;
    };

    for (NSUInteger bi = range.location; bi < range.location + range.length; ++bi) {
        NinpiaRenderBatch *batch = static_cast<NinpiaRenderBatch *>(batches[bi]);
        if (!batch) continue;

    /* M9A: Expand any ICB executions before starting the render pass IB.
     * Wait for prior GPU batches so GPU-encoded ICB slots & Private rangeBufs are coherent. */
    std::vector<NinpiaRenderDrawRec> *drawsVec = &batch->_draws;
    if (batch->_hasIcbExec && !batch->_draws.empty()) {
        int wrc = close_render_ib(/*sync=*/true);
        if (wrc != 0) return wrc;
        batch->_expandedDraws.clear();
        batch->_expandedDraws.reserve(batch->_draws.size());
        for (const NinpiaRenderDrawRec &d : batch->_draws) {
            if (!d.isIcbExec) {
                batch->_expandedDraws.push_back(d);
            } else {
                uint32_t loc = 0u, len = 0u;
                int rrc = ninpia_read_icb_exec_range(ctx, d.icb, d.icbRange,
                                                  d.icbRangeBuf, d.icbRangeOff,
                                                  &loc, &len, outErr);
                if (rrc != 0) return rrc;
                if (len > 0u) {
                    int erc2 = ninpia_expand_render_icb(self->_device, d, loc, len, batch->_expandedDraws, outErr);
                    if (erc2 != 0) return erc2;
                }
            }
        }
        drawsVec = &batch->_expandedDraws;
    }

    /* Pre-sync any dirty parent buffers or shadow textures read by pre-pass tess/object shaders. */
    if (batch->_hasPatchDraw || batch->_hasMeshDraw || batch->_hasIcbExec) {
        if (dirtyShadowOuts.count > 0u) {
            NSMutableArray<NinpiaMTLTexture *> *preFlushes = nil;
            auto check_pre_buf = [&](NinpiaMTLBuffer *b) {
                if (!b) return;
                for (NinpiaMTLTexture *st in dirtyShadowOuts) {
                    if (st->_bufferShadow && st->_parentBuffer == b) {
                        if (!preFlushes) preFlushes = [NSMutableArray array];
                        if (![preFlushes containsObject:st]) [preFlushes addObject:st];
                    }
                }
            };
            for (const NinpiaRenderDrawRec &d : *drawsVec) {
                if (d.isPatchDraw) {
                    check_pre_buf(d.tessFactorBuffer);
                    check_pre_buf(d.patchIndexBuffer);
                    check_pre_buf(d.indirectBuffer);
                }
                if (d.isMeshDraw) {
                    if (const NinpiaStageSnapshot *os = d.objState.get()) {
                        const NinpiaBufEntry *ob = os->bufData();
                        const uint32_t nb = os->numBufs();
                        for (uint32_t bi = 0u; bi < nb; ++bi) {
                            if (ob[bi].kind == NinpiaBufKindBuffer && ob[bi].buffer()) {
                                check_pre_buf(ob[bi].buffer());
                            }
                        }
                    }
                    check_pre_buf(d.indirectBuffer);
                }
            }
            if (preFlushes.count > 0u) {
                int wrc = close_render_ib(/*sync=*/true);
                if (wrc != 0) return wrc;
                for (NinpiaMTLTexture *st in preFlushes) {
                    [st ninpiaSyncToParentBuffer];
                    [dirtyShadowOuts removeObject:st];
                }
            }
        }
        bool drainedObjShadows = false;
        for (const NinpiaRenderDrawRec &d : *drawsVec) {
            if (!d.isMeshDraw) continue;
            const NinpiaStageSnapshot *os = d.objState.get();
            if (!os || !os->hasShadowTex) continue;
            const NinpiaTexEntry *otx = os->texData();
            const uint32_t nt = os->numTexs();
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                NinpiaMTLTexture *ot = otx[ti].tex;
                const bool needIos = (ot && ot->_iosurfaceShadow);
                const bool needBuf = (ot && ot->_bufferShadow && ![dirtyShadowOuts containsObject:[ot ninpiaSyncRoot]]);
                if ((needIos || needBuf) && !drainedObjShadows) {
                    int wrc = close_render_ib(/*sync=*/true);
                    if (wrc != 0) return wrc;
                    drainedObjShadows = true;
                }
                if (needIos) [ot ninpiaSyncFromIOSurfaceIfNeeded];
                if (needBuf) [ot ninpiaSyncFromParentBuffer];
            }
        }
    }

    /* M9C: Run pre-pass compute tessellation for any patch draws before opening the render pass IB. */
    if (batch->_hasPatchDraw || batch->_hasIcbExec) {
        if (rs.ib_open) {
            int crc = close_render_ib(/*sync=*/false);
            if (crc != 0) return crc;
        }
        int trc = ninpia_prepare_patch_draws(self->_device, ctx, *drawsVec, outErr);
        if (trc != 0) return trc;
    }

    /* M9D: Run pre-pass Object shaders (and resolve mesh grid dims) before opening the render pass IB. */
    if (batch->_hasMeshDraw) {
        if (rs.ib_open) {
            int crc = close_render_ib(/*sync=*/false);
            if (crc != 0) return crc;
        }
        int mrc = ninpia_prepare_mesh_draws(self->_device, ctx, *drawsVec, outErr);
        if (mrc != 0) return mrc;
    }

    bool has_any_color = false;
    uint32_t max_mrt_count = 0u;
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (batch->_colorTextures[i]) {
            has_any_color = true;
            max_mrt_count = i + 1u;
        }
    }
    NinpiaMTLTexture *dTex = batch->_depthTexture;
    NinpiaMTLTexture *sTex = batch->_stencilTexture;
    uint32_t pass_w = 0u;
    uint32_t pass_h = 0u;
    uint32_t pass_samples = 0u;
    if (!has_any_color && !dTex && !sTex) {
        if (drawsVec->empty()) continue;
        if (batch->_renderTargetWidth == 0u || batch->_renderTargetHeight == 0u) {
            if (outErr) *outErr = @"render pass missing color/depth/stencil attachments";
            return EINVAL;
        }
        const uint32_t dsamp = batch->_defaultRasterSampleCount
                                   ? static_cast<uint32_t>(batch->_defaultRasterSampleCount)
                                   : 1u;
        if (dsamp != 1u && dsamp != 2u && dsamp != 4u && dsamp != 8u) {
            if (outErr) {
                *outErr = [NSString stringWithFormat:@"unsupported defaultRasterSampleCount %u", dsamp];
            }
            return ENOTSUP;
        }
        if (batch->_renderTargetWidth > 16384u || batch->_renderTargetHeight > 16384u) {
            if (outErr) *outErr = @"renderTargetWidth/Height out of range";
            return EINVAL;
        }
        pass_w = static_cast<uint32_t>(batch->_renderTargetWidth);
        pass_h = static_cast<uint32_t>(batch->_renderTargetHeight);
        pass_samples = dsamp;
    }

    uint32_t mrt_bpe[8] = {};
    gfx11_color_format_t mrt_gfmt[8] = {};
    uint32_t mrt_pitch_px[8] = {};
    uint64_t mrt_clear_bytes[8] = {};
    uint64_t mrt_slice_off[8] = {};
    uint64_t mrt_va[8] = {};
    uint32_t mrt_abs_lvl[8] = {};
    uint32_t mrt_abs_slice[8] = {};
    bool mrt_is_legacy_2d[8] = {};
    gfx11_color_target_t ct[8] = {};

    for (uint32_t i = 0u; i < 8u; ++i) {
        NinpiaMTLTexture *rt = batch->_colorTextures[i];
        if (!rt) continue;
        bool rt_samp = false;
        bool rt_rend = false;
        if (!rt->_renderable || rt->_isDepthStencil ||
            !ninpia_mtl_format_info(rt->_pixelFormat, &mrt_bpe[i], &mrt_gfmt[i], &rt_samp, &rt_rend) ||
            !rt_rend || rt->_gpuVA == 0u) {
            if (outErr) {
                *outErr = [NSString stringWithFormat:@"colorAttachments[%u].texture is not renderable", i];
            }
            return EINVAL;
        }
        const NSUInteger lvl = batch->_colorLevels[i];
        const NSUInteger slice = batch->_colorSlices[i];
        const NSUInteger numLevels = rt->_mipmapLevelCount ? rt->_mipmapLevelCount : 1u;
        if (lvl >= numLevels) {
            if (outErr) {
                *outErr = [NSString stringWithFormat:@"colorAttachments[%u].level out of bounds", i];
            }
            return EINVAL;
        }
        const NSUInteger maxSlices = (rt->_textureType == MTLTextureType3D)
                                         ? [rt ninpiaMipDepth:lvl]
                                         : [rt ninpiaTotalSlices];
        if (slice >= maxSlices) {
            if (outErr) {
                *outErr = [NSString stringWithFormat:@"colorAttachments[%u].slice out of bounds", i];
            }
            return EINVAL;
        }
        const uint32_t mip_w = static_cast<uint32_t>([rt ninpiaMipWidth:lvl]);
        const uint32_t mip_h = static_cast<uint32_t>([rt ninpiaMipHeight:lvl]);
        const uint32_t s = rt->_sampleCount ? static_cast<uint32_t>(rt->_sampleCount) : 1u;
        if (s != 1u && s != 2u && s != 4u && s != 8u) {
            if (outErr) {
                *outErr = [NSString stringWithFormat:@"colorAttachments[%u] unsupported sampleCount %u", i, s];
            }
            return ENOTSUP;
        }
        if (pass_w == 0u) {
            pass_w = mip_w;
            pass_h = mip_h;
            pass_samples = s;
        } else if (mip_w != pass_w || mip_h != pass_h) {
            if (outErr) {
                *outErr = [NSString stringWithFormat:@"colorAttachments[%u] dimensions mismatch render pass", i];
            }
            return EINVAL;
        } else if (s != pass_samples) {
            if (outErr) {
                *outErr = [NSString stringWithFormat:@"colorAttachments[%u] sampleCount mismatch render pass", i];
            }
            return EINVAL;
        }

        const uint32_t absLvl = static_cast<uint32_t>(rt->_baseMipLevel + lvl);
        const uint32_t absSlice = static_cast<uint32_t>(rt->_baseArraySlice + slice);
        mrt_abs_lvl[i] = absLvl;
        mrt_abs_slice[i] = absSlice;
        mrt_is_legacy_2d[i] = (pass_samples == 1u && lvl == 0u && rt->_baseMipLevel == 0u &&
                               rt->_rootMipmapLevelCount <= 1u &&
                               slice == 0u && rt->_baseArraySlice == 0u &&
                               rt->_textureType == MTLTextureType2D);

        if (rt->_swizzleMode != 0u) {
            const uint64_t rootVa = ninpia_va_canonical([rt ninpiaRootGpuVA]);
            const uint32_t rootW = static_cast<uint32_t>(rt->_rootWidth ? rt->_rootWidth : rt->_width);
            const uint32_t rootH = static_cast<uint32_t>(rt->_rootHeight ? rt->_rootHeight : rt->_height);
            const uint32_t rootLevels = rt->_rootMipmapLevelCount
                                            ? static_cast<uint32_t>(rt->_rootMipmapLevelCount)
                                            : 1u;
            if (rootW == 0u || rootH == 0u || mip_w == 0u || mip_h == 0u ||
                (rootVa & 0xFFu) != 0u || rt->_sliceBytes == 0u) {
                if (outErr) *outErr = @"tiled render target dimensions/alignment invalid";
                return EINVAL;
            }
            mrt_va[i] = rootVa;
            mrt_pitch_px[i] = 0u;
            mrt_clear_bytes[i] = rt->_sliceBytes;
            mrt_slice_off[i] = static_cast<uint64_t>(absSlice) * static_cast<uint64_t>(rt->_sliceBytes);

            ct[i].base_va = rootVa;
            ct[i].width = rootW;
            ct[i].height = rootH;
            ct[i].pitch_pixels = 0u;
            ct[i].format = mrt_gfmt[i];
            ct[i].swizzle_mode = rt->_swizzleMode;
            ct[i].epitch = rt->_epitch;
            ct[i].tile_swizzle = rt->_tileSwizzle;
            ct[i].num_samples = pass_samples;
            ct[i].mip_level = absLvl;
            ct[i].max_mip = (rootLevels > 0u) ? (rootLevels - 1u) : 0u;
            ct[i].slice_start = absSlice;
            uint32_t sliceMax = absSlice;
            if (batch->_renderTargetArrayLength > 1u && maxSlices > 1u) {
                const uint32_t wantMax = absSlice + static_cast<uint32_t>(batch->_renderTargetArrayLength - 1u);
                const uint32_t rootMax = static_cast<uint32_t>([rt ninpiaRootTotalSlices]);
                const uint32_t boundMax = (rt->_textureType == MTLTextureType3D)
                                              ? static_cast<uint32_t>([rt ninpiaMipDepth:lvl])
                                              : rootMax;
                if (boundMax > 0u) {
                    sliceMax = (wantMax < boundMax) ? wantMax : (boundMax - 1u);
                }
            }
            ct[i].slice_max = sliceMax;
            if (rt->_dccEnabled) {
                ct[i].dcc_enabled = true;
                ct[i].dcc_meta_va = rt->_dccMetaVA;
                ct[i].dcc_meta_alignment = static_cast<uint32_t>(rt->_dccMetaAlign);
                ct[i].dcc_pipe_aligned = rt->_dccPipeAligned;
                ct[i].dcc_independent_64b = rt->_dccIndep64B;
                ct[i].dcc_independent_128b = rt->_dccIndep128B;
                ct[i].dcc_max_comp_block = rt->_dccMaxCompBlock;
            }
        } else {
            if (pass_samples > 1u) {
                if (outErr) *outErr = @"linear MSAA render target unsupported";
                return ENOTSUP;
            }
            uint64_t baseVa = rt->_gpuVA;
            uint32_t pitchPx = [rt ninpiaPitchPixels];
            uint64_t pitchBytes = static_cast<uint64_t>(rt->_bytesPerRow);
            if (rt->_hasColorLayout && absLvl < NINPIA_COLOR_MAX_MIP_LEVELS &&
                (absLvl > 0u || rt->_textureType == MTLTextureType3D)) {
                const ninpia_color_mip_t &m = rt->_colorLayout.mips[absLvl];
                uint64_t sOff = 0u;
                if (!mul_u64_checked(absSlice, rt->_sliceBytes, &sOff) ||
                    !add_u64_checked([rt ninpiaRootGpuVA], sOff, &baseVa) ||
                    !add_u64_checked(baseVa, m.offset, &baseVa)) {
                    if (outErr) *outErr = @"linear render target slice/mip offset overflow";
                    return EINVAL;
                }
                mrt_slice_off[i] = sOff + m.offset;
                if (m.pitch_pixels != 0u) {
                    pitchPx = m.pitch_pixels;
                    pitchBytes = static_cast<uint64_t>(pitchPx) * static_cast<uint64_t>(mrt_bpe[i]);
                }
            } else {
                uint64_t sOff = 0u;
                if (!mul_u64_checked(slice, rt->_sliceBytes, &sOff) ||
                    !add_u64_checked(rt->_gpuVA, sOff, &baseVa)) {
                    if (outErr) *outErr = @"colorAttachment slice offset overflow";
                    return EINVAL;
                }
                mrt_slice_off[i] = sOff;
            }
            baseVa = ninpia_va_canonical(baseVa);
            uint64_t calcPitchBytes = 0u;
            uint64_t rtRowBytes = 0u;
            uint64_t spanRows = 0u;
            if (mip_w == 0u || mip_h == 0u || pitchPx < mip_w ||
                !mul_u64_checked(pitchPx, mrt_bpe[i], &calcPitchBytes) ||
                calcPitchBytes != pitchBytes ||
                (pitchBytes & 0xFFu) != 0u ||
                !mul_u64_checked(mip_w, mrt_bpe[i], &rtRowBytes) ||
                !mul_u64_checked(static_cast<uint64_t>(mip_h - 1u), pitchBytes, &spanRows) ||
                !add_u64_checked(spanRows, rtRowBytes, &mrt_clear_bytes[i])) {
                if (outErr) *outErr = @"render target pitch/dimensions invalid or not 256B aligned";
                return EINVAL;
            }
            mrt_va[i] = baseVa;
            mrt_pitch_px[i] = pitchPx;

            ct[i].base_va = baseVa;
            ct[i].width = mip_w;
            ct[i].height = mip_h;
            ct[i].pitch_pixels = pitchPx;
            ct[i].format = mrt_gfmt[i];
            ct[i].swizzle_mode = 0u;
            ct[i].num_samples = 1u;
        }
    }

    gfx11_depth_target_t dt{};
    if (dTex) {
        if (!dTex->_isDepthStencil || dTex->_dsLayout.z_format == 0u || dTex->_zGpuVA == 0u) {
            if (outErr) *outErr = @"depthAttachment.texture does not have a depth plane";
            return EINVAL;
        }
        const NSUInteger dMips = dTex->_mipmapLevelCount ? dTex->_mipmapLevelCount : 1u;
        const NSUInteger dSlices = [dTex ninpiaTotalSlices];
        if (batch->_depthLevel >= dMips || batch->_depthSlice >= dSlices) {
            if (outErr) *outErr = @"depthAttachment level/slice out of bounds";
            return EINVAL;
        }
        const uint32_t ds = dTex->_sampleCount ? static_cast<uint32_t>(dTex->_sampleCount) : 1u;
        const uint32_t dw = static_cast<uint32_t>([dTex ninpiaMipWidth:batch->_depthLevel]);
        const uint32_t dh = static_cast<uint32_t>([dTex ninpiaMipHeight:batch->_depthLevel]);
        if (pass_w == 0u) {
            pass_w = dw;
            pass_h = dh;
            pass_samples = ds;
        } else if (dw != pass_w || dh != pass_h || ds != pass_samples) {
            if (outErr) *outErr = @"depthAttachment dimensions/sampleCount mismatch render target";
            return EINVAL;
        }
        const uint32_t dRootW = static_cast<uint32_t>(dTex->_rootWidth ? dTex->_rootWidth : dTex->_width);
        const uint32_t dRootH = static_cast<uint32_t>(dTex->_rootHeight ? dTex->_rootHeight : dTex->_height);
        const uint32_t dRootSlices = static_cast<uint32_t>([dTex ninpiaRootTotalSlices]);
        dt.z_va = dTex->_zGpuVA;
        dt.z_format = dTex->_dsLayout.z_format;
        dt.z_swizzle_mode = dTex->_dsLayout.z_swizzle_mode;
        dt.width = dRootW;
        dt.height = dRootH;
        dt.num_samples = pass_samples;
        dt.mip_level = static_cast<uint32_t>(dTex->_baseMipLevel + batch->_depthLevel);
        dt.max_mip = dTex->_rootMipmapLevelCount ? static_cast<uint32_t>(dTex->_rootMipmapLevelCount - 1u) : dt.mip_level;
        dt.slice_start = static_cast<uint32_t>(dTex->_baseArraySlice + batch->_depthSlice);
        uint32_t dSliceMax = dt.slice_start;
        if (batch->_renderTargetArrayLength > 1u && dRootSlices > 1u) {
            const uint32_t wantMax = dt.slice_start + static_cast<uint32_t>(batch->_renderTargetArrayLength - 1u);
            dSliceMax = (wantMax < dRootSlices) ? wantMax : (dRootSlices - 1u);
        }
        dt.slice_max = dSliceMax;
        NinpiaMTLTexture *dRoot = [dTex ninpiaSyncRoot];
        if (dTex->_htileEnabled && dTex->_htileVA != 0ull &&
            dt.mip_level == 0u && dt.slice_start == 0u && dt.slice_max == 0u) {
            dt.htile_enabled = true;
            dt.htile_va = dTex->_htileVA;
            dt.clear_depth = (batch->_depthLoadAction == MTLLoadActionClear)
                                 ? static_cast<float>(batch->_clearDepth)
                                 : dRoot->_lastClearDepth;
            dt.clear_stencil = static_cast<uint8_t>(batch->_clearStencil & 0xFFu);
        }
    }
    if (sTex) {
        if (!sTex->_isDepthStencil || sTex->_dsLayout.s_format == 0u || sTex->_sGpuVA == 0u) {
            if (outErr) *outErr = @"stencilAttachment.texture does not have a stencil plane";
            return EINVAL;
        }
        const NSUInteger sMips = sTex->_mipmapLevelCount ? sTex->_mipmapLevelCount : 1u;
        const NSUInteger sSlices = [sTex ninpiaTotalSlices];
        if (batch->_stencilLevel >= sMips || batch->_stencilSlice >= sSlices) {
            if (outErr) *outErr = @"stencilAttachment level/slice out of bounds";
            return EINVAL;
        }
        const uint32_t ss = sTex->_sampleCount ? static_cast<uint32_t>(sTex->_sampleCount) : 1u;
        const uint32_t sw = static_cast<uint32_t>([sTex ninpiaMipWidth:batch->_stencilLevel]);
        const uint32_t sh = static_cast<uint32_t>([sTex ninpiaMipHeight:batch->_stencilLevel]);
        if (pass_w == 0u) {
            pass_w = sw;
            pass_h = sh;
            pass_samples = ss;
        } else if (sw != pass_w || sh != pass_h || ss != pass_samples) {
            if (outErr) *outErr = @"stencilAttachment dimensions/sampleCount mismatch render target";
            return EINVAL;
        }
        dt.s_va = sTex->_sGpuVA;
        dt.s_format = sTex->_dsLayout.s_format;
        dt.s_swizzle_mode = sTex->_dsLayout.s_swizzle_mode;
        if (!dTex) {
            const uint32_t sRootW = static_cast<uint32_t>(sTex->_rootWidth ? sTex->_rootWidth : sTex->_width);
            const uint32_t sRootH = static_cast<uint32_t>(sTex->_rootHeight ? sTex->_rootHeight : sTex->_height);
            const uint32_t sRootSlices = static_cast<uint32_t>([sTex ninpiaRootTotalSlices]);
            dt.width = sRootW;
            dt.height = sRootH;
            dt.num_samples = pass_samples;
            dt.mip_level = static_cast<uint32_t>(sTex->_baseMipLevel + batch->_stencilLevel);
            dt.max_mip = sTex->_rootMipmapLevelCount ? static_cast<uint32_t>(sTex->_rootMipmapLevelCount - 1u) : dt.mip_level;
            dt.slice_start = static_cast<uint32_t>(sTex->_baseArraySlice + batch->_stencilSlice);
            uint32_t sSliceMax = dt.slice_start;
            if (batch->_renderTargetArrayLength > 1u && sRootSlices > 1u) {
                const uint32_t wantMax = dt.slice_start + static_cast<uint32_t>(batch->_renderTargetArrayLength - 1u);
                sSliceMax = (wantMax < sRootSlices) ? wantMax : (sRootSlices - 1u);
            }
            dt.slice_max = sSliceMax;
        }
    }
    if (pass_samples == 0u) {
        pass_samples = 1u;
    }
    const uint32_t rt_w = pass_w;
    const uint32_t rt_h = pass_h;

    if (!_device || !_device->_attrRingBo) {
        if (outErr) *outErr = @"device missing GFX11 attribute ring BO";
        return EINVAL;
    }

    bool do_clear_any_color = false;
    bool do_resolve_any = false;
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (batch->_colorTextures[i] && batch->_loadActions[i] == MTLLoadActionClear) {
            do_clear_any_color = true;
        }
        if (batch->_colorTextures[i] && batch->_resolveTextures[i] &&
            (batch->_storeActions[i] == MTLStoreActionMultisampleResolve ||
             batch->_storeActions[i] == MTLStoreActionStoreAndMultisampleResolve)) {
            do_resolve_any = true;
        }
    }
    const bool do_clear_depth = (dTex != nil && batch->_depthLoadAction == MTLLoadActionClear);
    const bool do_clear_stencil = (sTex != nil && batch->_stencilLoadAction == MTLLoadActionClear);
    if (!do_clear_any_color && !do_clear_depth && !do_clear_stencil &&
        !do_resolve_any && drawsVec->empty()) {
        continue;
    }

    /* Pre-pass shadow-in for all active color targets (when Load/DontCare) and all VS/FS
     * sampled odd-pitch IOSurface / buffer shadow textures. Skipped in O(1) when none exist. */
    bool anyRtShadow = false;
    for (uint32_t i = 0u; i < 8u; ++i) {
        NinpiaMTLTexture *mrt = batch->_colorTextures[i];
        if (mrt && (mrt->_iosurfaceShadow || mrt->_bufferShadow)) {
            anyRtShadow = true;
            break;
        }
    }
    if (anyRtShadow || batch->_hasShadowTex || batch->_hasIcbExec ||
        batch->_usedResources.count > 0u ||
        batch->_usedWriteShadowTextures.count > 0u ||
        dirtyShadowOuts.count > 0u) {
        const void *rtMatchPtrs[8]{};
        uint32_t rtMatchCount = 0u;
        for (uint32_t i = 0u; i < 8u; ++i) {
            NinpiaMTLTexture *mrt = batch->_colorTextures[i];
            if (mrt && mrt->_iosurfaceShadow) {
                NinpiaIOSurfaceBacking *bk = [mrt ninpiaSyncBacking];
                NinpiaMTLTexture *root = [mrt ninpiaSyncRoot];
                const void *keyPtr = bk ? (__bridge const void *)bk
                                        : (__bridge const void *)root;
                rtMatchPtrs[rtMatchCount++] = keyPtr;
            }
        }
        const void *seenShadowStack[16]{};
        uint32_t seenShadowStackN = 0u;
        std::unordered_set<const void *> seenShadowOverflow;
        NSMutableArray<NinpiaMTLTexture *> *gpuShadowIns = nil;
        NSMutableArray<NinpiaMTLTexture *> *cpuShadowIns = nil;

        auto enqueue_shadow_in = [&](NinpiaMTLTexture *t, bool skipRtMatch) {
            if (!t || !t->_iosurfaceShadow) return;
            NinpiaIOSurfaceBacking *bk = [t ninpiaSyncBacking];
            NinpiaMTLTexture *root = [t ninpiaSyncRoot];
            const void *keyPtr = bk ? (__bridge const void *)bk
                                    : (__bridge const void *)root;
            if (skipRtMatch) {
                for (uint32_t ri = 0u; ri < rtMatchCount; ++ri) {
                    if (rtMatchPtrs[ri] == keyPtr) return;
                }
            }
            if (![t ninpiaShadowNeedsSyncFromIOSurface]) return;
            if (seenShadowOverflow.empty()) {
                for (uint32_t si = 0u; si < seenShadowStackN; ++si) {
                    if (seenShadowStack[si] == keyPtr) return;
                }
                if (seenShadowStackN < 16u) {
                    seenShadowStack[seenShadowStackN++] = keyPtr;
                } else {
                    seenShadowOverflow.reserve(32u);
                    for (uint32_t si = 0u; si < seenShadowStackN; ++si) {
                        seenShadowOverflow.insert(seenShadowStack[si]);
                    }
                    if (!seenShadowOverflow.insert(keyPtr).second) return;
                }
            } else {
                if (!seenShadowOverflow.insert(keyPtr).second) return;
            }
            if (bk && bk->_hostBo) {
                if (!gpuShadowIns) gpuShadowIns = [NSMutableArray array];
                [gpuShadowIns addObject:t];
            } else {
                if (!cpuShadowIns) cpuShadowIns = [NSMutableArray array];
                [cpuShadowIns addObject:t];
            }
        };

        /* Flush any dirty _bufferShadow textures whose _parentBuffer is bound as a buffer in this pass. */
        if (dirtyShadowOuts.count > 0u) {
            NSMutableArray<NinpiaMTLTexture *> *parentFlushes = nil;
            auto check_rp_buf = [&](NinpiaMTLBuffer *b) {
                if (!b) return;
                for (NinpiaMTLTexture *st in dirtyShadowOuts) {
                    if (st->_bufferShadow && st->_parentBuffer == b) {
                        if (!parentFlushes) parentFlushes = [NSMutableArray array];
                        if (![parentFlushes containsObject:st]) [parentFlushes addObject:st];
                    }
                }
            };
            auto check_snap_bufs = [&](const NinpiaStageSnapshot *s) {
                if (!s || s->bufMask == 0u) return;
                const NinpiaBufEntry *bd = s->bufData();
                const uint32_t nb = s->numBufs();
                for (uint32_t bi = 0u; bi < nb; ++bi) {
                    if (bd[bi].kind == NinpiaBufKindBuffer && bd[bi].buffer()) {
                        check_rp_buf(bd[bi].buffer());
                    }
                }
            };
            for (const NinpiaRenderDrawRec &draw : *drawsVec) {
                check_snap_bufs(draw.vsState.get());
                check_snap_bufs(draw.fsState.get());
                check_snap_bufs(draw.objState.get());
                check_snap_bufs(draw.meshState.get());
                if (draw.indexBuffer) check_rp_buf(draw.indexBuffer);
                if (draw.indirectBuffer) check_rp_buf(draw.indirectBuffer);
            }
            if (parentFlushes.count > 0u) {
                int wrc = close_render_ib(/*sync=*/true);
                if (wrc != 0) return wrc;
                for (NinpiaMTLTexture *st in parentFlushes) {
                    [st ninpiaSyncToParentBuffer];
                    [dirtyShadowOuts removeObject:st];
                }
            }
        }

        NSMutableSet<NinpiaMTLTexture *> *rtBufShadowRoots = nil;
        NSMutableSet<NinpiaMTLTexture *> *seenBufShadowIn = nil;
        for (uint32_t i = 0u; i < 8u; ++i) {
            NinpiaMTLTexture *mrt = batch->_colorTextures[i];
            if (mrt && mrt->_iosurfaceShadow &&
                (batch->_loadActions[i] == MTLLoadActionLoad ||
                 batch->_loadActions[i] == MTLLoadActionDontCare)) {
                enqueue_shadow_in(mrt, /*skipRtMatch=*/false);
            }
            if (mrt && mrt->_bufferShadow) {
                NinpiaMTLTexture *mroot = [mrt ninpiaSyncRoot];
                if (!rtBufShadowRoots) rtBufShadowRoots = [NSMutableSet set];
                [rtBufShadowRoots addObject:mroot];
                if ((batch->_loadActions[i] == MTLLoadActionLoad ||
                     batch->_loadActions[i] == MTLLoadActionDontCare) &&
                    ![dirtyShadowOuts containsObject:mroot] &&
                    ![seenBufShadowIn containsObject:mroot]) {
                    if (!seenBufShadowIn) seenBufShadowIn = [NSMutableSet set];
                    [seenBufShadowIn addObject:mroot];
                    if (!cpuShadowIns) cpuShadowIns = [NSMutableArray array];
                    [cpuShadowIns addObject:mrt];
                }
            }
        }
        auto enqueue_buf_shadow_in = [&](NinpiaMTLTexture *t) {
            if (!t || !t->_bufferShadow) return;
            NinpiaMTLTexture *root = [t ninpiaSyncRoot];
            if ([rtBufShadowRoots containsObject:root] ||
                [dirtyShadowOuts containsObject:root] ||
                [seenBufShadowIn containsObject:root]) {
                return;
            }
            if (!seenBufShadowIn) seenBufShadowIn = [NSMutableSet set];
            [seenBufShadowIn addObject:root];
            if (!cpuShadowIns) cpuShadowIns = [NSMutableArray array];
            [cpuShadowIns addObject:t];
        };
        if (batch->_hasShadowTex || batch->_hasIcbExec) {
            auto scan_snap_texs = [&](const NinpiaStageSnapshot *s) {
                if (!s || !s->hasShadowTex) return;
                const NinpiaTexEntry *td = s->texData();
                const uint32_t nt = s->numTexs();
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    enqueue_shadow_in(td[ti].tex, /*skipRtMatch=*/true);
                    enqueue_buf_shadow_in(td[ti].tex);
                }
            };
            for (const NinpiaRenderDrawRec &draw : *drawsVec) {
                scan_snap_texs(draw.vsState.get());
                scan_snap_texs(draw.fsState.get());
                scan_snap_texs(draw.objState.get());
                scan_snap_texs(draw.meshState.get());
            }
        }
        for (id res in batch->_usedResources) {
            if ([res isKindOfClass:[NinpiaMTLTexture class]]) {
                NinpiaMTLTexture *ut = static_cast<NinpiaMTLTexture *>(res);
                enqueue_shadow_in(ut, /*skipRtMatch=*/true);
                enqueue_buf_shadow_in(ut);
            }
        }
        for (NinpiaMTLTexture *wt in batch->_usedWriteShadowTextures) {
            if (wt && (wt->_iosurfaceShadow || wt->_bufferShadow)) {
                if (!dirtyShadowOuts) dirtyShadowOuts = [NSMutableSet set];
                [dirtyShadowOuts addObject:wt];
            }
        }

        if (cpuShadowIns.count > 0u) {
            int wrc = close_render_ib(/*sync=*/true);
            if (wrc != 0) return wrc;
            for (NinpiaMTLTexture *t in cpuShadowIns) {
                if (t->_iosurfaceShadow) [t ninpiaSyncFromIOSurfaceIfNeeded];
                if (t->_bufferShadow) [t ninpiaSyncFromParentBuffer];
            }
        }
        if (gpuShadowIns.count > 0u) {
            if (coalesce) {
                /* M13C: Emit shadow IOSurface b2t compute uploads inline into the open GFX IB
                 * (compute SH regs do not disturb GFX context/attr-ring state). */
                for (NinpiaMTLTexture *t in gpuShadowIns) {
                    int hrc = ensure_ib_headroom(160u);
                    if (hrc != 0) return hrc;
                    if (rs.uav_dirty || rs.tex_aliases_any_dirty(t) || rs.tex_aliases_any_read(t)) {
                        int frc = flush_cb_db_in_ib();
                        if (frc != 0) return frc;
                        hrc = ensure_ib_headroom(160u);
                        if (hrc != 0) return hrc;
                    }
                    /* v79: MUST pass &rs.blit_state so inline shadow_up (b2t_*) updates
                     * rs.blit_state.last_isa_va; omitting it left clear_u cached and caused
                     * subsequent clear_u dispatches to execute b2t_4 on clear_u's NULL buffer(1)
                     * -> TCP (cid=8) page fault storm & GPU hang! */
                    int xrc = ninpia_emit_shadow_iosurface_xfer(
                        ctx, &cb, t, /*isUpload=*/true,
                        ninpia_hot_gl2_enabled() ? GFX11_GCR_CNTL_HOT_GL2_META : GFX11_GCR_CNTL_COMPUTE_ALL,
                        &rs.blit_state);
                    if (xrc == 0) {
                        if (ninpia_hot_gl2_enabled()) rs.gl2_dirty = true;
                        [t ninpiaMarkShadowSyncedFromGpu];
                    } else {
                        int crc = close_render_ib(/*sync=*/true);
                        if (crc != 0) return crc;
                        [t ninpiaSyncFromIOSurfaceIfNeeded];
                    }
                }
            } else {
                pm4_cmdbuf_t scb{};
                uint64_t sib_va = 0u;
                bool sib_open = false;
                uint32_t sib_cnt = 0u;
                NinpiaBlitIbState shadowBst{};
                NSMutableArray<NinpiaMTLTexture *> *preSyncedPending = [NSMutableArray array];
                for (NinpiaMTLTexture *t in gpuShadowIns) {
                    if (!sib_open || (scb.cap_dw - scb.len_dw) < 168u || sib_cnt >= 64u) {
                        if (sib_open) {
                            if (shadowBst.compute_dirty_l2) {
                                int aerc = pm4_emit_acquire_mem_gfx11(&scb, GFX11_GCR_CNTL_COMPUTE_ALL);
                                if (aerc != 0) {
                                    ctx.abandon_ib_slot(sib_va);
                                    return -aerc;
                                }
                                shadowBst.compute_dirty_l2 = false;
                            }
                            snprintf(ctx.cur_ib_tag, sizeof(ctx.cur_ib_tag), "shadow_up cnt=%u", sib_cnt);
                            int src = ctx.submit_async(NINPIA_AMDGPU_HW_IP_GFX, sib_va, &scb, nullptr);
                            if (src != 0) return src;
                            for (NinpiaMTLTexture *pt in preSyncedPending) {
                                [pt ninpiaMarkShadowSyncedFromGpu];
                            }
                            [preSyncedPending removeAllObjects];
                            sib_open = false;
                            sib_cnt = 0u;
                            shadowBst.reset();
                        }
                        int brc = ctx.begin_ib_slot(&scb, &sib_va);
                        if (brc != 0) return brc;
                        int lerc = ctx.emit_leading_acquire_if_needed(&scb, GFX11_GCR_CNTL_COMPUTE_ALL);
                        if (lerc != 0) {
                            ctx.abandon_ib_slot(sib_va);
                            return -lerc;
                        }
                        sib_open = true;
                        shadowBst.reset();
                    }
                    int xrc = ninpia_emit_shadow_iosurface_xfer(
                        ctx, &scb, t, /*isUpload=*/true,
                        ninpia_hot_gl2_enabled() ? GFX11_GCR_CNTL_COMPUTE_L1_ONLY : GFX11_GCR_CNTL_COMPUTE_ALL,
                        &shadowBst);
                    if (xrc == 0) {
                        [preSyncedPending addObject:t];
                        sib_cnt++;
                    } else {
                        if (sib_open && sib_cnt > 0u) {
                            if (shadowBst.compute_dirty_l2) {
                                int aerc = pm4_emit_acquire_mem_gfx11(&scb, GFX11_GCR_CNTL_COMPUTE_ALL);
                                if (aerc != 0) {
                                    ctx.abandon_ib_slot(sib_va);
                                    return -aerc;
                                }
                                shadowBst.compute_dirty_l2 = false;
                            }
                            int src = ctx.submit_and_wait(NINPIA_AMDGPU_HW_IP_GFX, sib_va, &scb);
                            if (src != 0) return src;
                            for (NinpiaMTLTexture *pt in preSyncedPending) {
                                [pt ninpiaMarkShadowSyncedFromGpu];
                            }
                            [preSyncedPending removeAllObjects];
                        } else {
                            if (sib_open) ctx.abandon_ib_slot(sib_va);
                            int wrc = ctx.drain_all_slots();
                            if (wrc != 0) return wrc;
                        }
                        sib_open = false;
                        sib_cnt = 0u;
                        [t ninpiaSyncFromIOSurfaceIfNeeded];
                    }
                }
                if (sib_open && sib_cnt > 0u) {
                    if (shadowBst.compute_dirty_l2) {
                        int aerc = pm4_emit_acquire_mem_gfx11(&scb, GFX11_GCR_CNTL_COMPUTE_ALL);
                        if (aerc != 0) {
                            ctx.abandon_ib_slot(sib_va);
                            return -aerc;
                        }
                        shadowBst.compute_dirty_l2 = false;
                    }
                    snprintf(ctx.cur_ib_tag, sizeof(ctx.cur_ib_tag), "shadow_up cnt=%u", sib_cnt);
                    int src = ctx.submit_async(NINPIA_AMDGPU_HW_IP_GFX, sib_va, &scb, nullptr);
                    if (src != 0) return src;
                    for (NinpiaMTLTexture *pt in preSyncedPending) {
                        [pt ninpiaMarkShadowSyncedFromGpu];
                    }
                    [preSyncedPending removeAllObjects];
                } else if (sib_open) {
                    ctx.abandon_ib_slot(sib_va);
                }
            }
        }
    }

    int rc = open_render_ib();
    if (rc != 0) {
        if (outErr) *outErr = @"IB slot allocation failed for render";
        return rc;
    }

    /* 1. Clear each active color target with MTLLoadActionClear. */
    for (uint32_t i = 0u; i < 8u; ++i) {
        NinpiaMTLTexture *rt = batch->_colorTextures[i];
        if (!rt || batch->_loadActions[i] != MTLLoadActionClear) continue;
        if (rs.uav_dirty || rs.tex_aliases_any_dirty(rt) || rs.tex_aliases_any_read(rt)) {
            rc = flush_cb_db_in_ib();
            if (rc != 0) return rc;
        }
        const uint32_t rt_bpe = mrt_bpe[i];
        const uint64_t rt_va = mrt_va[i];
        const uint64_t clear_bytes = mrt_clear_bytes[i];
        const MTLClearColor cc = batch->_clearColors[i];

        if (mrt_is_legacy_2d[i] && rt_bpe == 4u) {
            uint32_t packed = 0u;
            uint32_t clr4[4] = {};
            bool uni32 = false;
            if (ninpia_pack_clear_value(rt->_pixelFormat, cc, rt_bpe, clr4, &uni32, &packed)) {
                /* OK */
            } else {
                packed = ninpia_mtl_pack_clear_32(rt->_pixelFormat, cc);
            }
            const uint32_t rtRootW = static_cast<uint32_t>(rt->_rootWidth ? rt->_rootWidth : rt->_width);
            const uint32_t rtRootH = static_cast<uint32_t>(rt->_rootHeight ? rt->_rootHeight : rt->_height);
            const bool canComputeClear4 =
                !ninpia_compute_clear_disabled() &&
                clear_bytes >= 65536ull &&
                mrt_abs_slice[i] == 0u &&
                rt_w > 0u && rt_h > 0u &&
                rt_w == rtRootW && rt_h == rtRootH &&
                (rt->_swizzleMode != 0u ||
                 ((rt_va & 255ull) == 0ull && (rt->_bytesPerRow & 255u) == 0u &&
                  [rt ninpiaPitchPixels] >= rt_w)) &&
                ninpia_ensure_blit_kernels(_device) &&
                _device->_blitClearPso[2] != nil;

            if (rt->_dccEnabled) {
                /* Emit only bit-universal GFX11 DCC fast-clear codes (0000 = all bits 0,
                 * 1111_UNORM = all bits 1) so raw R32_UINT blitT2B/blitT2T and reinterpreted
                 * texture views can never misdecode channel-dependent clear codes. */
                const bool is8888 =
                    (rt->_pixelFormat == MTLPixelFormatBGRA8Unorm ||
                     rt->_pixelFormat == MTLPixelFormatRGBA8Unorm ||
                     rt->_pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB ||
                     rt->_pixelFormat == MTLPixelFormatRGBA8Unorm_sRGB);
                const bool is1010102 =
                    (rt->_pixelFormat == MTLPixelFormatRGB10A2Unorm ||
                     rt->_pixelFormat == MTLPixelFormatBGR10A2Unorm);
                uint32_t dccCode = GFX11_DCC_UNCOMPRESSED;
                if (packed == 0x00000000u) {
                    dccCode = GFX11_DCC_CLEAR_0000;
                } else if ((is8888 || is1010102) && packed == 0xFFFFFFFFu) {
                    dccCode = GFX11_DCC_CLEAR_1111_UNORM;
                }
                if (dccCode != GFX11_DCC_UNCOMPRESSED) {
                    rc = emit_fast_fill(rt->_dccMetaVA, dccCode,
                                        rt->_dccMetaSize, /*emit_acquire=*/true);
                } else if (canComputeClear4) {
                    /* v71: Clear tiny DCC metadata, then clear 2D surface in parallel
                     * across all 12 RDNA 3 CUs (~45 DW vs 634 serial 32 KiB CP_DMA packets). */
                    rc = emit_fast_fill(rt->_dccMetaVA, GFX11_DCC_UNCOMPRESSED,
                                        rt->_dccMetaSize, /*emit_acquire=*/true);
                    if (rc == 0) {
                        rc = ensure_ib_headroom(160u);
                    }
                    if (rc == 0) {
                        NinpiaBlitComputeParams cp{};
                        cp.width = rt_w;
                        cp.height = rt_h;
                        cp.src_x = packed;
                        rc = ninpia_emit_blit_compute_dispatch(
                            ctx, &cb,
                            static_cast<NinpiaMTLComputePipelineState *>(_device->_blitClearPso[2]),
                            cp, 0u, 0u, rt, rt_va, true, nullptr, 0u, false, GFX11_FMT_R32_UINT,
                            ninpia_hot_gl2_enabled() ? GFX11_GCR_CNTL_HOT_GL2_META : GFX11_GCR_CNTL_COMPUTE_ALL,
                            &rs.blit_state);
                        if (rc == 0 && ninpia_hot_gl2_enabled()) rs.gl2_dirty = true;
                    }
                } else {
                    rc = emit_fast_fill(rt_va, packed, clear_bytes, /*emit_acquire=*/false);
                    if (rc == 0) {
                        rc = emit_fast_fill(rt->_dccMetaVA, GFX11_DCC_UNCOMPRESSED,
                                            rt->_dccMetaSize, /*emit_acquire=*/true);
                    }
                }
            } else if (canComputeClear4) {
                /* v71: Fast 12-CU parallel compute clear for >=64 KiB linear IOSurface & non-DCC RTs,
                 * eliminating 634-packet 32 KiB CP_DMA IB overflows on Retina 2880x1800 surfaces. */
                rc = ensure_ib_headroom(160u);
                if (rc == 0) {
                    NinpiaBlitComputeParams cp{};
                    cp.width = rt_w;
                    cp.height = rt_h;
                    cp.src_x = packed;
                    int crc = ninpia_emit_blit_compute_dispatch(
                        ctx, &cb,
                        static_cast<NinpiaMTLComputePipelineState *>(_device->_blitClearPso[2]),
                        cp, 0u, 0u, rt, rt_va, true, nullptr, 0u, false, GFX11_FMT_R32_UINT,
                        ninpia_hot_gl2_enabled() ? GFX11_GCR_CNTL_HOT_GL2_META : GFX11_GCR_CNTL_COMPUTE_ALL,
                        &rs.blit_state);
                    if (crc == 0 && ninpia_hot_gl2_enabled()) {
                        rs.gl2_dirty = true;
                    } else if (crc != 0) {
                        rc = emit_fast_fill(rt_va, packed, clear_bytes, /*emit_acquire=*/true);
                    }
                }
            } else {
                rc = emit_fast_fill(rt_va, packed, clear_bytes, /*emit_acquire=*/true);
            }
            if (rc != 0) {
                if (outErr) *outErr = @"render target clear failed";
                return rc;
            }
            rs.ever_cleared_in_ib = true;
        } else if (mrt_is_legacy_2d[i] && rt->_pixelFormat == MTLPixelFormatRGBA16Float) {
            const uint16_t px16[4] = {
                float_to_f16(static_cast<float>(cc.red)),
                float_to_f16(static_cast<float>(cc.green)),
                float_to_f16(static_cast<float>(cc.blue)),
                float_to_f16(static_cast<float>(cc.alpha)),
            };
            const uint32_t lo32 =
                static_cast<uint32_t>(px16[0]) | (static_cast<uint32_t>(px16[1]) << 16);
            const uint32_t hi32 =
                static_cast<uint32_t>(px16[2]) | (static_cast<uint32_t>(px16[3]) << 16);
            if (lo32 == hi32) {
                if (rt->_dccEnabled && lo32 == 0u) {
                    rc = emit_fast_fill(rt->_dccMetaVA, GFX11_DCC_CLEAR_0000,
                                        rt->_dccMetaSize, /*emit_acquire=*/true);
                } else {
                    rc = emit_fast_fill(rt_va, lo32, clear_bytes,
                                        /*emit_acquire=*/!rt->_dccEnabled);
                    if (rc == 0 && rt->_dccEnabled) {
                        rc = emit_fast_fill(rt->_dccMetaVA, GFX11_DCC_UNCOMPRESSED,
                                            rt->_dccMetaSize, /*emit_acquire=*/true);
                    }
                }
                if (rc != 0) return rc;
                rs.ever_cleared_in_ib = true;
            } else if (rt->_swizzleMode != 0u) {
                if (rt->_dccEnabled) {
                    rc = ensure_dma_fill_headroom(rt->_dccMetaSize);
                    if (rc != 0) return rc;
                    rc = ctx.dma_fill_chunked(&cb, &ib_va, NINPIA_AMDGPU_HW_IP_GFX,
                                              rt->_dccMetaVA, GFX11_DCC_UNCOMPRESSED,
                                              rt->_dccMetaSize);
                    sync_ib_gen_after_dma();
                    if (rc != 0) return rc;
                    int erc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
                    if (erc != 0) return -erc;
                }
                gfx11_color_format_t rawFmt = GFX11_FMT_RG32_UINT;
                const int bidx = ninpia_bpe_to_blit_idx(rt_bpe, &rawFmt);
                if (bidx < 0 || !ninpia_ensure_blit_kernels(_device) || !_device->_blitClearPso[bidx]) {
                    if (outErr) *outErr = @"tiled RGBA16Float clear kernel unavailable";
                    return ENOTSUP;
                }
                rc = ensure_ib_headroom(160u);
                if (rc != 0) return rc;
                NinpiaBlitComputeParams cp{};
                cp.width = rt_w;
                cp.height = rt_h;
                cp.src_x = lo32;
                cp.src_y = hi32;
                rc = ninpia_emit_blit_compute_dispatch(
                    ctx, &cb,
                    static_cast<NinpiaMTLComputePipelineState *>(_device->_blitClearPso[bidx]),
                    cp, 0u, 0u, rt, rt_va, true, nullptr, 0u, false, rawFmt,
                    ninpia_hot_gl2_enabled() ? GFX11_GCR_CNTL_HOT_GL2_META : GFX11_GCR_CNTL_COMPUTE_ALL,
                    &rs.blit_state);
                if (rc != 0) {
                    if (outErr) *outErr = @"tiled RGBA16Float compute clear failed";
                    return rc;
                }
                if (ninpia_hot_gl2_enabled()) rs.gl2_dirty = true;
                rs.ever_cleared_in_ib = true;
            } else {
                rc = close_render_ib(/*sync=*/true);
                if (rc != 0) return rc;
                bool surfLocked = false;
                if (rt->_iosurface) {
                    if (IOSurfaceLock(rt->_iosurface, 0, nullptr) == kIOReturnSuccess) {
                        surfLocked = true;
                    } else {
                        if (outErr) *outErr = @"RGBA16Float clear failed to lock IOSurface";
                        return EIO;
                    }
                }
                void *cpu = [rt ninpiaCpuPtr];
                if (cpu) {
                    const uint64_t px64 =
                        static_cast<uint64_t>(lo32) | (static_cast<uint64_t>(hi32) << 32);
                    uint8_t *dst_base = static_cast<uint8_t *>(cpu) + mrt_slice_off[i];
                    for (uint32_t y = 0u; y < rt_h; ++y) {
                        uint64_t *row64 = reinterpret_cast<uint64_t *>(
                            dst_base + static_cast<size_t>(y) * rt->_bytesPerRow);
                        for (uint32_t x = 0u; x < rt_w; ++x) {
                            row64[x] = px64;
                        }
                    }
                    if (surfLocked) {
                        IOSurfaceUnlock(rt->_iosurface, 0, nullptr);
                        surfLocked = false;
                    }
                    __asm__ __volatile__("sfence" ::: "memory");
                    rc = open_render_ib();
                    if (rc != 0) return rc;
                    rs.ever_cleared_in_ib = true;
                } else {
                    if (surfLocked) {
                        IOSurfaceUnlock(rt->_iosurface, 0, nullptr);
                        surfLocked = false;
                    }
                    if (outErr) *outErr = @"RGBA16Float non-uniform clear requires CPU-mappable texture";
                    return ENOTSUP;
                }
            }
        } else {
            /* Extended clear path: MSAA, mip>0, slice>0, non-2D dims, or arbitrary MRT format. */
            uint32_t clr4[4] = {};
            uint32_t fill32 = 0u;
            bool uni32 = false;
            if (!ninpia_pack_clear_value(rt->_pixelFormat, cc, rt_bpe, clr4, &uni32, &fill32)) {
                if (outErr) *outErr = @"unsupported clear pixel format";
                return ENOTSUP;
            }
            const uint32_t clearSlices =
                (ct[i].slice_max >= ct[i].slice_start)
                    ? (ct[i].slice_max - ct[i].slice_start + 1u)
                    : 1u;
            const bool isFullSingleMipSlice = (pass_samples > 1u) ||
                                              (rt->_rootMipmapLevelCount <= 1u &&
                                               rt->_swizzleMode == 0u);
            bool handledDccFastClear = false;
            if (rt->_dccEnabled && pass_samples == 1u &&
                rt->_rootMipmapLevelCount <= 1u && clearSlices == 1u) {
                uint32_t dccCode = GFX11_DCC_UNCOMPRESSED;
                if (uni32 && fill32 == 0u) {
                    dccCode = GFX11_DCC_CLEAR_0000;
                } else if (rt->_pixelFormat == MTLPixelFormatRGBA16Unorm &&
                           clr4[0] == 0xFFFFFFFFu && clr4[1] == 0xFFFFFFFFu) {
                    dccCode = GFX11_DCC_CLEAR_1111_UNORM;
                }
                if (dccCode != GFX11_DCC_UNCOMPRESSED) {
                    rc = emit_fast_fill(rt->_dccMetaVA, dccCode,
                                        rt->_dccMetaSize, /*emit_acquire=*/true);
                    if (rc != 0) {
                        if (outErr) *outErr = @"extended DCC fast clear failed";
                        return rc;
                    }
                    rs.ever_cleared_in_ib = true;
                    handledDccFastClear = true;
                }
            }
            if (handledDccFastClear) {
                /* Already fast-cleared via DCC metadata. */
            } else if (uni32 && isFullSingleMipSlice) {
                const uint64_t fillBytes = (clear_bytes + 3ull) & ~3ull;
                for (uint32_t sl = 0u; sl < clearSlices; ++sl) {
                    uint64_t fillVa = rt_va;
                    if (rt->_swizzleMode != 0u) {
                        fillVa = ninpia_va_canonical(rt_va + mrt_slice_off[i] +
                                                  static_cast<uint64_t>(sl) * static_cast<uint64_t>(rt->_sliceBytes));
                    } else if (sl > 0u) {
                        fillVa = ninpia_va_canonical(rt_va +
                                                  static_cast<uint64_t>(sl) * static_cast<uint64_t>(rt->_sliceBytes));
                    }
                    rc = emit_fast_fill(fillVa, fill32, fillBytes,
                                        /*emit_acquire=*/(!rt->_dccEnabled && (sl + 1u == clearSlices)));
                    if (rc != 0) {
                        if (outErr) *outErr = @"extended render target clear failed";
                        return rc;
                    }
                }
                if (rt->_dccEnabled) {
                    rc = emit_fast_fill(rt->_dccMetaVA, GFX11_DCC_UNCOMPRESSED,
                                        rt->_dccMetaSize, /*emit_acquire=*/true);
                    if (rc != 0) return rc;
                }
                rs.ever_cleared_in_ib = true;
            } else if (pass_samples == 1u && rt->_swizzleMode != 0u) {
                if (rt->_dccEnabled) {
                    rc = emit_fast_fill(rt->_dccMetaVA, GFX11_DCC_UNCOMPRESSED,
                                        rt->_dccMetaSize, /*emit_acquire=*/true);
                    if (rc != 0) return rc;
                }
                gfx11_color_format_t rawFmt = GFX11_FMT_R32_UINT;
                if (ninpia_bpe_to_blit_idx(rt_bpe, &rawFmt) < 0 || !ninpia_ensure_ext_blit_kernels(_device)) {
                    if (outErr) *outErr = @"extended tiled clear kernel unavailable";
                    return ENOTSUP;
                }
                rc = ensure_ib_headroom(160u);
                if (rc != 0) return rc;
                NinpiaBlitExtParams ep{};
                ep.w = rt_w;
                ep.h = rt_h;
                ep.d = clearSlices;
                ep.c0 = clr4[0];
                ep.c1 = clr4[1];
                ep.c2 = clr4[2];
                ep.c3 = clr4[3];
                gfx11_image2d_desc_t tdesc{};
                NinpiaMTLComputePipelineState *clrPso = nil;
                uint32_t tgX = 8u, tgY = 8u, tgZ = 1u;
                uint32_t gridX = (rt_w + 7u) / 8u, gridY = (rt_h + 7u) / 8u, gridZ = clearSlices;
                if (rt->_textureType == MTLTextureType3D) {
                    ep.dz = mrt_abs_slice[i];
                    ninpia_fill_ext_tex_desc(&tdesc, rt, GFX11_IMG_DIM_3D, rawFmt,
                                          mrt_abs_lvl[i], 0u, 1u, true);
                    clrPso = static_cast<NinpiaMTLComputePipelineState *>(_device->_blitClear3DPso);
                } else if (rt->_textureType == MTLTextureType1D) {
                    ep.d = 1u;
                    gridZ = 1u;
                    ninpia_fill_ext_tex_desc(&tdesc, rt, GFX11_IMG_DIM_1D, rawFmt,
                                          mrt_abs_lvl[i], 0u, 1u, true);
                    clrPso = static_cast<NinpiaMTLComputePipelineState *>(_device->_blitClear1DPso);
                    tgX = 64u; tgY = 1u; tgZ = 1u;
                    gridX = (rt_w + 63u) / 64u; gridY = 1u; gridZ = 1u;
                } else if (rt->_textureType == MTLTextureType1DArray) {
                    ninpia_fill_ext_tex_desc(&tdesc, rt, GFX11_IMG_DIM_1D_ARRAY, rawFmt,
                                          mrt_abs_lvl[i], mrt_abs_slice[i], clearSlices, true);
                    clrPso = static_cast<NinpiaMTLComputePipelineState *>(
                        ninpia_get_ext_aux_pso(_device, @"clear_1da_u"));
                    tgX = 64u; tgY = 1u; tgZ = 1u;
                    gridX = (rt_w + 63u) / 64u; gridY = clearSlices; gridZ = 1u;
                } else {
                    ninpia_fill_ext_tex_desc(&tdesc, rt, GFX11_IMG_DIM_2D_ARRAY, rawFmt,
                                          mrt_abs_lvl[i], mrt_abs_slice[i], clearSlices, true);
                    clrPso = static_cast<NinpiaMTLComputePipelineState *>(_device->_blitClear2DAPso);
                }
                if (!clrPso) {
                    if (outErr) *outErr = @"extended tiled clear PSO missing";
                    return ENOTSUP;
                }
                rc = ninpia_emit_blit_compute_dispatch_ex(
                    ctx, &cb, clrPso, ep, tgX, tgY, tgZ, gridX, gridY, gridZ,
                    0u, 0u, &tdesc, nullptr,
                    ninpia_hot_gl2_enabled() ? GFX11_GCR_CNTL_HOT_GL2_META : GFX11_GCR_CNTL_COMPUTE_ALL,
                    &rs.blit_state);
                if (rc != 0) {
                    if (outErr) *outErr = @"extended tiled compute clear failed";
                    return rc;
                }
                if (ninpia_hot_gl2_enabled()) rs.gl2_dirty = true;
                rs.ever_cleared_in_ib = true;
            } else if (pass_samples > 1u) {
                /* Non-uniform 64/128-bit MSAA clear: DMA fill with word0 as best-effort if 0/uniform
                 * failed — reject cleanly so no corrupt colors escape. */
                if (outErr) *outErr = @"non-uniform >32bpc MSAA clear unsupported";
                return ENOTSUP;
            } else {
                /* Linear non-uniform clear via CPU. */
                rc = close_render_ib(/*sync=*/true);
                if (rc != 0) return rc;
                void *cpu = [rt ninpiaCpuPtr];
                if (!cpu) {
                    if (outErr) *outErr = @"non-uniform linear clear requires CPU-mappable texture";
                    return ENOTSUP;
                }
                const uint32_t pitchBytes = mrt_pitch_px[i] * rt_bpe;
                for (uint32_t sl = 0u; sl < clearSlices; ++sl) {
                    uint8_t *dstBase = static_cast<uint8_t *>(cpu) + mrt_slice_off[i] +
                                       static_cast<size_t>(sl) * static_cast<size_t>(rt->_sliceBytes);
                    for (uint32_t y = 0u; y < rt_h; ++y) {
                        uint8_t *row = dstBase + static_cast<size_t>(y) * pitchBytes;
                        for (uint32_t x = 0u; x < rt_w; ++x) {
                            memcpy(row + static_cast<size_t>(x) * rt_bpe, clr4, rt_bpe);
                        }
                    }
                }
                __asm__ __volatile__("sfence" ::: "memory");
                rc = open_render_ib();
                if (rc != 0) return rc;
                rs.ever_cleared_in_ib = true;
            }
        }
    }

    /* 1b. Clear depth/stencil planes (fast HTILE metadata clear when eligible,
     *     whole-BO DMA for single-mip/single-slice DS, or compute clear_2da_u on
     *     exact mip+slice(s) for multi-mip/2DArray/Cube DS). */
    if (do_clear_depth) {
        if (rs.uav_dirty || rs.tex_aliases_any_dirty(dTex) || rs.tex_aliases_any_read(dTex)) {
            rc = flush_cb_db_in_ib();
            if (rc != 0) return rc;
        }
        NinpiaMTLTexture *dRoot = [dTex ninpiaSyncRoot];
        if (dt.htile_enabled) {
            const bool stencilFollowsFast =
                do_clear_stencil &&
                sTex && sTex->_sGpuVA != 0ull && sTex->_sGpuVA != dTex->_zGpuVA &&
                sTex->_rootMipmapLevelCount <= 1u && [sTex ninpiaRootTotalSlices] <= 1u;
            const uint32_t htileClearDw = ninpia_htile_clear_dword(batch->_clearDepth);
            rc = emit_fast_fill(dTex->_htileVA, htileClearDw, dTex->_htileSize,
                                /*emit_acquire=*/!stencilFollowsFast);
            if (rc != 0) {
                if (outErr) *outErr = @"HTILE depth fast clear failed";
                return rc;
            }
            dRoot->_lastClearDepth = static_cast<float>(batch->_clearDepth);
            dRoot->_htileInitialized = YES;
            rs.ever_cleared_in_ib = true;
        } else {
            uint32_t zFill = 0u;
            uint32_t zElem = 0u;
            gfx11_color_format_t zRawFmt = GFX11_FMT_R32_UINT;
            if (dTex->_dsLayout.z_format == GFX11_DB_Z_32_FLOAT) {
                zFill = fui(static_cast<float>(batch->_clearDepth));
                zElem = zFill;
                zRawFmt = GFX11_FMT_R32_UINT;
            } else {
                double clamped = !(batch->_clearDepth > 0.0) ? 0.0 :
                                 (batch->_clearDepth > 1.0 ? 1.0 : batch->_clearDepth);
                const uint32_t d16 = static_cast<uint32_t>(clamped * 65535.0 + 0.5) & 0xFFFFu;
                zFill = (d16 << 16) | d16;
                zElem = d16;
                zRawFmt = GFX11_FMT_R16_UINT;
            }
            if (dTex->_rootMipmapLevelCount > 1u || [dTex ninpiaRootTotalSlices] > 1u) {
                if (pass_samples > 1u || !ninpia_ensure_ext_blit_kernels(_device) || !_device->_blitClear2DAPso) {
                    if (outErr) *outErr = @"partial clear on multi-mip/multi-slice depth texture unavailable";
                    return ENOTSUP;
                }
                rc = ensure_ib_headroom(160u);
                if (rc != 0) return rc;
                const uint32_t clearSlices = (dt.slice_max >= dt.slice_start)
                                                 ? (dt.slice_max - dt.slice_start + 1u)
                                                 : 1u;
                gfx11_image2d_desc_t zdesc{};
                if (!ninpia_fill_ds_plane_desc(&zdesc, dTex, /*isStencilPlane=*/false, zRawFmt,
                                            dt.mip_level, dt.slice_start, clearSlices, /*isWrite=*/true)) {
                    return EINVAL;
                }
                NinpiaBlitExtParams ep{};
                ep.w = rt_w;
                ep.h = rt_h;
                ep.d = clearSlices;
                ep.c0 = zElem;
                rc = ninpia_emit_blit_compute_dispatch_ex(
                    ctx, &cb,
                    static_cast<NinpiaMTLComputePipelineState *>(_device->_blitClear2DAPso),
                    ep, 8u, 8u, 1u, (rt_w + 7u) / 8u, (rt_h + 7u) / 8u, clearSlices,
                    0u, 0u, &zdesc, nullptr,
                    ninpia_hot_gl2_enabled() ? GFX11_GCR_CNTL_HOT_GL2_META : GFX11_GCR_CNTL_COMPUTE_ALL,
                    &rs.blit_state);
                if (rc != 0) {
                    if (outErr) *outErr = @"multi-slice depth plane compute clear failed";
                    return rc;
                }
                if (ninpia_hot_gl2_enabled()) rs.gl2_dirty = true;
                rs.ever_cleared_in_ib = true;
            } else {
                const bool stencilFollowsFast =
                    do_clear_stencil &&
                    sTex && sTex->_sGpuVA != 0ull && sTex->_sGpuVA != dTex->_zGpuVA &&
                    sTex->_rootMipmapLevelCount <= 1u && [sTex ninpiaRootTotalSlices] <= 1u;
                rc = emit_fast_fill(dTex->_zGpuVA, zFill, dTex->_dsLayout.z_size,
                                    /*emit_acquire=*/!stencilFollowsFast);
                if (rc != 0) {
                    if (outErr) *outErr = @"depth plane clear failed";
                    return rc;
                }
                rs.ever_cleared_in_ib = true;
            }
        }
    } else if (dt.htile_enabled && !drawsVec->empty()) {
        NinpiaMTLTexture *dRoot = [dTex ninpiaSyncRoot];
        if (!dRoot->_htileInitialized) {
            if (rs.uav_dirty || rs.tex_aliases_any_dirty(dTex) || rs.tex_aliases_any_read(dTex)) {
                rc = flush_cb_db_in_ib();
                if (rc != 0) return rc;
            }
            const bool stencilFollowsFast =
                do_clear_stencil &&
                sTex && sTex->_sGpuVA != 0ull && sTex->_sGpuVA != dTex->_zGpuVA &&
                sTex->_rootMipmapLevelCount <= 1u && [sTex ninpiaRootTotalSlices] <= 1u;
            rc = emit_fast_fill(dTex->_htileVA, NINPIA_HTILE_Z_UNCOMPRESSED, dTex->_htileSize,
                                /*emit_acquire=*/!stencilFollowsFast);
            if (rc != 0) {
                if (outErr) *outErr = @"HTILE depth initial uncompressed fill failed";
                return rc;
            }
            dRoot->_htileInitialized = YES;
            rs.ever_cleared_in_ib = true;
        }
    }
    if (do_clear_stencil) {
        if (rs.uav_dirty || rs.tex_aliases_any_dirty(sTex) || rs.tex_aliases_any_read(sTex)) {
            rc = flush_cb_db_in_ib();
            if (rc != 0) return rc;
        }
        const uint32_t sElem = batch->_clearStencil & 0xFFu;
        const uint32_t sFill = sElem * 0x01010101u;
        if (sTex->_rootMipmapLevelCount > 1u || [sTex ninpiaRootTotalSlices] > 1u) {
            if (pass_samples > 1u || !ninpia_ensure_ext_blit_kernels(_device) || !_device->_blitClear2DAPso) {
                if (outErr) *outErr = @"partial clear on multi-mip/multi-slice stencil texture unavailable";
                return ENOTSUP;
            }
            rc = ensure_ib_headroom(160u);
            if (rc != 0) return rc;
            const uint32_t clearSlices = (dt.slice_max >= dt.slice_start)
                                             ? (dt.slice_max - dt.slice_start + 1u)
                                             : 1u;
            gfx11_image2d_desc_t sdesc{};
            if (!ninpia_fill_ds_plane_desc(&sdesc, sTex, /*isStencilPlane=*/true, GFX11_FMT_R8_UINT,
                                        dt.mip_level, dt.slice_start, clearSlices, /*isWrite=*/true)) {
                return EINVAL;
            }
            NinpiaBlitExtParams ep{};
            ep.w = rt_w;
            ep.h = rt_h;
            ep.d = clearSlices;
            ep.c0 = sElem;
            rc = ninpia_emit_blit_compute_dispatch_ex(
                ctx, &cb,
                static_cast<NinpiaMTLComputePipelineState *>(_device->_blitClear2DAPso),
                ep, 8u, 8u, 1u, (rt_w + 7u) / 8u, (rt_h + 7u) / 8u, clearSlices,
                0u, 0u, &sdesc, nullptr,
                ninpia_hot_gl2_enabled() ? GFX11_GCR_CNTL_HOT_GL2_META : GFX11_GCR_CNTL_COMPUTE_ALL,
                &rs.blit_state);
            if (rc != 0) {
                if (outErr) *outErr = @"multi-slice stencil plane compute clear failed";
                return rc;
            }
            if (ninpia_hot_gl2_enabled()) rs.gl2_dirty = true;
            rs.ever_cleared_in_ib = true;
        } else {
            rc = emit_fast_fill(sTex->_sGpuVA, sFill, sTex->_dsLayout.s_size,
                                /*emit_acquire=*/true);
            if (rc != 0) {
                if (outErr) *outErr = @"stencil plane clear failed";
                return rc;
            }
            rs.ever_cleared_in_ib = true;
        }
    }

    const uint32_t numMrts = max_mrt_count ? max_mrt_count : 1u;

    /* M13C: Incremental pass setup — emits preamble + attr_ring (with EOP wait) ONCE per IB,
     * and diffs viewport/scissor, MSAA, MRT0..7, and depth target across coalesced passes. */
    auto emit_pass_setup = [&](pm4_cmdbuf_t *cmdb) -> int {
        int erc = 0;
        if (!rs.preamble_emitted) {
            erc = pm4_emit_gfx11_preamble(cmdb);
            if (erc == 0) {
                const uint64_t bcVa = self->_device->_borderColorBaseVa.load(std::memory_order_acquire);
                if (bcVa != 0ull) {
                    erc = pm4_emit_gfx11_border_color_base(cmdb, bcVa);
                }
            }
            if (erc == 0) {
                erc = ctx.emit_gfx_attr_ring(cmdb, _device->_attrRingBo->gpu_va, kNinpiaAttrRingSize);
            }
            if (erc != 0) return erc;
            rs.preamble_emitted = true;
            /* pm4_emit_gfx11_preamble initializes VGT_MULTI_PRIM_IB_RESET_INDX = 0xFFFFFFFF. */
            cur_reset_indx = 0xFFFFFFFFu;
            cur_prim_type = 0u;
            cur_index_type = 0xFFu;
            cur_num_instances = 0u;
        }
        if (!rs.has_fb_dims || rs.cur_rt_w != rt_w || rs.cur_rt_h != rt_h) {
            erc = pm4_emit_gfx11_viewport_scissor(cmdb, rt_w, rt_h, /*flip_y=*/true);
            if (erc != 0) return erc;
            rs.cur_rt_w = rt_w;
            rs.cur_rt_h = rt_h;
            rs.has_fb_dims = true;
            has_cur_vp = false;
            has_cur_sc = false;
        }
        ninpia_custom_msaa_t pass_custom_msaa{};
        bool pass_has_custom_msaa = false;
        if (batch->_customSamplePosCount == pass_samples &&
            ninpia_msaa_valid_sample_count(pass_samples)) {
            float xy[NINPIA_MSAA_MAX_SAMPLES * 2u] = {};
            for (uint32_t si = 0u; si < pass_samples; ++si) {
                xy[si * 2u + 0u] = batch->_customSamplePos[si].x;
                xy[si * 2u + 1u] = batch->_customSamplePos[si].y;
            }
            pass_has_custom_msaa = ninpia_msaa_build_custom_state(
                pass_samples, xy, pass_samples, &pass_custom_msaa);
        }
        const ninpia_custom_msaa_t *pass_custom_ptr = pass_has_custom_msaa ? &pass_custom_msaa : nullptr;
        const bool msaa_changed =
            !rs.has_msaa ||
            rs.cur_samples != pass_samples ||
            rs.has_custom_msaa != pass_has_custom_msaa ||
            (pass_has_custom_msaa && !ninpia_msaa_custom_equal(&rs.cur_custom_msaa, &pass_custom_msaa));
        if (msaa_changed) {
            erc = pm4_emit_gfx11_msaa_state_ex(cmdb, pass_samples, pass_custom_ptr);
            if (erc != 0) return erc;
            rs.cur_samples = pass_samples;
            rs.has_msaa = true;
            rs.has_custom_msaa = pass_has_custom_msaa;
            if (pass_has_custom_msaa) {
                rs.cur_custom_msaa = pass_custom_msaa;
            } else {
                memset(&rs.cur_custom_msaa, 0, sizeof(rs.cur_custom_msaa));
            }
            cur_pso = nil;
            cur_vs_va = 0ull;
            has_cur_ps_state = false; /* msaa_state writes PA_SC_AA_CONFIG */
        }
        uint8_t new_cb_mask = 0u;
        for (uint32_t i = 0u; i < 8u; ++i) {
            if (batch->_colorTextures[i]) {
                new_cb_mask |= static_cast<uint8_t>(1u << i);
            }
        }
        bool cb_attachments_changed = !rs.has_cb_slots ||
                                      (new_cb_mask != rs.cur_cb_valid_mask) ||
                                      (numMrts != rs.cur_num_mrts);
        bool cb_layout_or_fmt_changed = cb_attachments_changed;
        for (uint32_t i = 0u; erc == 0 && i < 8u; ++i) {
            NinpiaMTLTexture *mrt = batch->_colorTextures[i];
            const bool was_active = rs.has_cb_slots && (((rs.cur_cb_valid_mask >> i) & 1u) != 0u);
            if (mrt) {
                if (!was_active || memcmp(&rs.cur_ct[i], &ct[i], sizeof(ct[i])) != 0) {
                    erc = pm4_emit_gfx11_color_target_mrt(cmdb, i, &ct[i]);
                    if (erc != 0) return erc;
                    if (!was_active || rs.cur_ct[i].format != ct[i].format ||
                        rs.cur_cb_pixfmt[i] != mrt->_pixelFormat) {
                        cb_layout_or_fmt_changed = true;
                    }
                    cb_attachments_changed = true;
                    rs.cur_ct[i] = ct[i];
                    rs.cur_cb_pixfmt[i] = mrt->_pixelFormat;
                }
                rs.cur_cb_mip[i] = ct[i].mip_level;
                rs.cur_cb_dcc[i] = ct[i].dcc_enabled;
            } else {
                if (!rs.has_cb_slots || was_active) {
                    erc = pm4_emit_set_context_reg_1(cmdb, GFX11_REG_CB_COLOR_INFO(i), 0u);
                    if (erc != 0) return erc;
                    memset(&rs.cur_ct[i], 0, sizeof(rs.cur_ct[i]));
                    rs.cur_cb_pixfmt[i] = MTLPixelFormatInvalid;
                    cb_attachments_changed = true;
                    cb_layout_or_fmt_changed = true;
                }
                rs.cur_cb_mip[i] = 0u;
                rs.cur_cb_dcc[i] = false;
            }
        }
        rs.cur_cb_valid_mask = new_cb_mask;
        rs.cur_num_mrts = numMrts;
        rs.has_cb_slots = true;
        if (cb_layout_or_fmt_changed) {
            cur_blend_pso = nil;
            cur_pso = nil;
            cur_vs_va = 0ull;
        }
        if (cb_attachments_changed && prev_ps_fb_mask != 0u) {
            has_prev_ps_rtbl = false;
        }
        if (!rs.has_dt || memcmp(&rs.cur_dt, &dt, sizeof(dt)) != 0) {
            if (!rs.has_dt || rs.cur_dt.z_format != dt.z_format) {
                has_cur_depth_bias = false;
            }
            if (!rs.has_dt ||
                (rs.cur_dt.z_format != 0u) != (dt.z_format != 0u) ||
                (rs.cur_dt.s_format != 0u) != (dt.s_format != 0u)) {
                cur_dss_obj = nil;
            }
            if (rs.has_dt && rs.cur_dt.htile_enabled && !dt.htile_enabled) {
                erc = pm4_emit_set_context_reg_1(cmdb, GFX11_REG_DB_RENDER_OVERRIDE2, 0u);
                if (erc != 0) return erc;
            }
            erc = pm4_emit_gfx11_depth_target(cmdb, &dt);
            if (erc != 0) return erc;
            rs.cur_dt = dt;
            rs.has_dt = true;
        }
        rs.cur_ds_mip = (dTex || sTex) ? dt.mip_level : 0u;
        return 0;
    };

    if (!drawsVec->empty()) {
        /* M13C: Demand-driven cross-pass CB/DB hazard detection (RAW, WAW, and WAR).
         * Flushes CB/DB ONLY when this pass reads/aliases a target dirtied by an earlier
         * coalesced pass, overwrites a texture read by an earlier in-flight pass (WAR),
         * hits a GFX11 DCC/DS mip change, or follows a UAV-writing shader. */
        if (rs.uav_dirty || rs.dirty_rt_overflow || rs.dirty_rt_count > 0u ||
            rs.read_res_overflow || rs.read_res_count > 0u) {
            bool need_cb_db_flush = (rs.uav_dirty || rs.dirty_rt_overflow);
            for (uint32_t i = 0u; !need_cb_db_flush && i < 8u; ++i) {
                NinpiaMTLTexture *mrt = batch->_colorTextures[i];
                if (!mrt) continue;
                if (rs.tex_aliases_any_read(mrt)) {
                    need_cb_db_flush = true;
                    break;
                }
                if (rs.has_cb_slots && rs.dirty_rt_count > 0u &&
                    (ct[i].dcc_enabled || rs.cur_cb_dcc[i]) &&
                    rs.cur_cb_mip[i] != ct[i].mip_level) {
                    need_cb_db_flush = true;
                    break;
                }
                if (rs.attachment_conflicts_dirty(mrt, static_cast<uint8_t>(i),
                                                  static_cast<uint8_t>(ct[i].mip_level),
                                                  static_cast<uint16_t>(ct[i].slice_start),
                                                  static_cast<uint16_t>(ct[i].slice_max),
                                                  /*isDepth=*/false)) {
                    need_cb_db_flush = true;
                    break;
                }
            }
            if (!need_cb_db_flush && (dTex || sTex)) {
                if ((dTex && rs.tex_aliases_any_read(dTex)) ||
                    (sTex && rs.tex_aliases_any_read(sTex))) {
                    need_cb_db_flush = true;
                } else if (rs.has_dt && rs.dirty_rt_count > 0u && rs.cur_ds_mip != dt.mip_level) {
                    need_cb_db_flush = true;
                } else {
                    if (dTex && rs.attachment_conflicts_dirty(dTex, 8u,
                                                              static_cast<uint8_t>(dt.mip_level),
                                                              static_cast<uint16_t>(dt.slice_start),
                                                              static_cast<uint16_t>(dt.slice_max),
                                                              /*isDepth=*/true)) {
                        need_cb_db_flush = true;
                    }
                    if (!need_cb_db_flush && sTex && sTex != dTex &&
                        rs.attachment_conflicts_dirty(sTex, 9u,
                                                      static_cast<uint8_t>(dt.mip_level),
                                                      static_cast<uint16_t>(dt.slice_start),
                                                      static_cast<uint16_t>(dt.slice_max),
                                                      /*isDepth=*/true)) {
                        need_cb_db_flush = true;
                    }
                }
            }
            if (!need_cb_db_flush && rs.dirty_rt_count > 0u) {
                auto snap_aliases_dirty = [&](const NinpiaStageSnapshot *s) -> bool {
                    if (!s) return false;
                    if (ninpia_texmask128_any(s->texMask)) {
                        const NinpiaTexEntry *td = s->texData();
                        const uint32_t nt = s->numTexs();
                        for (uint32_t k = 0u; k < nt; ++k) {
                            if (rs.tex_aliases_any_dirty(td[k].tex)) return true;
                        }
                    }
                    if (s->bufMask != 0u) {
                        const NinpiaBufEntry *bd = s->bufData();
                        const uint32_t nb = s->numBufs();
                        for (uint32_t k = 0u; k < nb; ++k) {
                            if (bd[k].kind == NinpiaBufKindBuffer) {
                                if (rs.buf_aliases_any_dirty(bd[k].buffer())) return true;
                            } else if (bd[k].kind == NinpiaBufKindRawVa) {
                                if (rs.raw_va_aliases_any_dirty(bd[k].rawGpuVA(), bd[k].rawGpuSize())) return true;
                            }
                        }
                    }
                    return false;
                };
                for (const NinpiaRenderDrawRec &d : *drawsVec) {
                    if (d.barrierBeforeDraw ||
                        (d.pso && (d.pso->_ps.uses_fb_fetch || d.pso->_ps.fb_fetch_mask != 0u))) {
                        need_cb_db_flush = true;
                        break;
                    }
                    if (snap_aliases_dirty(d.fsState.get()) ||
                        snap_aliases_dirty(d.vsState.get()) ||
                        snap_aliases_dirty(d.meshState.get()) ||
                        (d.indexBuffer && rs.buf_aliases_any_dirty(d.indexBuffer)) ||
                        (d.rawIndexBufVA != 0ull && rs.raw_va_aliases_any_dirty(d.rawIndexBufVA, 4096ull)) ||
                        (d.indirectBuffer && rs.buf_aliases_any_dirty(d.indirectBuffer))) {
                        need_cb_db_flush = true;
                        break;
                    }
                }
            }
            if (!need_cb_db_flush && batch->_usedResources.count > 0u) {
                for (id res in batch->_usedResources) {
                    if ([res isKindOfClass:[NinpiaMTLTexture class]]) {
                        if (rs.tex_aliases_any_dirty(static_cast<NinpiaMTLTexture *>(res))) {
                            need_cb_db_flush = true;
                            break;
                        }
                    } else if ([res isKindOfClass:[NinpiaMTLBuffer class]]) {
                        if (rs.buf_aliases_any_dirty(static_cast<NinpiaMTLBuffer *>(res))) {
                            need_cb_db_flush = true;
                            break;
                        }
                    } else if ([res isKindOfClass:[NinpiaMTLHeap class]]) {
                        need_cb_db_flush = true;
                        break;
                    }
                }
            }
            if (need_cb_db_flush) {
                rc = flush_cb_db_in_ib();
                if (rc != 0) return rc;
            }
        }

        /* Reserve room for pass setup + first draw + flush; roll cleanly to a new IB if needed. */
        const uint32_t setupNeedDw = rs.preamble_emitted ? 720u : 1040u;
        if (cb.cap_dw - cb.len_dw < setupNeedDw || rs.ib_draw_count >= 4096u) {
            rc = close_render_ib(/*sync=*/false);
            if (rc != 0) return rc;
            rc = open_render_ib();
            if (rc != 0) return rc;
        }
        /* Tag IB with first pass's metadata for blackbox hang diagnostics.
         * v61: in normal production (dump_ib_on_hang <= 1 && diag < 2), record O(1) POD fields
         * with ZERO draw-loop / UTF8String / snprintf overhead; format lazily only on GPU hang. */
        if (!rs.first_pass_meta.valid && rs.first_pass_tag[0] == '\0') {
            const uint32_t rt0Fmt = batch->_colorTextures[0]
                                        ? static_cast<uint32_t>(batch->_colorTextures[0]->_pixelFormat)
                                        : 0u;
            const uint8_t rt0Ios = (batch->_colorTextures[0] && batch->_colorTextures[0]->_iosurface) ? 1u : 0u;
            if (ninpia_debug_cfg().dump_ib_on_hang >= 2 || ninpia_diag_level() >= 2) {
                uint32_t primMask = 0u;
                bool hasIdxDraw = false;
                bool hasIndDraw = false;
                uint32_t firstIdxCnt = 0u, firstIdxType = 0u, firstVtxCnt = 0u, firstInst = 0u;
                uint32_t psoCount = 0u;
                const char *vsName = "-";
                const char *psName = "-";
                NinpiaMTLRenderPipelineState *lastSeenPso = nil;
                uint32_t blendOn = 0u;
                for (const NinpiaRenderDrawRec &d : *drawsVec) {
                    if (d.pso && d.pso != lastSeenPso) {
                        if (psoCount == 0u) {
                            if (d.pso->_vsFn && d.pso->_vsFn->_name.length > 0) {
                                vsName = [d.pso->_vsFn->_name UTF8String];
                            }
                            if (d.pso->_psFn && d.pso->_psFn->_name.length > 0) {
                                psName = [d.pso->_psFn->_name UTF8String];
                            } else if (d.pso->_fsName && d.pso->_fsName.length > 0) {
                                psName = [d.pso->_fsName UTF8String];
                            }
                            if (d.pso->_blend0.enable) blendOn = 1u;
                        }
                        lastSeenPso = d.pso;
                        psoCount++;
                    }
                    if (d.isIndexed) {
                        if (!hasIdxDraw) {
                            firstIdxCnt = static_cast<uint32_t>(d.indexCount);
                            firstIdxType = static_cast<uint32_t>(d.indexType);
                            firstInst = static_cast<uint32_t>(d.instanceCount);
                        }
                        hasIdxDraw = true;
                    } else if (firstVtxCnt == 0u) {
                        firstVtxCnt = static_cast<uint32_t>(d.vertexCount);
                        firstInst = static_cast<uint32_t>(d.instanceCount);
                    }
                    if (d.isIndirect) hasIndDraw = true;
                    const uint32_t pt = static_cast<uint32_t>(d.primType);
                    if (pt < 16u) primMask |= (1u << pt);
                }
                snprintf(rs.first_pass_tag, sizeof(rs.first_pass_tag),
                         "render %ux%u fmt=%u ios=%u mrt=%u samp=%u bl=%u draws=%zu pso=%u idx=%d(%u/t%u) v=%u inst=%u ind=%d prim=0x%x vs=%.28s ps=%.28s",
                         rt_w, rt_h, rt0Fmt, static_cast<unsigned>(rt0Ios), numMrts, pass_samples, blendOn,
                         drawsVec->size(), psoCount,
                         hasIdxDraw ? 1 : 0, firstIdxCnt, firstIdxType, firstVtxCnt, firstInst,
                         hasIndDraw ? 1 : 0, primMask, vsName, psName);
            } else {
                rs.first_pass_meta.rt_w = static_cast<uint16_t>((rt_w < 0xFFFFu) ? rt_w : 0xFFFFu);
                rs.first_pass_meta.rt_h = static_cast<uint16_t>((rt_h < 0xFFFFu) ? rt_h : 0xFFFFu);
                rs.first_pass_meta.rt0_fmt = static_cast<uint16_t>((rt0Fmt < 0xFFFFu) ? rt0Fmt : 0xFFFFu);
                rs.first_pass_meta.num_mrts = static_cast<uint8_t>((numMrts < 255u) ? numMrts : 255u);
                rs.first_pass_meta.samples = static_cast<uint8_t>((pass_samples < 255u) ? pass_samples : 255u);
                rs.first_pass_meta.rt0_ios = rt0Ios;
                rs.first_pass_meta.valid = 1u;
            }
        }

        int erc = emit_pass_setup(&cb);
        if (erc != 0) {
            if (outErr) *outErr = [NSString stringWithFormat:@"GFX11 pass setup emit failed (%d)", erc];
            return -erc;
        }
        bool drew_since_flush = false;

        NinpiaMTLTexture *rt0 = batch->_colorTextures[0];
        const bool diag3Pass = (ninpia_diag_level() >= 3) &&
                               (ninpia_diag_level() >= 4 || rt_w >= 400u || rt_h >= 400u);
        if (diag3Pass && ninpia_diag3_budget_take()) {
            ninpia_diag_log("rp %ux%u samp=%u draws=%zu rt0=%p(res=%llu fmt=%lu swz=%u dcc=%d io=%d/%d bpr=%lu) load0=%lu store0=%lu",
                         rt_w, rt_h, pass_samples, drawsVec->size(),
                         (__bridge const void *)rt0, (unsigned long long)(rt0 ? rt0->_resId : 0u),
                         (unsigned long)(rt0 ? rt0->_pixelFormat : 0u),
                         rt0 ? rt0->_swizzleMode : 0u,
                         rt0 ? (int)rt0->_dccEnabled : 0,
                         (rt0 && rt0->_iosurface) ? 1 : 0,
                         rt0 ? (int)rt0->_iosurfaceShadow : 0,
                         (unsigned long)(rt0 ? rt0->_bytesPerRow : 0u),
                         (unsigned long)batch->_loadActions[0],
                         (unsigned long)batch->_storeActions[0]);
            for (uint32_t ri = 1u; ri < 8u; ++ri) {
                NinpiaMTLTexture *rti = batch->_colorTextures[ri];
                if (rti && ninpia_diag3_budget_take()) {
                    ninpia_diag_log("  rt%u=%p(res=%llu %lux%lu fmt=%lu swz=%u dcc=%d io=%d/%d bpr=%lu) load=%lu store=%lu",
                                 ri, (__bridge const void *)rti, (unsigned long long)rti->_resId,
                                 (unsigned long)rti->_width, (unsigned long)rti->_height,
                                 (unsigned long)rti->_pixelFormat, rti->_swizzleMode,
                                 (int)rti->_dccEnabled,
                                 (int)(rti->_iosurface != nullptr), (int)rti->_iosurfaceShadow,
                                 (unsigned long)rti->_bytesPerRow,
                                 (unsigned long)batch->_loadActions[ri],
                                 (unsigned long)batch->_storeActions[ri]);
                }
            }
        }
        uint32_t diag3DrawIdx = 0u;

        for (const NinpiaRenderDrawRec &draw : *drawsVec) {
            if (draw.isCounterSample) {
                const uint64_t tsVa = draw.counterBuf ? [draw.counterBuf ninpiaSampleGpuVA:draw.counterIndex] : 0ull;
                if (tsVa != 0ull) {
                    if (cb.cap_dw - cb.len_dw < 24u) {
                        rc = close_render_ib(/*sync=*/false);
                        if (rc != 0) return rc;
                        rc = open_render_ib();
                        if (rc != 0) return rc;
                        int setupRc = emit_pass_setup(&cb);
                        if (setupRc != 0) return -setupRc;
                    }
                    int trc = draw.counterBarrier
                                  ? pm4_emit_timestamp_eop(&cb, tsVa)
                                  : pm4_emit_timestamp_top(&cb, tsVa);
                    if (trc != 0) return -trc;
                    rs.ever_drew_in_ib = true;
                }
                continue;
            }
            if (draw.isPatchDraw && draw.tessSkipped) {
                continue;
            }
            if (draw.isMeshDraw && draw.meshSkipped) {
                continue;
            }
            const NSUInteger drawCount = draw.isIndexed ? draw.indexCount : draw.vertexCount;
            if (!draw.isPatchDraw && !draw.isMeshDraw && !draw.isIndirect &&
                (drawCount == 0u || draw.instanceCount == 0u)) {
                continue;
            }
            NinpiaMTLRenderPipelineState *pso = draw.pso;
            if (!pso || pso->_vsAlloc.gpu_va == 0ull || pso->_psAlloc.gpu_va == 0ull) {
                if (outErr) *outErr = @"draw call missing render pipeline state or shader VAs";
                return EINVAL;
            }
            if (pso != cur_pso) {
                const uint32_t pso_samples = pso->_rasterSampleCount ? pso->_rasterSampleCount : 1u;
                if (pso_samples != pass_samples) {
                    if (outErr) *outErr = @"render pipeline rasterSampleCount mismatch";
                    return EINVAL;
                }
                for (uint32_t i = 0u; i < 8u; ++i) {
                    NinpiaMTLTexture *mrt = batch->_colorTextures[i];
                    if (!mrt) continue;
                    if (pso->_colorFormats[i] != MTLPixelFormatInvalid &&
                        pso->_colorFormats[i] != mrt->_pixelFormat) {
                        if (outErr) {
                            *outErr = [NSString stringWithFormat:
                                @"render pipeline colorAttachments[%u].pixelFormat mismatch", i];
                        }
                        return EINVAL;
                    }
                }
            }
            uint32_t prim_type = 0u;
            uint32_t num_verts_per_prim = 3u;
            const ninpia_compiled_vs_t *vs = nullptr;
            uint64_t vsVa = 0ull;
            NSError *varErr = nil;
            if (draw.isMeshDraw) {
                if (!pso->_isMeshPipeline) {
                    if (outErr) *outErr = @"drawMesh requires a mesh render pipeline";
                    return EINVAL;
                }
                if (![pso ninpiaMeshVariantForWGX:static_cast<uint32_t>(draw.threadsPerMeshTG.width)
                                             y:static_cast<uint32_t>(draw.threadsPerMeshTG.height)
                                             z:static_cast<uint32_t>(draw.threadsPerMeshTG.depth)
                                         outMs:&vs
                                         outVa:&vsVa
                                         error:&varErr] ||
                    !vs || vsVa == 0ull) {
                    if (outErr) {
                        *outErr = varErr ? varErr.localizedDescription
                                         : @"failed to specialize mesh shader variant";
                    }
                    return EIO;
                }
            } else {
                if (!map_primitive_type(draw.primType, &prim_type, &num_verts_per_prim)) {
                    if (outErr) *outErr = @"unsupported MTLPrimitiveType";
                    return ENOTSUP;
                }
                const uint32_t primN = pso->_vs.num_verts_per_prim ? pso->_vs.num_verts_per_prim : 3u;
                if (num_verts_per_prim == primN) {
                    vs = &pso->_vs;
                    vsVa = pso->_vsAlloc.gpu_va;
                } else if (![pso ninpiaVsVariantForNumVerts:num_verts_per_prim
                                                   outVs:&vs
                                                   outVa:&vsVa
                                                   error:&varErr] ||
                           !vs || vsVa == 0ull) {
                    if (outErr) {
                        *outErr = varErr ? varErr.localizedDescription
                                         : @"failed to specialize VS variant for primitive topology";
                    }
                    return EIO;
                }
            }

            uint64_t indirect_va = 0u;
            ninpia_tess_info_t tessInfo{};
            const ninpia_tess_info_t *tessInfoPtr = nullptr;
            if (draw.isMeshDraw) {
                if (draw.isIndirect && !pso->_objFn) {
                    NinpiaMTLBuffer *indBuf = draw.indirectBuffer;
                    if (!indBuf || !indBuf->_bo) {
                        if (outErr) *outErr = @"indirect mesh draw missing indirect buffer BO";
                        return EINVAL;
                    }
                    if ((draw.indirectOffset & 3u) != 0u) {
                        if (outErr) *outErr = @"indirect mesh draw offset must be 4-byte aligned";
                        return EINVAL;
                    }
                    uint64_t indEnd = 0u;
                    if (!add_u64_checked(draw.indirectOffset, 12ull, &indEnd) ||
                        indEnd > indBuf->_length) {
                        if (outErr) *outErr = @"indirect mesh draw buffer range out of bounds";
                        return EINVAL;
                    }
                    indirect_va = ninpia_va_canonical(ninpia_buf_gpu_va(indBuf, draw.indirectOffset));
                }
            } else if (draw.isPatchDraw) {
                indirect_va = draw.tessIndirectDrawVA;
                tessInfo.tess_vb_va = draw.tessOutVertsVA;
                tessInfo.num_cp_per_patch = static_cast<uint32_t>(draw.patchControlPointCount);
                tessInfo.patch_count = static_cast<uint32_t>(draw.patchCount);
                tessInfo.max_tess_verts = draw.tessMaxOutVerts;
                if (draw.isIndexed) {
                    const uint32_t cpType = static_cast<uint32_t>(pso->_tessControlPointIndexType);
                    if (cpType != 1u && cpType != 2u) {
                        if (outErr) *outErr = @"drawIndexedPatches requires pipeline tessellationControlPointIndexType UInt16 or UInt32";
                        return EINVAL;
                    }
                    NinpiaMTLBuffer *cpib = draw.indexBuffer;
                    const uint64_t idxSz = (cpType == 2u) ? 4ull : 2ull;
                    if (!cpib || !cpib->_bo || (draw.indexBufferOffset & (idxSz - 1ull)) != 0u ||
                        draw.indexBufferOffset > cpib->_length) {
                        if (outErr) *outErr = @"drawIndexedPatches invalid controlPointIndexBuffer";
                        return EINVAL;
                    }
                    tessInfo.cp_idx_va = ninpia_va_canonical(ninpia_buf_gpu_va(cpib, draw.indexBufferOffset));
                    tessInfo.cp_idx_type = cpType;
                    const uint64_t cnt = (cpib->_length - draw.indexBufferOffset) / idxSz;
                    tessInfo.cp_idx_count = static_cast<uint32_t>(cnt > UINT32_MAX ? UINT32_MAX : cnt);
                }
                tessInfoPtr = &tessInfo;
            } else if (draw.isIndirect) {
                NinpiaMTLBuffer *indBuf = draw.indirectBuffer;
                if (!indBuf || !indBuf->_bo) {
                    if (outErr) *outErr = @"indirect draw missing indirect buffer BO";
                    return EINVAL;
                }
                if ((draw.indirectOffset & 3u) != 0u) {
                    if (outErr) *outErr = @"indirect draw offset must be 4-byte aligned";
                    return EINVAL;
                }
                const uint64_t indNeed = draw.isIndexed ? 20ull : 16ull;
                uint64_t indEnd = 0u;
                if (!add_u64_checked(draw.indirectOffset, indNeed, &indEnd) ||
                    indEnd > indBuf->_length) {
                    if (outErr) *outErr = @"indirect draw buffer range out of bounds";
                    return EINVAL;
                }
                indirect_va = ninpia_va_canonical(ninpia_buf_gpu_va(indBuf, draw.indirectOffset));
            } else {
                if (drawCount > UINT32_MAX || draw.instanceCount > UINT32_MAX ||
                    draw.baseInstance > UINT32_MAX ||
                    (draw.isIndexed
                         ? (draw.baseVertex < INT32_MIN || draw.baseVertex > INT32_MAX)
                         : (draw.vertexStart > UINT32_MAX))) {
                    if (outErr) *outErr = @"draw parameters overflow 32-bit range";
                    return EINVAL;
                }
            }

            uint64_t index_va = 0u;
            uint32_t max_index_count = 0u;
            bool is_u32_idx = false;
            if (draw.isIndexed && !draw.isPatchDraw) {
                is_u32_idx = (draw.indexType == MTLIndexTypeUInt32);
                const uint64_t idx_sz = is_u32_idx ? 4ull : 2ull;
                if (draw.rawIndexBufVA != 0ull) {
                    if ((draw.rawIndexBufVA & (idx_sz - 1ull)) != 0ull) {
                        if (outErr) *outErr = @"ICB raw indexBuffer VA is misaligned for index type";
                        return EINVAL;
                    }
                    index_va = ninpia_va_canonical(draw.rawIndexBufVA);
                    max_index_count = draw.rawIndexMaxCount ? draw.rawIndexMaxCount : 0x3FFFFFFFu;
                } else {
                    NinpiaMTLBuffer *ibuf = draw.indexBuffer;
                    if (!ibuf || !ibuf->_bo) {
                        if (outErr) *outErr = @"drawIndexedPrimitives missing index buffer BO";
                        return EINVAL;
                    }
                    if ((draw.indexBufferOffset & (idx_sz - 1ull)) != 0ull) {
                        if (outErr) *outErr = @"indexBufferOffset is misaligned for index type";
                        return EINVAL;
                    }
                    if (draw.indexBufferOffset > ibuf->_length) {
                        if (outErr) *outErr = @"index buffer offset out of bounds";
                        return EINVAL;
                    }
                    if (!draw.isIndirect) {
                        uint64_t byte_need = 0u, byte_end = 0u;
                        if (!mul_u64_checked(draw.indexCount, idx_sz, &byte_need) ||
                            !add_u64_checked(draw.indexBufferOffset, byte_need, &byte_end) ||
                            byte_end > ibuf->_length) {
                            if (outErr) *outErr = @"index buffer range out of bounds";
                            return EINVAL;
                        }
                    }
                    const uint64_t rem_bytes = ibuf->_length - draw.indexBufferOffset;
                    const uint64_t max_cnt = rem_bytes / idx_sz;
                    max_index_count = static_cast<uint32_t>(
                        max_cnt > UINT32_MAX ? UINT32_MAX : max_cnt);
                    index_va = ninpia_va_canonical(ninpia_buf_gpu_va(ibuf, draw.indexBufferOffset));
                }
            }

            /* Allocate or grow shared scratch BO BEFORE emitting any per-draw state into cb. */
            const uint32_t reqScratchRaw = std::max(vs->scratch_bytes_per_wave,
                                                    pso->_ps.scratch_bytes_per_wave);
            uint32_t needScratchWaveBytes = 0u;
            if (reqScratchRaw > 0u) {
                needScratchWaveBytes = (reqScratchRaw + 255u) & ~255u;
                if (needScratchWaveBytes > NINPIA_MAX_SCRATCH_BYTES_PER_WAVE) {
                    if (outErr) {
                        *outErr = [NSString stringWithFormat:
                            @"GFX scratch %u B/wave exceeds limit %u B",
                            needScratchWaveBytes, NINPIA_MAX_SCRATCH_BYTES_PER_WAVE];
                    }
                    return ENOTSUP;
                }
                if (!_device->_computeScratchBo ||
                    needScratchWaveBytes > _device->_computeScratchWaveBytes) {
                    const bool hadOpenCb = rs.ib_open && (cb.len_dw > 0u);
                    if (hadOpenCb) {
                        rc = close_render_ib(/*sync=*/true);
                        if (rc != 0) return rc;
                    }
                    if (_device->_computeScratchBo) {
                        int drc = ctx.drain_all_slots();
                        if (drc != 0) {
                            [_device ninpiaQuarantineBo:_device->_computeScratchBo];
                            _device->_computeScratchBo = nullptr;
                            _device->_computeScratchWaveBytes = 0u;
                            return drc;
                        }
                    }
                    if (hadOpenCb) {
                        rc = open_render_ib();
                        if (rc != 0) return rc;
                        erc = emit_pass_setup(&cb);
                        if (erc != 0) return -erc;
                        drew_since_flush = false;
                    }
                    const uint64_t boBytes =
                        (static_cast<uint64_t>(kNinpiaPhoenixScratchWaves) *
                         static_cast<uint64_t>(needScratchWaveBytes) + 4095ull) & ~4095ull;
                    ninpia_bo_t *newScratch = nullptr;
                    int src = ninpia_bo_alloc(_device->_dev, boBytes, 4096ull,
                                           NINPIA_AMDGPU_GEM_DOMAIN_GTT, 0u, 0u, 0u, &newScratch);
                    if (src != 0 || !newScratch || (newScratch->gpu_va & 0xFFull) != 0ull) {
                        if (newScratch) ninpia_bo_free(_device->_dev, newScratch);
                        if (outErr) *outErr = @"failed to allocate GFX scratch BO";
                        return src ? src : ENOMEM;
                    }
                    if (_device->_computeScratchBo) {
                        ninpia_bo_free(_device->_dev, _device->_computeScratchBo);
                    }
                    _device->_computeScratchBo = newScratch;
                    _device->_computeScratchWaveBytes = needScratchWaveBytes;
                }
            }

            /* Ensure enough space in current 32 KiB IB slot for state + MRT8 blend/RB+ + DS + draw + flush. */
            if (cb.cap_dw - cb.len_dw < 512u) {
                rc = close_render_ib(/*sync=*/false);
                if (rc != 0) {
                    if (outErr) *outErr = [NSString stringWithFormat:@"GFX mid-pass submit failed (%d)", rc];
                    return rc;
                }
                rc = open_render_ib();
                if (rc != 0) return rc;
                erc = emit_pass_setup(&cb);
                if (erc != 0) return -erc;
                drew_since_flush = false;
            }

            /* Deduplicated Viewport / Scissor / Cull-Winding / MRT Blend / Depth-Stencil state per draw. */
            const char *failStage = nullptr;
            const MTLViewport vp = draw.hasViewport
                ? draw.viewport
                : MTLViewport{ 0.0, 0.0, static_cast<double>(rt_w),
                               static_cast<double>(rt_h), 0.0, 1.0 };
            if (!has_cur_vp || memcmp(&cur_vp, &vp, sizeof(vp)) != 0) {
                erc = emit_custom_viewport(&cb, vp);
                if (erc == 0) {
                    cur_vp = vp;
                    has_cur_vp = true;
                } else {
                    failStage = "viewport";
                }
            }
            if (erc == 0) {
                const MTLScissorRect sc = draw.hasScissor
                    ? draw.scissor
                    : MTLScissorRect{ 0u, 0u, rt_w, rt_h };
                if (!has_cur_sc || memcmp(&cur_sc, &sc, sizeof(sc)) != 0) {
                    erc = emit_custom_scissor(&cb, sc, rt_w, rt_h);
                    if (erc == 0) {
                        cur_sc = sc;
                        has_cur_sc = true;
                    } else {
                        failStage = "scissor";
                    }
                }
            }
            const bool wantDepthBiasEn = (draw.depthBias != 0.0f || draw.depthBiasSlopeScale != 0.0f);
            if (erc == 0 &&
                (!has_cur_cull || cur_cull != draw.cullMode ||
                 cur_winding != draw.frontFacingWinding ||
                 cur_fill_mode != draw.triangleFillMode ||
                 cur_depth_bias_en != wantDepthBiasEn)) {
                erc = emit_raster_mode_cntl(&cb, draw.cullMode, draw.frontFacingWinding,
                                            draw.triangleFillMode, wantDepthBiasEn);
                if (erc == 0) {
                    cur_cull = draw.cullMode;
                    cur_winding = draw.frontFacingWinding;
                    cur_fill_mode = draw.triangleFillMode;
                    cur_depth_bias_en = wantDepthBiasEn;
                    has_cur_cull = true;
                } else {
                    failStage = "cull";
                }
            }
            if (erc == 0 && wantDepthBiasEn &&
                (!has_cur_depth_bias || cur_depth_bias != draw.depthBias ||
                 cur_depth_slope != draw.depthBiasSlopeScale ||
                 cur_depth_clamp != draw.depthBiasClamp)) {
                erc = emit_depth_bias(&cb, draw.depthBias, draw.depthBiasSlopeScale,
                                      draw.depthBiasClamp, dTex);
                if (erc == 0) {
                    cur_depth_bias = draw.depthBias;
                    cur_depth_slope = draw.depthBiasSlopeScale;
                    cur_depth_clamp = draw.depthBiasClamp;
                    has_cur_depth_bias = true;
                } else {
                    failStage = "depth_bias";
                }
            }
            if (erc == 0) {
                const bool sameBlendInput =
                    has_cur_bs && has_cur_rbplus && (pso == cur_blend_pso) &&
                    ((draw.hasBlendColor ? true : false) == cur_has_blend_color) &&
                    (!draw.hasBlendColor || memcmp(draw.blendColor, cur_blend_color, sizeof(cur_blend_color)) == 0);
                if (!sameBlendInput) {
                    gfx11_blend_state_t bs[8] = {};
                    gfx11_rbplus_mrt_t rbp[8] = {};
                    for (uint32_t i = 0u; i < numMrts; ++i) {
                        bs[i] = pso->_blends[i];
                        if (!batch->_colorTextures[i]) {
                            bs[i].enable = false;
                            bs[i].write_mask = 0u;
                        }
                        if (draw.hasBlendColor) {
                            bs[i].emit_const_color = true;
                            memcpy(bs[i].const_color, draw.blendColor, sizeof(bs[i].const_color));
                        }
                        if (i == 0u && batch->_colorTextures[0] && pso->_alphaToCoverageEnabled) {
                            bs[0].force_opt_none = true;
                        }
                        rbp[i].has_rt = (batch->_colorTextures[i] != nil);
                        rbp[i].format = mrt_gfmt[i];
                        rbp[i].write_mask = bs[i].write_mask;
                    }
                    if (!has_cur_bs || cur_bs_mrts != numMrts ||
                        memcmp(cur_bs, bs, static_cast<size_t>(numMrts) * sizeof(bs[0])) != 0) {
                        erc = pm4_emit_gfx11_blend_state_mrt(&cb, bs, numMrts);
                        if (erc == 0) {
                            memcpy(cur_bs, bs, static_cast<size_t>(numMrts) * sizeof(bs[0]));
                            cur_bs_mrts = numMrts;
                            has_cur_bs = true;
                        } else {
                            failStage = "blend";
                        }
                    }
                    const uint32_t rbplus_spi_fmt = pso->_ps.spi_shader_col_format;
                    if (erc == 0 &&
                        (!has_cur_rbplus ||
                         cur_rbp_mrts != numMrts ||
                         cur_rbplus_spi_fmt != rbplus_spi_fmt ||
                         memcmp(cur_rbp, rbp, static_cast<size_t>(numMrts) * sizeof(rbp[0])) != 0)) {
                        erc = pm4_emit_gfx11_rbplus_state_mrt(&cb, rbp, numMrts, rbplus_spi_fmt);
                        if (erc == 0) {
                            memcpy(cur_rbp, rbp, static_cast<size_t>(numMrts) * sizeof(rbp[0]));
                            cur_rbp_mrts = numMrts;
                            cur_rbplus_spi_fmt = rbplus_spi_fmt;
                            has_cur_rbplus = true;
                        } else {
                            failStage = "rbplus";
                        }
                    }
                    if (erc == 0) {
                        cur_blend_pso = pso;
                        cur_has_blend_color = draw.hasBlendColor ? true : false;
                        if (draw.hasBlendColor) {
                            memcpy(cur_blend_color, draw.blendColor, sizeof(cur_blend_color));
                        }
                    }
                }
            }
            if (erc == 0) {
                const bool sameDsInput =
                    has_cur_ds &&
                    draw.depthStencilState == cur_dss_obj &&
                    draw.stencilRefFront == cur_sref_f &&
                    draw.stencilRefBack == cur_sref_b &&
                    cur_ds_has_d == (dTex != nil) &&
                    cur_ds_has_s == (sTex != nil);
                if (!sameDsInput) {
                    gfx11_depth_stencil_state_t ds{};
                    if (draw.depthStencilState) {
                        ds = draw.depthStencilState->_state;
                        ds.s_ref_f = static_cast<uint8_t>(draw.stencilRefFront & 0xFFu);
                        ds.s_ref_b = static_cast<uint8_t>(draw.stencilRefBack & 0xFFu);
                    } else {
                        ds.z_func = 7u;
                        ds.s_func_f = 7u;
                        ds.s_func_b = 7u;
                        ds.s_read_mask = 0xFFu;
                        ds.s_write_mask = 0xFFu;
                    }
                    if (!dTex) {
                        ds.z_test_enable = false;
                        ds.z_write_enable = false;
                    }
                    if (!sTex) {
                        ds.stencil_enable = false;
                    }
                    if (!has_cur_ds || memcmp(&cur_ds, &ds, sizeof(ds)) != 0) {
                        erc = pm4_emit_gfx11_depth_stencil_state(&cb, &ds);
                        if (erc == 0) {
                            cur_ds = ds;
                            has_cur_ds = true;
                        } else {
                            failStage = "ds";
                        }
                    }
                    if (erc == 0) {
                        cur_dss_obj = draw.depthStencilState;
                        cur_sref_f = draw.stencilRefFront;
                        cur_sref_b = draw.stencilRefBack;
                        cur_ds_has_d = (dTex != nil);
                        cur_ds_has_s = (sTex != nil);
                    }
                }
            }
            if (erc != 0) {
                if (outErr) {
                    if (failStage && strcmp(failStage, "viewport") == 0) {
                        *outErr = [NSString stringWithFormat:
                            @"render state emit failed stage=%s rc=%d vp=(%.3f,%.3f,%.3f,%.3f,%.3f,%.3f)",
                            failStage, erc, vp.originX, vp.originY, vp.width, vp.height, vp.znear, vp.zfar];
                    } else {
                        *outErr = [NSString stringWithFormat:
                            @"render state emit failed stage=%s rc=%d",
                            failStage ? failStage : "unknown", erc];
                    }
                }
                return -erc;
            }

            /* Program SPI_TMPRING_SIZE + SPI_GFX_SCRATCH_BASE_LO/HI when VS or PS spills. */
            if (needScratchWaveBytes > 0u && cur_gfx_scratch_wave_bytes < needScratchWaveBytes) {
                const uint64_t sva = ninpia_va_canonical(_device->_computeScratchBo->gpu_va);
                const uint32_t tmpring3[3] = {
                    GFX11_TMPRING_WAVES(kNinpiaPhoenixScratchWaves) |
                        GFX11_TMPRING_WAVESIZE(_device->_computeScratchWaveBytes / 256u),
                    static_cast<uint32_t>(sva >> 8),
                    static_cast<uint32_t>((sva >> 40) & 0xFFu),
                };
                erc = pm4_emit_set_context_reg(&cb, GFX11_REG_SPI_TMPRING_SIZE, tmpring3, 3u);
                if (erc != 0) return -erc;
                cur_gfx_scratch_wave_bytes = _device->_computeScratchWaveBytes;
            }

            /* GFX11 RB+ does not work with dual-source blending (radv_cmd_buffer.c:12635). */
            const bool wantDualQuadDisable = (pso->_dualSrcBlend || pso->_ps.dual_src_blend);
            if (wantDualQuadDisable != cur_dual_quad_disable) {
                const uint32_t cbCtrlVal =
                    GFX11_CB_CTRL_MODE(GFX11_CB_MODE_NORMAL) |
                    GFX11_CB_CTRL_ROP3(GFX11_CB_ROP3_COPY) |
                    (wantDualQuadDisable ? GFX11_CB_CTRL_DISABLE_DUAL_QUAD : 0u);
                erc = pm4_emit_set_context_reg_1(&cb, GFX11_REG_CB_COLOR_CONTROL, cbCtrlVal);
                if (erc != 0) return -erc;
                cur_dual_quad_disable = wantDualQuadDisable;
            }

            const bool wantRastKill = !pso->_rasterizationEnabled;
            const MTLDepthClipMode wantDepthClip = draw.depthClipMode;
            if (wantRastKill != cur_rast_kill || wantDepthClip != cur_depth_clip) {
                const uint32_t clipVal =
                    GFX11_CLIP_CNTL_DX_CLIP_SPACE_DEF |
                    GFX11_CLIP_CNTL_DX_LINEAR_ATTR_CLIP_ENA |
                    (wantRastKill ? GFX11_CLIP_CNTL_DX_RASTERIZATION_KILL : 0u) |
                    (wantDepthClip == MTLDepthClipModeClamp
                         ? (GFX11_CLIP_CNTL_ZCLIP_NEAR_DISABLE | GFX11_CLIP_CNTL_ZCLIP_FAR_DISABLE)
                         : 0u);
                erc = pm4_emit_set_context_reg_1(&cb, GFX11_REG_PA_CL_CLIP_CNTL, clipVal);
                if (erc != 0) return -erc;
                cur_rast_kill = wantRastKill;
                cur_depth_clip = wantDepthClip;
            }
            const bool wantA2C = pso->_alphaToCoverageEnabled ? true : false;
            if (wantA2C != cur_a2c) {
                const uint32_t a2mVal = wantA2C
                    ? (GFX11_DB_ALPHA_TO_MASK_ENABLE |
                       GFX11_DB_ALPHA_TO_MASK_OFFSET0(3u) |
                       GFX11_DB_ALPHA_TO_MASK_OFFSET1(1u) |
                       GFX11_DB_ALPHA_TO_MASK_OFFSET2(0u) |
                       GFX11_DB_ALPHA_TO_MASK_OFFSET3(2u) |
                       GFX11_DB_ALPHA_TO_MASK_OFFSET_ROUND)
                    : 0u;
                erc = pm4_emit_set_context_reg_1(&cb, GFX11_REG_DB_ALPHA_TO_MASK, a2mVal);
                if (erc != 0) return -erc;
                cur_a2c = wantA2C;
            }

            const uint8_t ps_fb_mask =
                pso->_ps.fb_fetch_mask ? pso->_ps.fb_fetch_mask
                                       : (pso->_ps.uses_fb_fetch ? 0x1u : 0x0u);
            if (ps_fb_mask != 0u) {
                for (uint32_t m = 0u; m < 8u; ++m) {
                    if ((ps_fb_mask & (1u << m)) != 0u && !batch->_colorTextures[m]) {
                        if (outErr) {
                            *outErr = [NSString stringWithFormat:
                                @"framebuffer fetch shader requires colorAttachments[%u].texture", m];
                        }
                        return EINVAL;
                    }
                }
            }

            /* Separate VS/Mesh and PS resource tables with O(1) NinpiaStageSnapshot pointer dedup. */
            const bool isObjMesh = (draw.isMeshDraw && pso->_objFn != nil);
            const NinpiaStageSnapshot *stageSnap = draw.isMeshDraw
                ? (draw.meshState ? draw.meshState.get() : ninpia_empty_stage_snapshot().get())
                : (draw.vsState ? draw.vsState.get() : ninpia_empty_stage_snapshot().get());
            const NinpiaStageSnapshot *fsSnap = draw.fsState ? draw.fsState.get() : ninpia_empty_stage_snapshot().get();

            const uint32_t vs_num_inline =
                (vs->num_inline_samplers < NINPIA_GFX_MAX_INLINE_SAMP_SLOTS)
                    ? vs->num_inline_samplers
                    : NINPIA_GFX_MAX_INLINE_SAMP_SLOTS;
            /* M13D: v41 VS/Mesh shaders load attr_ring_srd directly from persistent
             * USER_DATA_GS_8..11 (s[16:19]), shrinking VS res_table from 5,184 B -> 64 B. */
            const bool vs_write_attr = (vs->res_table_bytes == 0u ||
                                        vs->res_table_bytes >= NINPIA_RES_TABLE_ATTR_SRD_OFF + 16u);
            const bool vs_write_vtx_strides =
                (!draw.isMeshDraw &&
                 (vs->res_table_bytes == 0u || vs->res_table_bytes >= NINPIA_RES_TABLE_VTX_STRIDE_OFF + 4u));
            const uint32_t vs_rtbl_bytes = ninpia_compute_eff_res_table_bytes(
                vs->res_table_bytes, vs_num_inline, vs_write_attr, 0u,
                vs_write_vtx_strides, tessInfoPtr != nullptr);
            const uint32_t vs_rtbl_tex_slots =
                vs->res_table_bytes ? std::min<uint32_t>(vs->res_table_tex_slots, NINPIA_GFX_MAX_TEX_SLOTS)
                                    : NINPIA_GFX_MAX_TEX_SLOTS;
            bool same_vs_rtbl = has_prev_vs_rtbl &&
                                (vs_rtbl_bytes == prev_vs_rtbl_bytes) &&
                                (vs_rtbl_tex_slots == prev_vs_rtbl_tex_slots) &&
                                (vs_write_vtx_strides == prev_vs_wrote_vtx_strides) &&
                                (vs_write_attr == prev_vs_wrote_attr) &&
                                (vs_num_inline == prev_vs_num_inline) &&
                                !draw.isPatchDraw && !draw.isMeshDraw &&
                                ninpia_stage_snap_eq(prev_vs_snap, stageSnap);
            if (same_vs_rtbl && vs_num_inline > 0u) {
                if (memcmp(prev_vs_inline_srds, vs->inline_sampler_srds,
                           static_cast<size_t>(vs_num_inline) * sizeof(uint32_t) * 4u) != 0) {
                    same_vs_rtbl = false;
                }
            }

            uint64_t vs_rtbl_va = prev_vs_rtbl_va;
            if (!isObjMesh && !same_vs_rtbl) {
                rc = ninpia_populate_gfx_res_table(ctx,
                                                stageSnap,
                                                vs->inline_sampler_srds,
                                                vs_num_inline,
                                                vs->image_write_mask,
                                                vs_write_attr,
                                                _device->_attrRingBo->gpu_va, kNinpiaAttrRingSize,
                                                nullptr, nullptr, nullptr, 0u,
                                                vs_write_vtx_strides,
                                                vs_rtbl_bytes,
                                                vs_rtbl_tex_slots,
                                                &vs_rtbl_va,
                                                tessInfoPtr);
                if (rc != 0) {
                    if (outErr) *outErr = @"failed to populate VS/Mesh resource table";
                    return rc;
                }
                has_prev_vs_rtbl = (!draw.isPatchDraw && !draw.isMeshDraw);
                prev_vs_rtbl_va = vs_rtbl_va;
                prev_vs_rtbl_bytes = vs_rtbl_bytes;
                prev_vs_rtbl_tex_slots = vs_rtbl_tex_slots;
                prev_vs_wrote_vtx_strides = vs_write_vtx_strides;
                prev_vs_wrote_attr = vs_write_attr;
                prev_vs_snap = stageSnap;
                prev_vs_num_inline = vs_num_inline;
                if (vs_num_inline > 0u) {
                    memcpy(prev_vs_inline_srds, vs->inline_sampler_srds,
                           static_cast<size_t>(vs_num_inline) * sizeof(uint32_t) * 4u);
                }
            }

            const bool ps_any_img_w = ninpia_tex_mask_any(pso->_ps.image_write_mask);
            if (ps_any_img_w && fsSnap->hasShadowTex) {
                const NinpiaTexEntry *ftd = fsSnap->texData();
                const uint32_t ntx = fsSnap->numTexs();
                for (uint32_t k = 0u; k < ntx; ++k) {
                    const uint32_t ti = ftd[k].slot;
                    NinpiaMTLTexture *ft = ftd[k].tex;
                    if (ninpia_tex_mask_get(pso->_ps.image_write_mask, ti) &&
                        ft && (ft->_iosurfaceShadow || ft->_bufferShadow)) {
                        if (!dirtyShadowOuts) dirtyShadowOuts = [NSMutableSet set];
                        [dirtyShadowOuts addObject:[ft ninpiaSyncRoot]];
                    }
                }
            }
            const uint32_t ps_num_inline =
                (pso->_ps.num_inline_samplers < NINPIA_GFX_MAX_INLINE_SAMP_SLOTS)
                    ? pso->_ps.num_inline_samplers
                    : NINPIA_GFX_MAX_INLINE_SAMP_SLOTS;
            const uint32_t ps_rtbl_bytes = ninpia_compute_eff_res_table_bytes(
                pso->_ps.res_table_bytes, ps_num_inline, /*write_attr_srd=*/false, ps_fb_mask,
                /*write_vtx_strides=*/false, /*has_tail_aux=*/false);
            const uint32_t ps_rtbl_tex_slots =
                pso->_ps.res_table_bytes
                    ? std::min<uint32_t>(pso->_ps.res_table_tex_slots, NINPIA_GFX_MAX_TEX_SLOTS)
                    : NINPIA_GFX_MAX_TEX_SLOTS;
            bool same_ps_rtbl = has_prev_ps_rtbl &&
                                (ps_rtbl_bytes == prev_ps_rtbl_bytes) &&
                                (ps_rtbl_tex_slots == prev_ps_rtbl_tex_slots) &&
                                (ps_num_inline == prev_ps_num_inline) &&
                                (ps_fb_mask == prev_ps_fb_mask) &&
                                ninpia_tex_mask_eq(pso->_ps.image_write_mask, prev_ps_img_wmask) &&
                                ninpia_stage_snap_eq(prev_ps_snap, fsSnap);
            if (same_ps_rtbl && ps_num_inline > 0u) {
                if (memcmp(prev_ps_inline_srds, pso->_ps.inline_sampler_srds,
                           static_cast<size_t>(ps_num_inline) * sizeof(uint32_t) * 4u) != 0) {
                    same_ps_rtbl = false;
                }
            }

            uint64_t ps_rtbl_va = prev_ps_rtbl_va;
            if (!same_ps_rtbl) {
                rc = ninpia_populate_gfx_res_table(ctx,
                                                fsSnap,
                                                pso->_ps.inline_sampler_srds,
                                                ps_num_inline,
                                                pso->_ps.image_write_mask,
                                                /*write_attr_srd=*/false,
                                                0u, 0u,
                                                batch->_colorTextures,
                                                batch->_colorLevels,
                                                batch->_colorSlices,
                                                ps_fb_mask,
                                                /*write_vtx_strides=*/false,
                                                ps_rtbl_bytes,
                                                ps_rtbl_tex_slots,
                                                &ps_rtbl_va);
                if (rc != 0) {
                    if (outErr) *outErr = @"failed to populate PS resource table";
                    return rc;
                }
                has_prev_ps_rtbl = true;
                prev_ps_rtbl_va = ps_rtbl_va;
                prev_ps_rtbl_bytes = ps_rtbl_bytes;
                prev_ps_rtbl_tex_slots = ps_rtbl_tex_slots;
                prev_ps_snap = fsSnap;
                prev_ps_num_inline = ps_num_inline;
                if (ps_num_inline > 0u) {
                    memcpy(prev_ps_inline_srds, pso->_ps.inline_sampler_srds,
                           static_cast<size_t>(ps_num_inline) * sizeof(uint32_t) * 4u);
                }
                prev_ps_fb_mask = ps_fb_mask;
                memcpy(prev_ps_img_wmask, pso->_ps.image_write_mask, sizeof(prev_ps_img_wmask));
            }

            uint32_t gs_ud[8] = {};
            gs_ud[0] = static_cast<uint32_t>(vs_rtbl_va & 0xFFFFFFFFu);
            gs_ud[1] = static_cast<uint32_t>(vs_rtbl_va >> 32);
            uint32_t ud = 2u;
            uint32_t vtxSgpr = 0u;
            uint32_t instSgpr = 0u;
            uint32_t gs_num_ud = 0u;
            const bool useIndirectDraw = (draw.isIndirect || draw.isPatchDraw);
            if (draw.isMeshDraw) {
                if (!isObjMesh && !draw.isIndirect && vs->uses_grid_size) {
                    gs_ud[ud++] = draw.meshResolvedGrid[0];
                    gs_ud[ud++] = draw.meshResolvedGrid[1];
                    gs_ud[ud++] = draw.meshResolvedGrid[2];
                }
                gs_num_ud = isObjMesh ? 0u : ud;
            } else {
                if (vs->uses_base_vertex) {
                    if (useIndirectDraw) {
                        vtxSgpr = GFX11_REG_SPI_SHADER_USER_DATA_GS_0 + ud * 4u;
                        ud++;
                    } else {
                        const uint32_t bv = draw.isIndexed
                                                ? static_cast<uint32_t>(static_cast<int32_t>(draw.baseVertex))
                                                : static_cast<uint32_t>(draw.vertexStart);
                        gs_ud[ud++] = bv;
                    }
                }
                if (vs->uses_base_instance) {
                    if (useIndirectDraw) {
                        instSgpr = GFX11_REG_SPI_SHADER_USER_DATA_GS_0 + ud * 4u;
                        ud++;
                    } else {
                        gs_ud[ud++] = static_cast<uint32_t>(draw.baseInstance);
                    }
                }
                gs_num_ud = useIndirectDraw ? 2u : ud;
            }
            const uint32_t ps_ud[2] = {
                static_cast<uint32_t>(ps_rtbl_va & 0xFFFFFFFFu),
                static_cast<uint32_t>(ps_rtbl_va >> 32),
            };
            const uint32_t ps_num_ud = 2u;

            bool texAliasesActiveRt = false;
            if (ninpia_texmask128_any(fsSnap->texMask) || ninpia_texmask128_any(stageSnap->texMask)) {
                for (uint32_t ri = 0u; ri < numMrts && !texAliasesActiveRt; ++ri) {
                    __unsafe_unretained NinpiaMTLTexture *rt = batch->_colorTextures[ri];
                    if (!rt) continue;
                    __unsafe_unretained NinpiaMTLTexture *rtRoot = ninpia_tex_fast_root(rt);
                    const NinpiaTexEntry *ftd = fsSnap->texData();
                    const uint32_t nf = fsSnap->numTexs();
                    for (uint32_t k = 0u; k < nf; ++k) {
                        __unsafe_unretained NinpiaMTLTexture *ft = ftd[k].tex;
                        if (ft && (ft == rt || ninpia_tex_fast_root(ft) == rtRoot)) {
                            texAliasesActiveRt = true;
                            break;
                        }
                    }
                    if (texAliasesActiveRt) break;
                    const NinpiaTexEntry *vtd = stageSnap->texData();
                    const uint32_t nv = stageSnap->numTexs();
                    for (uint32_t k = 0u; k < nv; ++k) {
                        __unsafe_unretained NinpiaMTLTexture *vt = vtd[k].tex;
                        if (vt && (vt == rt || ninpia_tex_fast_root(vt) == rtRoot)) {
                            texAliasesActiveRt = true;
                            break;
                        }
                    }
                }
            }
            if (pso->_ps.uses_fb_fetch || draw.barrierBeforeDraw || texAliasesActiveRt) {
                rc = flush_cb_db_in_ib();
                if (rc != 0) return rc;
                drew_since_flush = false;
            }

            gfx11_ngg_state_t gs{};
            gfx11_ps_state_t ps_st{};
            const bool samePsoFast = (pso == cur_pso && vsVa == cur_vs_va && !isObjMesh);
            if (!samePsoFast) {
                gs.pgm_va = vsVa;
                gs.pgm_rsrc1 = vs->rsrc1;
                gs.pgm_rsrc2 = vs->rsrc2;
                gs.pgm_rsrc3 = vs->rsrc3;
                gs.pgm_rsrc4 = vs->rsrc4;
                gs.max_vert_out = vs->vgt_gs_max_vert_out;
                gs.ge_max_output_per_subgroup = vs->ge_max_output_per_subgroup;
                gs.ge_ngg_subgrp_cntl = vs->ge_ngg_subgrp_cntl;
                gs.ge_cntl = vs->ge_cntl;
                gs.ge_pc_alloc = vs->ge_pc_alloc;
                gs.pa_cl_vs_out_cntl = vs->pa_cl_vs_out_cntl;
                gs.spi_vs_out_config = vs->spi_vs_out_config;
                gs.spi_shader_pos_format = vs->spi_shader_pos_format;
                gs.vgt_gs_out_prim_type = vs->vgt_gs_out_prim_type;
                gs.wave32 = true;
                gs.passthrough = (!vs->is_mesh && vs->ngg_passthrough);
                gs.passthrough_no_msg = gs.passthrough;
                gs.is_mesh = vs->is_mesh;
                gs.spi_shader_idx_format = vs->spi_shader_idx_format;
                gs.spi_shader_gs_meshlet_dim = vs->spi_shader_gs_meshlet_dim;
                gs.spi_shader_gs_meshlet_exp_alloc = vs->spi_shader_gs_meshlet_exp_alloc;
                gs.num_user_data = gs_num_ud;
                if (gs_num_ud > 0u) memcpy(gs.user_data, gs_ud, gs_num_ud * sizeof(uint32_t));

                ps_st.pgm_va = pso->_psAlloc.gpu_va;
                ps_st.pgm_rsrc1 = pso->_ps.rsrc1;
                ps_st.pgm_rsrc2 = pso->_ps.rsrc2;
                ps_st.pgm_rsrc3 = pso->_ps.rsrc3;
                ps_st.pgm_rsrc4 = pso->_ps.rsrc4;
                ps_st.spi_ps_input_ena = pso->_ps.spi_ps_input_ena;
                ps_st.spi_ps_input_addr = pso->_ps.spi_ps_input_addr;
                ps_st.spi_ps_in_control = pso->_ps.spi_ps_in_control;
                ps_st.num_ps_inputs = pso->_ps.num_ps_inputs;
                for (uint32_t i = 0u; i < pso->_ps.num_ps_inputs && i < 32u; ++i) {
                    ps_st.ps_input_cntl[i] = pso->_ps.spi_ps_input_cntl[i];
                }
                ps_st.spi_shader_z_format = pso->_ps.spi_shader_z_format;
                ps_st.spi_shader_col_format = pso->_ps.spi_shader_col_format;
                ps_st.cb_shader_mask = pso->_ps.cb_shader_mask;
                ps_st.db_shader_control = pso->_ps.db_shader_control;
                if (pass_samples == 1u) {
                    for (uint32_t ri = 0u; ri < numMrts; ++ri) {
                        if (batch->_colorTextures[ri] &&
                            pso->_blends[ri].enable &&
                            (pso->_blends[ri].write_mask & 0xFu) != 0u) {
                            ps_st.db_shader_control |=
                                GFX11_DB_SHADER_OVERRIDE_INTRINSIC_RATE_ENABLE |
                                GFX11_DB_SHADER_OVERRIDE_INTRINSIC_RATE(2u);
                            break;
                        }
                    }
                }
                ps_st.pa_sc_aa_config = gfx11_pa_sc_aa_config_for_samples_ex(
                    pass_samples, rs.has_custom_msaa ? &rs.cur_custom_msaa : nullptr);
                ps_st.user_data[0] = ps_ud[0];
                ps_st.user_data[1] = ps_ud[1];
                ps_st.num_user_data = ps_num_ud;
            }

            if (pso == cur_pso && vsVa == cur_vs_va) {
                if (gs_num_ud > 0u &&
                    (gs_num_ud != cur_gs_num_ud ||
                     memcmp(gs_ud, cur_gs_ud,
                            static_cast<size_t>(gs_num_ud) * sizeof(uint32_t)) != 0)) {
                    erc = pm4_emit_set_sh_reg(&cb, GFX11_REG_SPI_SHADER_USER_DATA_GS_0,
                                              gs_ud, gs_num_ud);
                    if (erc == 0) {
                        memcpy(cur_gs_ud, gs_ud,
                               static_cast<size_t>(gs_num_ud) * sizeof(uint32_t));
                        cur_gs_num_ud = gs_num_ud;
                        if (has_cur_gs_state) {
                            memcpy(cur_gs_state.user_data, gs_ud,
                                   static_cast<size_t>(gs_num_ud) * sizeof(uint32_t));
                            cur_gs_state.num_user_data = gs_num_ud;
                        }
                    }
                }
                if (erc == 0 &&
                    (ps_num_ud != cur_ps_num_ud ||
                     ps_ud[0] != cur_ps_ud[0] || ps_ud[1] != cur_ps_ud[1])) {
                    erc = pm4_emit_set_sh_reg(&cb, GFX11_REG_SPI_SHADER_USER_DATA_PS_0,
                                              ps_ud, ps_num_ud);
                    if (erc == 0) {
                        cur_ps_ud[0] = ps_ud[0];
                        cur_ps_ud[1] = ps_ud[1];
                        cur_ps_num_ud = ps_num_ud;
                        if (has_cur_ps_state) {
                            cur_ps_state.user_data[0] = ps_ud[0];
                            cur_ps_state.user_data[1] = ps_ud[1];
                            cur_ps_state.num_user_data = ps_num_ud;
                        }
                    }
                }
            } else {
                const gfx11_ngg_state_t *prevGs = (usePsoDiff && has_cur_gs_state) ? &cur_gs_state : nullptr;
                const gfx11_ps_state_t  *prevPs = (usePsoDiff && has_cur_ps_state) ? &cur_ps_state : nullptr;
                erc = pm4_emit_gfx11_ngg_state_diff(&cb, &gs, prevGs);
                if (erc == 0) erc = pm4_emit_gfx11_ps_state_diff(&cb, &ps_st, prevPs);
                if (erc == 0) {
                    cur_pso = pso;
                    cur_vs_va = vsVa;
                    cur_gs_num_ud = gs_num_ud;
                    if (gs_num_ud > 0u) {
                        memcpy(cur_gs_ud, gs_ud,
                               static_cast<size_t>(gs_num_ud) * sizeof(uint32_t));
                    }
                    cur_ps_num_ud = ps_num_ud;
                    cur_ps_ud[0] = ps_ud[0];
                    cur_ps_ud[1] = ps_ud[1];
                    cur_gs_state = gs;
                    has_cur_gs_state = true;
                    cur_ps_state = ps_st;
                    has_cur_ps_state = true;
                }
            }
            if (diag3Pass && diag3DrawIdx < 16u && ninpia_diag3_budget_take()) {
                const MTLViewport dvp = draw.hasViewport
                    ? draw.viewport
                    : MTLViewport{ 0.0, 0.0, static_cast<double>(rt_w),
                                   static_cast<double>(rt_h), 0.0, 1.0 };
                const MTLScissorRect dsc = draw.hasScissor
                    ? draw.scissor
                    : MTLScissorRect{ 0u, 0u, rt_w, rt_h };
                const char *vsNm = (pso->_vsFn && pso->_vsFn->_name) ? pso->_vsFn->_name.UTF8String : "?";
                const char *fsNm = pso->_fsName ? pso->_fsName.UTF8String : "?";
                ninpia_diag_log("  draw[%u] vs=%s fs=%s prim=%lu idx=%d cnt=%lu inst=%lu bv=%ld itype=%lu ioff=%lu vp=(%.1f,%.1f,%.1f,%.1f) sc=(%lu,%lu,%lu,%lu) inlS=%u/%u fbf=%d",
                             diag3DrawIdx, vsNm, fsNm,
                             (unsigned long)draw.primType, (int)draw.isIndexed,
                             (unsigned long)drawCount, (unsigned long)draw.instanceCount,
                             (long)draw.baseVertex, (unsigned long)draw.indexType,
                             (unsigned long)draw.indexBufferOffset,
                             dvp.originX, dvp.originY, dvp.width, dvp.height,
                             (unsigned long)dsc.x, (unsigned long)dsc.y,
                             (unsigned long)dsc.width, (unsigned long)dsc.height,
                             vs->num_inline_samplers, pso->_ps.num_inline_samplers,
                             (int)pso->_ps.uses_fb_fetch);
                ninpia_diag3_log_vtx_sample(pso, draw);
                for (uint32_t ti = 0u; ti < 8u; ++ti) {
                    if (NinpiaMTLTexture *ft = fsSnap->findTex(static_cast<uint8_t>(ti))) ninpia_diag3_log_tex("fsTex", ti, ft);
                }
                for (uint32_t ti = 0u; ti < 4u; ++ti) {
                    if (NinpiaMTLTexture *vt = stageSnap->findTex(static_cast<uint8_t>(ti))) ninpia_diag3_log_tex("vsTex", ti, vt);
                }
                const NinpiaSampEntry *fsSamps = fsSnap->sampData();
                const uint32_t nfsSamps = fsSnap->numSamps();
                for (uint32_t k = 0u; k < nfsSamps; ++k) {
                    if (fsSamps[k].slot < 4u && fsSamps[k].samp && ninpia_diag3_budget_take()) {
                        NinpiaMTLSamplerState *smp = fsSamps[k].samp;
                        ninpia_diag_log("  fsSmp[%u] srd=(0x%08x,0x%08x,0x%08x,0x%08x)",
                                     fsSamps[k].slot, smp->_srd[0], smp->_srd[1], smp->_srd[2], smp->_srd[3]);
                    }
                }
                if (pso->_ps.num_inline_samplers > 0u && ninpia_diag3_budget_take()) {
                    const uint32_t *isrd = pso->_ps.inline_sampler_srds[0];
                    ninpia_diag_log("  fsInlineSmp[0] srd=(0x%08x,0x%08x,0x%08x,0x%08x)",
                                 isrd[0], isrd[1], isrd[2], isrd[3]);
                }
                for (uint32_t bi = 0u; bi < 4u; ++bi) {
                    if (const NinpiaBufEntry *vb = stageSnap->findBuf(static_cast<uint8_t>(bi))) {
                        ninpia_diag3_log_buf("vsBuf", bi, vb, stageSnap->inlineSlab());
                    }
                }
                for (uint32_t bi = 0u; bi < 4u; ++bi) {
                    if (const NinpiaBufEntry *fb = fsSnap->findBuf(static_cast<uint8_t>(bi))) {
                        ninpia_diag3_log_buf("fsBuf", bi, fb, fsSnap->inlineSlab());
                    }
                }
                diag3DrawIdx++;
            }
            if (erc == 0) {
                if (draw.isMeshDraw) {
                    if (isObjMesh) {
                        const NinpiaMeshSubDispatch *subs =
                            static_cast<const NinpiaMeshSubDispatch *>(draw.meshSubDispatches.bytes);
                        const size_t nSubs = draw.meshSubDispatches.length / sizeof(NinpiaMeshSubDispatch);
                        for (size_t si = 0u; si < nSubs && erc == 0; ++si) {
                            if (cb.cap_dw - cb.len_dw < 96u) {
                                const MTLScissorRect sv_sc = cur_sc;
                                const MTLCullMode sv_cull = cur_cull;
                                const MTLWinding sv_winding = cur_winding;
                                const MTLTriangleFillMode sv_fill = cur_fill_mode;
                                const bool sv_bias_en = cur_depth_bias_en;
                                const float sv_bias = cur_depth_bias;
                                const float sv_slope = cur_depth_slope;
                                const float sv_clamp = cur_depth_clamp;
                                gfx11_blend_state_t sv_bs[8];
                                memcpy(sv_bs, cur_bs, sizeof(sv_bs));
                                const uint32_t sv_bs_mrts = cur_bs_mrts;
                                gfx11_rbplus_mrt_t sv_rbp[8];
                                memcpy(sv_rbp, cur_rbp, sizeof(sv_rbp));
                                const uint32_t sv_rbp_mrts = cur_rbp_mrts;
                                const uint32_t sv_rbp_spi = cur_rbplus_spi_fmt;
                                const gfx11_depth_stencil_state_t sv_ds = cur_ds;
                                const bool sv_dual_quad = cur_dual_quad_disable;
                                const bool sv_rast_kill = cur_rast_kill;
                                const MTLDepthClipMode sv_depth_clip = cur_depth_clip;
                                const bool sv_a2c = cur_a2c;

                                rc = close_render_ib(/*sync=*/false);
                                if (rc != 0) return rc;
                                rc = open_render_ib();
                                if (rc != 0) return rc;
                                erc = emit_pass_setup(&cb);
                                if (erc == 0) erc = emit_custom_viewport(&cb, vp);
                                if (erc == 0) erc = emit_custom_scissor(&cb, sv_sc, rt_w, rt_h);
                                if (erc == 0) erc = emit_raster_mode_cntl(&cb, sv_cull, sv_winding, sv_fill, sv_bias_en);
                                if (erc == 0 && sv_bias_en) erc = emit_depth_bias(&cb, sv_bias, sv_slope, sv_clamp, dTex);
                                if (erc == 0) erc = pm4_emit_gfx11_blend_state_mrt(&cb, sv_bs, sv_bs_mrts);
                                if (erc == 0) erc = pm4_emit_gfx11_rbplus_state_mrt(&cb, sv_rbp, sv_rbp_mrts, sv_rbp_spi);
                                if (erc == 0) erc = pm4_emit_gfx11_depth_stencil_state(&cb, &sv_ds);
                                if (erc == 0) erc = pm4_emit_gfx11_ngg_state(&cb, &gs);
                                if (erc == 0) erc = pm4_emit_gfx11_ps_state(&cb, &ps_st);
                                if (erc == 0 && needScratchWaveBytes > 0u && _device->_computeScratchBo) {
                                    const uint64_t sva = ninpia_va_canonical(_device->_computeScratchBo->gpu_va);
                                    const uint32_t tmpring3[3] = {
                                        GFX11_TMPRING_WAVES(kNinpiaPhoenixScratchWaves) |
                                            GFX11_TMPRING_WAVESIZE(_device->_computeScratchWaveBytes / 256u),
                                        static_cast<uint32_t>(sva >> 8),
                                        static_cast<uint32_t>((sva >> 40) & 0xFFu),
                                    };
                                    erc = pm4_emit_set_context_reg(&cb, GFX11_REG_SPI_TMPRING_SIZE, tmpring3, 3u);
                                    cur_gfx_scratch_wave_bytes = _device->_computeScratchWaveBytes;
                                } else {
                                    cur_gfx_scratch_wave_bytes = 0u;
                                }
                                if (erc == 0 && sv_dual_quad) {
                                    const uint32_t cbCtrlVal =
                                        GFX11_CB_CTRL_MODE(GFX11_CB_MODE_NORMAL) |
                                        GFX11_CB_CTRL_ROP3(GFX11_CB_ROP3_COPY) |
                                        GFX11_CB_CTRL_DISABLE_DUAL_QUAD;
                                    erc = pm4_emit_set_context_reg_1(&cb, GFX11_REG_CB_COLOR_CONTROL, cbCtrlVal);
                                }
                                if (erc == 0 && (sv_rast_kill || sv_depth_clip != MTLDepthClipModeClip)) {
                                    const uint32_t clipVal =
                                        GFX11_CLIP_CNTL_DX_CLIP_SPACE_DEF |
                                        GFX11_CLIP_CNTL_DX_LINEAR_ATTR_CLIP_ENA |
                                        (sv_rast_kill ? GFX11_CLIP_CNTL_DX_RASTERIZATION_KILL : 0u) |
                                        (sv_depth_clip == MTLDepthClipModeClamp
                                             ? (GFX11_CLIP_CNTL_ZCLIP_NEAR_DISABLE | GFX11_CLIP_CNTL_ZCLIP_FAR_DISABLE)
                                             : 0u);
                                    erc = pm4_emit_set_context_reg_1(&cb, GFX11_REG_PA_CL_CLIP_CNTL, clipVal);
                                }
                                if (erc == 0 && sv_a2c) {
                                    const uint32_t a2mVal =
                                        GFX11_DB_ALPHA_TO_MASK_ENABLE |
                                        GFX11_DB_ALPHA_TO_MASK_OFFSET0(3u) |
                                        GFX11_DB_ALPHA_TO_MASK_OFFSET1(1u) |
                                        GFX11_DB_ALPHA_TO_MASK_OFFSET2(0u) |
                                        GFX11_DB_ALPHA_TO_MASK_OFFSET3(2u) |
                                        GFX11_DB_ALPHA_TO_MASK_OFFSET_ROUND;
                                    erc = pm4_emit_set_context_reg_1(&cb, GFX11_REG_DB_ALPHA_TO_MASK, a2mVal);
                                }
                                if (erc == 0) {
                                    cur_vp = vp; has_cur_vp = true;
                                    cur_sc = sv_sc; has_cur_sc = true;
                                    cur_cull = sv_cull; cur_winding = sv_winding;
                                    cur_fill_mode = sv_fill; cur_depth_bias_en = sv_bias_en; has_cur_cull = true;
                                    cur_depth_bias = sv_bias; cur_depth_slope = sv_slope;
                                    cur_depth_clamp = sv_clamp; has_cur_depth_bias = sv_bias_en;
                                    memcpy(cur_bs, sv_bs, sizeof(cur_bs)); cur_bs_mrts = sv_bs_mrts; has_cur_bs = true;
                                    memcpy(cur_rbp, sv_rbp, sizeof(cur_rbp)); cur_rbp_mrts = sv_rbp_mrts;
                                    cur_rbplus_spi_fmt = sv_rbp_spi; has_cur_rbplus = true;
                                    cur_ds = sv_ds; has_cur_ds = true;
                                    cur_dual_quad_disable = sv_dual_quad;
                                    cur_rast_kill = sv_rast_kill;
                                    cur_depth_clip = sv_depth_clip;
                                    cur_a2c = sv_a2c;
                                    cur_pso = pso; cur_vs_va = vsVa;
                                    cur_ps_ud[0] = ps_ud[0]; cur_ps_ud[1] = ps_ud[1]; cur_ps_num_ud = ps_num_ud;
                                    cur_gs_state = gs; has_cur_gs_state = true;
                                    cur_ps_state = ps_st; has_cur_ps_state = true;
                                    drew_since_flush = false;
                                }
                                if (erc != 0) break;
                            }
                            ninpia_mesh_info_t mi{};
                            mi.payload_va = subs[si].payloadVa;
                            mi.payload_stride = draw.meshPayloadStride;
                            mi.obj_tg_pos[0] = subs[si].ox;
                            mi.obj_tg_pos[1] = subs[si].oy;
                            mi.obj_tg_pos[2] = subs[si].oz;
                            uint64_t subRtblVa = 0u;
                            rc = ninpia_populate_gfx_res_table(ctx,
                                                            stageSnap,
                                                            vs->inline_sampler_srds,
                                                            vs_num_inline,
                                                            vs->image_write_mask,
                                                            vs_write_attr,
                                                            _device->_attrRingBo->gpu_va, kNinpiaAttrRingSize,
                                                            nullptr, nullptr, nullptr, 0u,
                                                            /*write_vtx_strides=*/false,
                                                            vs->res_table_bytes,
                                                            vs->res_table_tex_slots,
                                                            &subRtblVa,
                                                            reinterpret_cast<const ninpia_tess_info_t *>(&mi));
                            if (rc != 0) {
                                if (outErr) *outErr = @"failed to populate object->mesh sub-dispatch resource table";
                                return rc;
                            }
                            uint32_t subUd[5] = {
                                static_cast<uint32_t>(subRtblVa & 0xFFFFFFFFu),
                                static_cast<uint32_t>(subRtblVa >> 32),
                                subs[si].mx, subs[si].my, subs[si].mz
                            };
                            const uint32_t subNumUd = vs->uses_grid_size ? 5u : 2u;
                            erc = pm4_emit_set_sh_reg(&cb, GFX11_REG_SPI_SHADER_USER_DATA_GS_0, subUd, subNumUd);
                            if (erc == 0) {
                                erc = pm4_emit_gfx11_dispatch_mesh_direct(&cb, subs[si].mx, subs[si].my, subs[si].mz);
                            }
                        }
                        cur_gs_num_ud = 0u;
                    } else if (draw.isIndirect) {
                        const uint32_t xyzSgpr = vs->uses_grid_size
                                                     ? (GFX11_REG_SPI_SHADER_USER_DATA_GS_0 + 2u * 4u)
                                                     : 0u;
                        erc = pm4_emit_gfx11_dispatch_mesh_indirect(&cb, indirect_va, xyzSgpr);
                        cur_gs_num_ud = 0u;
                    } else {
                        erc = pm4_emit_gfx11_dispatch_mesh_direct(&cb,
                                                                  draw.meshResolvedGrid[0],
                                                                  draw.meshResolvedGrid[1],
                                                                  draw.meshResolvedGrid[2]);
                    }
                    if (erc == 0) {
                        cur_prim_type = GFX11_PRIM_POINTLIST;
                        cur_num_instances = 0u;
                    }
                } else if (draw.isPatchDraw) {
                    erc = pm4_emit_gfx11_draw_indirect_ex(
                        &cb, prim_type, indirect_va, vtxSgpr, instSgpr);
                    cur_gs_num_ud = 0u;
                    if (erc == 0) {
                        cur_prim_type = prim_type;
                        cur_num_instances = 0u;
                    }
                } else if (draw.isIndirect) {
                    if (draw.isIndexed) {
                        erc = pm4_emit_gfx11_draw_indexed_indirect_ex(
                            &cb, prim_type, is_u32_idx, index_va, max_index_count,
                            indirect_va, vtxSgpr, instSgpr);
                        if (erc == 0) {
                            cur_reset_indx = is_u32_idx ? 0xFFFFFFFFu : 0xFFFFu;
                            cur_prim_type = prim_type;
                            cur_index_type = is_u32_idx ? 1u : 0u;
                            cur_num_instances = 0u;
                        }
                    } else {
                        erc = pm4_emit_gfx11_draw_indirect_ex(
                            &cb, prim_type, indirect_va, vtxSgpr, instSgpr);
                        if (erc == 0) {
                            cur_prim_type = prim_type;
                            cur_num_instances = 0u;
                        }
                    }
                    /* HW overwrites baseVertex/baseInstance SGPRs at draw time. */
                    cur_gs_num_ud = 0u;
                } else if (draw.isIndexed) {
                    const uint32_t want_reset = is_u32_idx ? 0xFFFFFFFFu : 0xFFFFu;
                    const uint8_t want_idx_type = is_u32_idx ? 1u : 0u;
                    const uint32_t inst_cnt = static_cast<uint32_t>(draw.instanceCount);
                    const bool emit_reset = !draw_dedup || (cur_reset_indx != want_reset);
                    const bool emit_prim  = !draw_dedup || (cur_prim_type != prim_type);
                    const bool emit_idx   = !draw_dedup || (cur_index_type != want_idx_type);
                    const bool emit_inst  = !draw_dedup || (cur_num_instances != inst_cnt);
                    erc = pm4_emit_gfx11_draw_indexed_ex(
                        &cb, prim_type, is_u32_idx, index_va, max_index_count,
                        static_cast<uint32_t>(draw.indexCount), inst_cnt,
                        emit_reset, emit_prim, emit_idx, emit_inst);
                    if (erc == 0) {
                        cur_reset_indx = want_reset;
                        cur_prim_type = prim_type;
                        cur_index_type = want_idx_type;
                        cur_num_instances = inst_cnt;
                    }
                } else {
                    const uint32_t inst_cnt = static_cast<uint32_t>(draw.instanceCount);
                    const bool emit_prim = !draw_dedup || (cur_prim_type != prim_type);
                    const bool emit_inst = !draw_dedup || (cur_num_instances != inst_cnt);
                    erc = pm4_emit_gfx11_draw_index_auto_ex(
                        &cb, prim_type,
                        static_cast<uint32_t>(draw.vertexCount), inst_cnt,
                        emit_prim, emit_inst);
                    if (erc == 0) {
                        cur_prim_type = prim_type;
                        cur_num_instances = inst_cnt;
                    }
                }
            }
            if (erc != 0) {
                if (outErr) *outErr = [NSString stringWithFormat:@"GFX draw PM4 emit failed (%d)", erc];
                return -erc;
            }
            rs.ever_drew_in_ib = true;
            ++rs.ib_draw_count;
            drew_since_flush = true;
            if (vs->writes_memory || pso->_ps.writes_memory) {
                rs.uav_dirty = true;
            }
            if (ninpia_texmask128_any(fsSnap->texMask)) {
                const NinpiaTexEntry *ftd = fsSnap->texData();
                const uint32_t nf = fsSnap->numTexs();
                for (uint32_t k = 0u; k < nf; ++k) rs.add_read_tex(ftd[k].tex);
            }
            if (ninpia_texmask128_any(stageSnap->texMask)) {
                const NinpiaTexEntry *vtd = stageSnap->texData();
                const uint32_t nv = stageSnap->numTexs();
                for (uint32_t k = 0u; k < nv; ++k) rs.add_read_tex(vtd[k].tex);
            }
        }
        if (drew_since_flush && batch->_usedResources.count > 0u) {
            for (id res in batch->_usedResources) {
                if ([res isKindOfClass:[NinpiaMTLTexture class]]) {
                    rs.add_read_tex(static_cast<NinpiaMTLTexture *>(res));
                } else if ([res isKindOfClass:[NinpiaMTLHeap class]]) {
                    rs.read_res_overflow = true;
                    break;
                }
            }
        }
        if (drew_since_flush) {
            for (uint32_t i = 0u; i < 8u; ++i) {
                if (batch->_colorTextures[i]) {
                    rs.add_dirty_rt(batch->_colorTextures[i],
                                    static_cast<uint8_t>(i),
                                    static_cast<uint8_t>(ct[i].mip_level),
                                    static_cast<uint16_t>(ct[i].slice_start),
                                    static_cast<uint16_t>(ct[i].slice_max),
                                    /*isDepth=*/false,
                                    ct[i].dcc_enabled);
                }
            }
            if (dTex) {
                rs.add_dirty_rt(dTex, 8u,
                                static_cast<uint8_t>(dt.mip_level),
                                static_cast<uint16_t>(dt.slice_start),
                                static_cast<uint16_t>(dt.slice_max),
                                /*isDepth=*/true,
                                /*hasDcc=*/false);
            }
            if (sTex && sTex != dTex) {
                rs.add_dirty_rt(sTex, 9u,
                                static_cast<uint8_t>(dt.mip_level),
                                static_cast<uint16_t>(dt.slice_start),
                                static_cast<uint16_t>(dt.slice_max),
                                /*isDepth=*/true,
                                /*hasDcc=*/false);
            }
        }
    }
    ++rs.ib_pass_count;

    /* Post-pass MSAA resolve via compute shader.
     * v76: Execute MSAA resolve IN-PLACE inside the open GFX IB using flush_cb_db_in_ib()
     * (CACHE_FLUSH_AND_INV_TS_EVENT + WAIT_REG_MEM + ACQUIRE_MEM) followed by compute resolve
     * (which emits CS_PARTIAL_FLUSH + ACQUIRE_MEM(COMPUTE_ALL) touching only COMPUTE_* SH regs).
     * Eliminates 2 IB splits, preamble re-emission, attr_ring EOP drain, and context rolls per
     * MSAA pass in Chrome Skia Graphite (toggle NINPIA_NO_INPLACE_RESOLVE=1 for A/B). */
    if (do_resolve_any) {
        if (!ninpia_ensure_ext_blit_kernels(_device)) {
            if (outErr) *outErr = @"MSAA resolve kernels unavailable";
            return EIO;
        }
        static const bool sInPlaceResolve = []() {
            const char *e = getenv("NINPIA_NO_INPLACE_RESOLVE");
            return !(e && e[0] == '1' && e[1] == '\0');
        }();
        const bool inPlace = (sInPlaceResolve && coalesce);
        if (inPlace) {
            if (rs.ib_open) {
                rc = flush_cb_db_in_ib();
                if (rc != 0) return rc;
            }
            rc = ensure_ib_headroom(192u);
            if (rc != 0) {
                if (outErr) *outErr = @"IB slot allocation failed for in-place MSAA resolve";
                return rc;
            }
        } else {
            rc = close_render_ib(/*sync=*/false);
            if (rc != 0) {
                if (outErr) *outErr = [NSString stringWithFormat:@"GFX pre-resolve submit failed (%d)", rc];
                return rc;
            }
            rc = open_render_ib();
            if (rc != 0) {
                if (outErr) *outErr = @"IB slot allocation failed for MSAA resolve";
                return rc;
            }
        }
        for (uint32_t i = 0u; i < 8u; ++i) {
            NinpiaMTLTexture *srcMs = batch->_colorTextures[i];
            NinpiaMTLTexture *dstRes = batch->_resolveTextures[i];
            const MTLStoreAction sa = batch->_storeActions[i];
            if (!srcMs || !dstRes ||
                (sa != MTLStoreActionMultisampleResolve &&
                 sa != MTLStoreActionStoreAndMultisampleResolve)) {
                continue;
            }
            if (pass_samples <= 1u || srcMs->_textureType != MTLTextureType2DMultisample) {
                if (outErr) *outErr = @"resolveAttachment requires MSAA color attachment";
                return EINVAL;
            }
            if ((dstRes->_sampleCount ? dstRes->_sampleCount : 1u) != 1u ||
                dstRes->_isDepthStencil || dstRes->_gpuVA == 0u) {
                if (outErr) *outErr = @"resolveTexture must be single-sample color texture";
                return EINVAL;
            }
            const NSUInteger resLvl = batch->_resolveLevels[i];
            const NSUInteger resSlice = batch->_resolveSlices[i];
            if (resLvl >= (dstRes->_mipmapLevelCount ? dstRes->_mipmapLevelCount : 1u) ||
                resSlice >= [dstRes ninpiaTotalSlices]) {
                if (outErr) *outErr = @"resolveLevel/resolveSlice out of bounds";
                return EINVAL;
            }
            const uint32_t dw = static_cast<uint32_t>([dstRes ninpiaMipWidth:resLvl]);
            const uint32_t dh = static_cast<uint32_t>([dstRes ninpiaMipHeight:resLvl]);
            if (dw != rt_w || dh != rt_h) {
                if (outErr) *outErr = @"resolveTexture mip dimensions mismatch render pass";
                return EINVAL;
            }
            uint32_t dstBpe = 0u;
            gfx11_color_format_t dstGfmt = GFX11_FMT_BGRA8_UNORM;
            bool dstSamp = false, dstRend = false;
            if (!ninpia_mtl_format_info(dstRes->_pixelFormat, &dstBpe, &dstGfmt, &dstSamp, &dstRend)) {
                if (outErr) *outErr = @"unsupported resolveTexture format";
                return ENOTSUP;
            }
            rc = ensure_ib_headroom(160u);
            if (rc != 0) return rc;
            const NSUInteger absResLvl = dstRes->_baseMipLevel + resLvl;
            const NSUInteger absResSlice = dstRes->_baseArraySlice + resSlice;
            const bool use2da = (dstRes->_swizzleMode != 0u &&
                                 (absResSlice > 0u || [dstRes ninpiaRootTotalSlices] > 1u));
            const bool isU = ninpia_format_is_uint(srcMs->_pixelFormat);
            const bool isS = ninpia_format_is_sint(srcMs->_pixelFormat);
            NinpiaMTLComputePipelineState *resPso = nil;
            if (use2da) {
                NSString *nm = isU ? @"resolve_msaa_u_2da" :
                               (isS ? @"resolve_msaa_s_2da" : @"resolve_msaa_f_2da");
                resPso = static_cast<NinpiaMTLComputePipelineState *>(
                    ninpia_get_ext_aux_pso(_device, nm));
            } else {
                resPso = static_cast<NinpiaMTLComputePipelineState *>(
                    isU ? _device->_resolveMsaaUintPso :
                    (isS ? _device->_resolveMsaaSintPso : _device->_resolveMsaaFloatPso));
            }
            if (!resPso) {
                if (outErr) *outErr = @"MSAA resolve PSO missing";
                return ENOTSUP;
            }
            gfx11_image2d_desc_t srcDesc{};
            ninpia_fill_ext_tex_desc(&srcDesc, srcMs, GFX11_IMG_DIM_2D_MSAA, mrt_gfmt[i],
                                  mrt_abs_lvl[i], mrt_abs_slice[i], 1u, false);
            gfx11_image2d_desc_t dstDesc{};
            ninpia_fill_ext_tex_desc(&dstDesc, dstRes,
                                  use2da ? GFX11_IMG_DIM_2D_ARRAY : GFX11_IMG_DIM_2D,
                                  dstGfmt, absResLvl, absResSlice, 1u, true);
            NinpiaBlitExtParams ep{};
            ep.w = rt_w;
            ep.h = rt_h;
            ep.d = 1u;
            ep.dz = 0u;
            const bool hotResolve = inPlace && ninpia_hot_gl2_enabled();
            rc = ninpia_emit_blit_compute_dispatch_ex(
                ctx, &cb, resPso, ep, 8u, 8u, 1u,
                (rt_w + 7u) / 8u, (rt_h + 7u) / 8u, 1u,
                0u, 0u, &srcDesc, &dstDesc,
                hotResolve ? GFX11_GCR_CNTL_HOT_GL2_META : GFX11_GCR_CNTL_COMPUTE_ALL,
                &rs.blit_state);
            if (rc != 0) {
                if (outErr) *outErr = @"MSAA resolve dispatch failed";
                return rc;
            }
            if (hotResolve) {
                rs.gl2_dirty = true;
            }
            /* v77: Do NOT re-set rs.ever_cleared_in_ib here! flush_cb_db_in_ib() already
             * drained CB/DB clean and the compute resolve already emitted CS_PARTIAL_FLUSH +
             * ACQUIRE_MEM(COMPUTE_ALL), eliminating a redundant end-of-IB CB/DB flush. */
        }
        if (!inPlace) {
            rc = close_render_ib(/*sync=*/false);
            if (rc != 0) {
                if (outErr) *outErr = [NSString stringWithFormat:@"GFX MSAA resolve submit failed (%d)", rc];
                return rc;
            }
        }
    }

    for (uint32_t i = 0u; i < 8u; ++i) {
        NinpiaMTLTexture *rt = batch->_colorTextures[i];
        if (rt && (rt->_iosurfaceShadow || rt->_bufferShadow)) {
            if (rt->_iosurfaceShadow) [rt ninpiaMarkShadowSyncedFromGpu];
            if (!dirtyShadowOuts) dirtyShadowOuts = [NSMutableSet set];
            [dirtyShadowOuts addObject:[rt ninpiaSyncRoot]];
        }
        NinpiaMTLTexture *res = batch->_resolveTextures[i];
        if (res && (res->_iosurfaceShadow || res->_bufferShadow) &&
            (batch->_storeActions[i] == MTLStoreActionMultisampleResolve ||
             batch->_storeActions[i] == MTLStoreActionStoreAndMultisampleResolve)) {
            if (res->_iosurfaceShadow) [res ninpiaMarkShadowSyncedFromGpu];
            if (!dirtyShadowOuts) dirtyShadowOuts = [NSMutableSet set];
            [dirtyShadowOuts addObject:[res ninpiaSyncRoot]];
        }
    }

    if (!coalesce) {
        rc = close_render_ib(/*sync=*/false);
        if (rc != 0) {
            if (outErr) *outErr = [NSString stringWithFormat:@"GFX render submit failed (%d)", rc];
            return rc;
        }
    }
    }

    int finalRc = close_render_ib(/*sync=*/false);
    if (finalRc != 0) {
        if (outErr) *outErr = [NSString stringWithFormat:@"GFX render submit failed (%d)", finalRc];
        return finalRc;
    }
    return 0;
}

struct NinpiaBlitIbGuard {
    NinpiaExecCtx &ctx;
    pm4_cmdbuf_t cb{};
    uint64_t ib_va = 0ull;
    bool ib_open = false;
    uint32_t opened_ib_gen = 0u;
    uint32_t ib_batch_count = 0u;
    uint32_t ib_op_count = 0u;
    NinpiaBlitIbState bst{};

    explicit NinpiaBlitIbGuard(NinpiaExecCtx &c) : ctx(c) {}
    ~NinpiaBlitIbGuard() {
        if (ib_open && ib_va != 0ull) {
            ctx.abandon_ib_slot(ib_va);
            ib_open = false;
            ib_va = 0ull;
        }
    }
};

- (int)ninpiaExecBlitBatches:(NSArray *)batches
                    range:(NSRange)range
                      ctx:(NinpiaExecCtx &)ctx
          dirtyShadowOuts:(NSMutableSet<NinpiaMTLTexture *> *__strong &)dirtyShadowOuts
                   errMsg:(NSString **)outErr {
    const bool coalesce = ninpia_blit_coalesce_enabled();
    const uint32_t blitAcq =
        coalesce ? GFX11_GCR_CNTL_COMPUTE_L1_ONLY : GFX11_GCR_CNTL_COMPUTE_ALL;

    NinpiaBlitIbGuard bg(ctx);
    pm4_cmdbuf_t &cb = bg.cb;
    uint64_t &ib_va = bg.ib_va;
    NinpiaBlitIbState *blitStatePtr = coalesce ? &bg.bst : nullptr;

    /* Lazy shadow tracking across the coalesced range (nil / zero alloc on non-shadow blits). */
    NSMutableSet<NSValue *> *touchedKeys = nil;
    NSMutableArray<NinpiaMTLTexture *> *blitSyncedPending = nil;

    auto commit_synced_pending = [&]() {
        if (blitSyncedPending.count > 0u) {
            for (NinpiaMTLTexture *st in blitSyncedPending) {
                [st ninpiaMarkShadowSyncedFromGpu];
            }
            [blitSyncedPending removeAllObjects];
        }
    };

    auto ensure_ib = [&]() -> int {
        if (bg.ib_open) return 0;
        int rc = ctx.begin_ib_slot(&cb, &ib_va);
        if (rc != 0) return rc;
        bg.ib_open = true;
        bg.opened_ib_gen = ctx.ib_begin_gen;
        bg.ib_batch_count = 0u;
        bg.ib_op_count = 0u;
        bg.bst.reset();
        int erc = ctx.emit_leading_acquire_if_needed(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
        if (erc != 0) return -erc;
        return 0;
    };

    auto flush_ib = [&](bool sync) -> int {
        if (!bg.ib_open) {
            int rc = sync ? ctx.drain_all_slots() : 0;
            if (rc == 0) commit_synced_pending();
            return rc;
        }
        if (cb.err == 0) {
            /* Always flush GL2 on blit IB close so CPU, DCN scanout, and cross-IB consumers
             * observe coherent DRAM; intra-IB blit ops stay hot via COMPUTE_L1_ONLY. */
            int erc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
            if (erc != 0) {
                return -erc;
            }
        }
        if (bg.ib_batch_count > 1u || bg.ib_op_count > 0u) {
            snprintf(ctx.cur_ib_tag, sizeof(ctx.cur_ib_tag),
                     "blit[b=%u ops=%u]", bg.ib_batch_count, bg.ib_op_count);
        }
        const uint64_t sub_va = ib_va;
        bg.ib_open = false;
        ib_va = 0ull;
        bg.ib_batch_count = 0u;
        bg.ib_op_count = 0u;
        bg.bst.reset();
        int rc = sync ? ctx.submit_and_wait(NINPIA_AMDGPU_HW_IP_GFX, sub_va, &cb)
                      : ctx.submit_async(NINPIA_AMDGPU_HW_IP_GFX, sub_va, &cb, nullptr);
        if (rc == 0) commit_synced_pending();
        return rc;
    };

    /* Ensure compute->CP-DMA coherency (flush dirty GL2 from prior L1_ONLY compute blits). */
    auto prepare_for_dma = [&]() -> int {
        int rc = ensure_ib();
        if (rc != 0) return rc;
        if (bg.bst.compute_dirty_l2) {
            if (cb.cap_dw - cb.len_dw < 32u) {
                rc = flush_ib(/*sync=*/false);
                if (rc != 0) return rc;
                rc = ensure_ib();
                if (rc != 0) return rc;
            } else {
                int erc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
                if (erc != 0) return -erc;
                bg.bst.compute_dirty_l2 = false;
            }
        }
        return 0;
    };

    /* Track IB rollovers performed inside dma_*_chunked and flag CP-DMA->compute barrier. */
    auto finish_dma = [&]() {
        if (ctx.ib_begin_gen != bg.opened_ib_gen) {
            bg.opened_ib_gen = ctx.ib_begin_gen;
            bg.bst.reset();
        }
        bg.bst.dma_dirty = true;
    };

    for (NSUInteger bi = range.location; bi < range.location + range.length; ++bi) {
        NinpiaBlitBatch *batch = static_cast<NinpiaBlitBatch *>(batches[bi]);
        if (!batch || batch->_ops.empty()) continue;

        /* Sync any stale odd-pitch IOSurface shadow sources and partial destinations from host
         * BEFORE emitting/submitting blits (deduped by backing/syncRoot across coalesced batches). */
        NSMutableArray<NinpiaMTLTexture *> *gpuBlitShadowIns = nil;
        NSMutableArray<NinpiaMTLTexture *> *cpuBlitShadowIns = nil;
        auto classify_blit_shadow = [&](NinpiaMTLTexture *t) {
            if (!t) return;
            NinpiaIOSurfaceBacking *bk = [t ninpiaSyncBacking];
            if (bk && bk->_hostBo) {
                if (!gpuBlitShadowIns) gpuBlitShadowIns = [NSMutableArray array];
                [gpuBlitShadowIns addObject:t];
            } else {
                if (!cpuBlitShadowIns) cpuBlitShadowIns = [NSMutableArray array];
                [cpuBlitShadowIns addObject:t];
            }
        };
        for (const NinpiaBlitOpRec &opRef : batch->_ops) {
            const NinpiaBlitOpRec *op = &opRef;
            if ((op->_kind == NinpiaBlitOpCopyTexToBuf || op->_kind == NinpiaBlitOpCopyTexToTex) &&
                op->_srcTex && op->_srcTex->_iosurfaceShadow && op->_srcTex->_iosurface) {
                NinpiaIOSurfaceBacking *bk = [op->_srcTex ninpiaSyncBacking];
                NinpiaMTLTexture *root = [op->_srcTex ninpiaSyncRoot];
                NSValue *key = [NSValue valueWithPointer:bk ? (__bridge const void *)bk
                                                            : (__bridge const void *)root];
                if (![touchedKeys containsObject:key]) {
                    if ([op->_srcTex ninpiaShadowNeedsSyncFromIOSurface]) {
                        classify_blit_shadow(op->_srcTex);
                    }
                    if (!touchedKeys) touchedKeys = [NSMutableSet set];
                    [touchedKeys addObject:key];
                }
            }
            if ((op->_kind == NinpiaBlitOpCopyBufToTex || op->_kind == NinpiaBlitOpCopyTexToTex) &&
                op->_dstTex && op->_dstTex->_iosurfaceShadow && op->_dstTex->_iosurface) {
                NinpiaIOSurfaceBacking *bk = [op->_dstTex ninpiaSyncBacking];
                NinpiaMTLTexture *root = [op->_dstTex ninpiaSyncRoot];
                NSValue *key = [NSValue valueWithPointer:bk ? (__bridge const void *)bk
                                                            : (__bridge const void *)root];
                if (![touchedKeys containsObject:key]) {
                    const bool isFull =
                        (op->_dstOrigin.x == 0u && op->_dstOrigin.y == 0u &&
                         op->_dstOrigin.z == 0u &&
                         op->_dstLevel == 0u &&
                         op->_texSize.width == op->_dstTex->_width &&
                         op->_texSize.height == op->_dstTex->_height &&
                         op->_texSize.depth == op->_dstTex->_depth);
                    if (!isFull) {
                        if ([op->_dstTex ninpiaShadowNeedsSyncFromIOSurface]) {
                            classify_blit_shadow(op->_dstTex);
                        }
                    } else {
                        if (!blitSyncedPending) blitSyncedPending = [NSMutableArray array];
                        [blitSyncedPending addObject:op->_dstTex];
                    }
                    /* Mark as touched so a later op reading it (or a view) does not overwrite it. */
                    if (!touchedKeys) touchedKeys = [NSMutableSet set];
                    [touchedKeys addObject:key];
                }
            }
            if (dirtyShadowOuts.count > 0u) {
                NSMutableArray<NinpiaMTLTexture *> *parentFlushes = nil;
                auto check_bl_buf = [&](NinpiaMTLBuffer *b) {
                    if (!b) return;
                    for (NinpiaMTLTexture *st in dirtyShadowOuts) {
                        if (st->_bufferShadow && st->_parentBuffer == b) {
                            if (!parentFlushes) parentFlushes = [NSMutableArray array];
                            if (![parentFlushes containsObject:st]) [parentFlushes addObject:st];
                        }
                    }
                };
                check_bl_buf(op->_srcBuf);
                check_bl_buf(op->_dstBuf);
                if (parentFlushes.count > 0u) {
                    int wrc = flush_ib(/*sync=*/true);
                    if (wrc != 0) return wrc;
                    for (NinpiaMTLTexture *st in parentFlushes) {
                        [st ninpiaSyncToParentBuffer];
                        [dirtyShadowOuts removeObject:st];
                    }
                }
            }
            if ((op->_kind == NinpiaBlitOpCopyTexToBuf || op->_kind == NinpiaBlitOpCopyTexToTex) &&
                op->_srcTex && op->_srcTex->_bufferShadow) {
                NinpiaMTLTexture *sroot = [op->_srcTex ninpiaSyncRoot];
                NSValue *skey = [NSValue valueWithPointer:(__bridge const void *)sroot];
                if (![dirtyShadowOuts containsObject:sroot] && ![touchedKeys containsObject:skey]) {
                    if (!cpuBlitShadowIns) cpuBlitShadowIns = [NSMutableArray array];
                    [cpuBlitShadowIns addObject:op->_srcTex];
                    if (!touchedKeys) touchedKeys = [NSMutableSet set];
                    [touchedKeys addObject:skey];
                }
            }
            if ((op->_kind == NinpiaBlitOpCopyBufToTex || op->_kind == NinpiaBlitOpCopyTexToTex) &&
                op->_dstTex && op->_dstTex->_bufferShadow) {
                NinpiaMTLTexture *droot = [op->_dstTex ninpiaSyncRoot];
                NSValue *dkey = [NSValue valueWithPointer:(__bridge const void *)droot];
                if (![dirtyShadowOuts containsObject:droot] && ![touchedKeys containsObject:dkey]) {
                    const bool isFull =
                        (op->_dstOrigin.x == 0u && op->_dstOrigin.y == 0u &&
                         op->_dstOrigin.z == 0u &&
                         op->_dstLevel == 0u &&
                         op->_texSize.width == op->_dstTex->_width &&
                         op->_texSize.height == op->_dstTex->_height &&
                         op->_texSize.depth == op->_dstTex->_depth);
                    if (!isFull) {
                        if (!cpuBlitShadowIns) cpuBlitShadowIns = [NSMutableArray array];
                        [cpuBlitShadowIns addObject:op->_dstTex];
                    }
                }
                if (!touchedKeys) touchedKeys = [NSMutableSet set];
                [touchedKeys addObject:dkey];
            }
        }
        if (cpuBlitShadowIns.count > 0u) {
            int wrc = flush_ib(/*sync=*/true);
            if (wrc != 0) return wrc;
            for (NinpiaMTLTexture *t in cpuBlitShadowIns) {
                if (t->_iosurfaceShadow) [t ninpiaSyncFromIOSurfaceIfNeeded];
                if (t->_bufferShadow) [t ninpiaSyncFromParentBuffer];
            }
        }
        for (NinpiaMTLTexture *t in gpuBlitShadowIns) {
            if (!bg.ib_open || (cb.cap_dw - cb.len_dw) < 160u) {
                int frc = flush_ib(false);
                if (frc != 0) return frc;
                int erc = ensure_ib();
                if (erc != 0) return erc;
            }
            int xrc = ninpia_emit_shadow_iosurface_xfer(ctx, &cb, t, /*isUpload=*/true,
                                                     blitAcq, blitStatePtr);
            if (xrc == 0) {
                if (!blitSyncedPending) blitSyncedPending = [NSMutableArray array];
                [blitSyncedPending addObject:t];
            } else {
                int frc = flush_ib(/*sync=*/true);
                if (frc != 0) return frc;
                [t ninpiaSyncFromIOSurfaceIfNeeded];
            }
        }

        for (const NinpiaBlitOpRec &opRef : batch->_ops) {
            const NinpiaBlitOpRec *op = &opRef;
            int rc = 0;
            switch (op->_kind) {
            case NinpiaBlitOpCopyBufToBuf: {
                if (op->_size == 0u) break;
                if (!op->_srcBuf || !op->_srcBuf->_bo || !op->_dstBuf || !op->_dstBuf->_bo) {
                    if (outErr) *outErr = @"blit copyFromBuffer missing buffer BO";
                    return EINVAL;
                }
                uint64_t src_end = 0u, dst_end = 0u;
                if (!add_u64_checked(op->_srcOffset, op->_size, &src_end) ||
                    src_end > op->_srcBuf->_length ||
                    !add_u64_checked(op->_dstOffset, op->_size, &dst_end) ||
                    dst_end > op->_dstBuf->_length) {
                    if (outErr) *outErr = @"blit copyFromBuffer out of bounds";
                    return EINVAL;
                }
                rc = prepare_for_dma();
                if (rc != 0) return rc;
                const uint64_t src_va = ninpia_buf_gpu_va(op->_srcBuf, op->_srcOffset);
                const uint64_t dst_va = ninpia_buf_gpu_va(op->_dstBuf, op->_dstOffset);
                rc = ctx.dma_copy_chunked(&cb, &ib_va, dst_va, src_va, op->_size);
                finish_dma();
                if (rc != 0) {
                    if (outErr) *outErr = @"blit copyFromBuffer DMA failed";
                    return rc;
                }
                ++bg.ib_op_count;
                break;
            }

        case NinpiaBlitOpCopyTexToBuf: {
            if (op->_texSize.width == 0u || op->_texSize.height == 0u || op->_texSize.depth == 0u) {
                break;
            }
            NinpiaMTLTexture *tex = op->_srcTex;
            NinpiaMTLBuffer *buf = op->_dstBuf;
            if (!tex || tex->_gpuVA == 0u || !buf || !buf->_bo || tex->_bpe == 0u) {
                if (outErr) *outErr = @"blit copyFromTexture:toBuffer missing resource";
                return EINVAL;
            }
            if (tex->_textureType == MTLTextureType2DMultisample) {
                if (outErr) *outErr = @"blit copyFromTexture:toBuffer unsupported on MSAA texture";
                return ENOTSUP;
            }
            const NSUInteger numLevels = tex->_mipmapLevelCount ? tex->_mipmapLevelCount : 1u;
            if (op->_srcLevel >= numLevels) {
                if (outErr) *outErr = @"blit copyFromTexture:toBuffer source level out of bounds";
                return EINVAL;
            }
            const bool is3D = (tex->_textureType == MTLTextureType3D);
            const bool isBC = tex->_isBC ? true : false;
            const bool isDS = tex->_isDepthStencil ? true : false;
            const NSUInteger mipW = [tex ninpiaMipWidth:op->_srcLevel];
            const NSUInteger mipH = [tex ninpiaMipHeight:op->_srcLevel];
            const NSUInteger mipD = [tex ninpiaMipDepth:op->_srcLevel];
            if (isBC && ((op->_srcOrigin.x & 3u) != 0u || (op->_srcOrigin.y & 3u) != 0u)) {
                if (outErr) *outErr = @"blit BC copyFromTexture:toBuffer origin must be 4x4 aligned";
                return EINVAL;
            }
            bool dsUseStencil = false;
            bool dsUseD24 = false;
            uint64_t elemBytes = tex->_bpe;
            if (isDS) {
                dsUseStencil = ((op->_options & MTLBlitOptionStencilFromDepthStencil) != 0u) ||
                               tex->_isStencilView ||
                               (tex->_pixelFormat == MTLPixelFormatStencil8);
                if (dsUseStencil) {
                    if (tex->_dsLayout.s_format == 0u || tex->_sGpuVA == 0u) {
                        if (outErr) *outErr = @"blit stencil copyFromTexture:toBuffer missing stencil plane";
                        return EINVAL;
                    }
                    elemBytes = 1u;
                } else {
                    if (tex->_dsLayout.z_format == 0u || tex->_zGpuVA == 0u) {
                        if (outErr) *outErr = @"blit depth copyFromTexture:toBuffer missing depth plane";
                        return EINVAL;
                    }
                    dsUseD24 = (tex->_pixelFormat == MTLPixelFormatDepth24Unorm_Stencil8);
                    elemBytes = (tex->_dsLayout.z_format == GFX11_DB_Z_16) ? 2u : 4u;
                }
            }
            const NSUInteger effOrigX = isBC ? (op->_srcOrigin.x / 4u) : op->_srcOrigin.x;
            const NSUInteger effOrigY = isBC ? (op->_srcOrigin.y / 4u) : op->_srcOrigin.y;
            const NSUInteger effW = isBC ? ((op->_texSize.width + 3u) / 4u) : op->_texSize.width;
            const NSUInteger effH = isBC ? ((op->_texSize.height + 3u) / 4u) : op->_texSize.height;
            uint64_t ox_end = 0u, oy_end = 0u, oz_end = 0u, row_bytes = 0u;
            if (!add_u64_checked(op->_srcOrigin.x, op->_texSize.width, &ox_end) || ox_end > mipW ||
                !add_u64_checked(op->_srcOrigin.y, op->_texSize.height, &oy_end) || oy_end > mipH ||
                !mul_u64_checked(effW, elemBytes, &row_bytes)) {
                if (outErr) *outErr = @"blit copyFromTexture:toBuffer texture bounds invalid";
                return EINVAL;
            }
            if (is3D) {
                if (op->_srcSlice != 0u ||
                    !add_u64_checked(op->_srcOrigin.z, op->_texSize.depth, &oz_end) || oz_end > mipD) {
                    if (outErr) *outErr = @"blit copyFromTexture:toBuffer 3D z bounds invalid";
                    return EINVAL;
                }
            } else {
                if (op->_srcOrigin.z != 0u || op->_texSize.depth != 1u ||
                    op->_srcSlice >= [tex ninpiaTotalSlices]) {
                    if (outErr) *outErr = @"blit copyFromTexture:toBuffer source slice out of bounds";
                    return EINVAL;
                }
            }
            const uint64_t dst_bpr = (op->_dstBPR > 0u) ? op->_dstBPR : row_bytes;
            if (dst_bpr < row_bytes) {
                if (outErr) *outErr = @"blit destinationBytesPerRow < row bytes";
                return EINVAL;
            }
            uint64_t span_rows = 0u, slice_need = 0u;
            if (!mul_u64_checked(effH - 1u, dst_bpr, &span_rows) ||
                !add_u64_checked(span_rows, row_bytes, &slice_need)) {
                if (outErr) *outErr = @"blit copyFromTexture:toBuffer slice size overflow";
                return EINVAL;
            }
            const uint64_t dst_bpi = (op->_dstBPI > 0u) ? op->_dstBPI : slice_need;
            if (op->_texSize.depth > 1u && dst_bpi < slice_need) {
                if (outErr) *outErr = @"blit destinationBytesPerImage < image bytes";
                return EINVAL;
            }
            uint64_t dst_need = 0u, dst_end = 0u;
            if (!mul_u64_checked(op->_texSize.depth - 1u, dst_bpi, &dst_need) ||
                !add_u64_checked(dst_need, slice_need, &dst_need) ||
                !add_u64_checked(op->_dstOffset, dst_need, &dst_end) ||
                dst_end > buf->_length) {
                if (outErr) *outErr = @"blit copyFromTexture:toBuffer destination buffer overflow";
                return EINVAL;
            }

            rc = ensure_ib();
            if (rc != 0) return rc;

            const NSUInteger absLevel = tex->_baseMipLevel + op->_srcLevel;
            const NSUInteger absSlice = tex->_baseArraySlice + op->_srcSlice;
            if (ninpia_diag_level() >= 3 &&
                (ninpia_diag_level() >= 4 || op->_texSize.width >= 400u || op->_texSize.height >= 400u ||
                 tex->_width >= 400u || tex->_height >= 400u) &&
                ninpia_diag3_budget_take()) {
                ninpia_diag_log("blit T2B tex=%p(res=%llu %lux%lu fmt=%lu swz=%u dcc=%d io=%d/%d) o=(%lu,%lu) sz=%lux%lu lvl=%lu sl=%lu -> bpr=%llu off=%lu",
                             (__bridge const void *)tex, (unsigned long long)tex->_resId,
                             (unsigned long)tex->_width, (unsigned long)tex->_height,
                             (unsigned long)tex->_pixelFormat, tex->_swizzleMode,
                             (int)tex->_dccEnabled,
                             (int)(tex->_iosurface != nullptr), (int)tex->_iosurfaceShadow,
                             (unsigned long)op->_srcOrigin.x, (unsigned long)op->_srcOrigin.y,
                             (unsigned long)op->_texSize.width, (unsigned long)op->_texSize.height,
                             (unsigned long)absLevel, (unsigned long)absSlice,
                             (unsigned long long)dst_bpr, (unsigned long)op->_dstOffset);
            }

            if (isDS) {
                if (dst_bpr > UINT32_MAX) {
                    if (outErr) *outErr = @"depth/stencil copyFromTexture:toBuffer stride exceeds UINT32_MAX";
                    return ENOTSUP;
                }
                const uint64_t dstVa = ninpia_buf_gpu_va(buf, op->_dstOffset);
                if (elemBytes >= 4u && ((dstVa & 3u) != 0u || (dst_bpr & 3u) != 0u)) {
                    if (outErr) *outErr = @"depth/stencil copyFromTexture:toBuffer requires 4B alignment";
                    return ENOTSUP;
                }
                if (!dsUseStencil && tex->_htileEnabled && tex->_htileVA != 0ull &&
                    [tex ninpiaSyncRoot]->_htileInitialized) {
                    rc = flush_ib(false);
                    if (rc != 0) return rc;
                    rc = ninpia_emit_htile_decompress(_device, ctx, tex, outErr);
                    if (rc != 0) return rc;
                    rc = ensure_ib();
                    if (rc != 0) return rc;
                }
                if (!ninpia_ensure_ext_blit_kernels(_device)) {
                    if (outErr) *outErr = @"ext blit kernels unavailable for depth/stencil T2B";
                    return EIO;
                }
                if (cb.cap_dw - cb.len_dw < 160u) {
                    rc = flush_ib(false);
                    if (rc != 0) return rc;
                    rc = ensure_ib();
                    if (rc != 0) return rc;
                }
                gfx11_color_format_t rawFmt = GFX11_FMT_R32_UINT;
                NinpiaMTLComputePipelineState *pso = nil;
                if (dsUseD24) {
                    rawFmt = GFX11_FMT_R32_FLOAT;
                    pso = static_cast<NinpiaMTLComputePipelineState *>(ninpia_get_ext_aux_pso(_device, @"t2b_d24_2da"));
                } else {
                    const int bidx = ninpia_bpe_to_blit_idx(elemBytes, &rawFmt);
                    if (bidx < 0) return ENOTSUP;
                    pso = static_cast<NinpiaMTLComputePipelineState *>(_device->_blitT2B2DAPso[bidx]);
                }
                if (!pso) {
                    if (outErr) *outErr = @"depth/stencil T2B PSO missing";
                    return EIO;
                }
                gfx11_image2d_desc_t tdesc{};
                if (!ninpia_fill_ds_plane_desc(&tdesc, tex, dsUseStencil, rawFmt,
                                            absLevel, absSlice, 1u, /*isWrite=*/false)) {
                    return EINVAL;
                }
                NinpiaBlitExtParams ep{};
                ep.w = static_cast<uint32_t>(effW);
                ep.h = static_cast<uint32_t>(effH);
                ep.d = 1u;
                ep.bpr = static_cast<uint32_t>(dst_bpr);
                ep.bpi = static_cast<uint32_t>(dst_bpi);
                ep.sx = static_cast<uint32_t>(effOrigX);
                ep.sy = static_cast<uint32_t>(effOrigY);
                ep.sz = 0u;
                rc = ninpia_emit_blit_compute_dispatch_ex(
                    ctx, &cb, pso, ep, 8u, 8u, 1u,
                    (ep.w + 7u) / 8u, (ep.h + 7u) / 8u, 1u,
                    dstVa, dst_need, &tdesc, nullptr, blitAcq, blitStatePtr);
                if (rc != 0) return rc;
                ++bg.ib_op_count;
            } else if (tex->_swizzleMode != 0u) {
                if (dst_bpr > UINT32_MAX || (op->_texSize.depth > 1u && dst_bpi > UINT32_MAX)) {
                    if (outErr) *outErr = @"tiled copyFromTexture:toBuffer stride exceeds UINT32_MAX";
                    return ENOTSUP;
                }
                gfx11_color_format_t rawFmt = GFX11_FMT_R32_UINT;
                const int bidx = ninpia_bpe_to_blit_idx(tex->_bpe, &rawFmt);
                const uint64_t dstVa = ninpia_buf_gpu_va(buf, op->_dstOffset);
                if (bidx < 0 || (tex->_bpe >= 4u && ((dstVa & 3u) != 0u || (dst_bpr & 3u) != 0u ||
                                                     (op->_texSize.depth > 1u && (dst_bpi & 3u) != 0u)))) {
                    if (outErr) *outErr = @"tiled copyFromTexture:toBuffer unsupported alignment/bpe";
                    return ENOTSUP;
                }
                if (cb.cap_dw - cb.len_dw < 160u) {
                    rc = flush_ib(false);
                    if (rc != 0) return rc;
                    rc = ensure_ib();
                    if (rc != 0) return rc;
                }
                const bool isRoot2D = (!isBC &&
                                       tex->_textureType == MTLTextureType2D &&
                                       [tex ninpiaRootTotalSlices] == 1u &&
                                       tex->_rootMipmapLevelCount <= 1u &&
                                       absLevel == 0u && absSlice == 0u);
                if (isRoot2D) {
                    if (!ninpia_ensure_blit_kernels(_device) || !_device->_blitT2BPso[bidx]) {
                        if (outErr) *outErr = @"tiled copyFromTexture:toBuffer kernel unavailable";
                        return EIO;
                    }
                    NinpiaBlitComputeParams cp{};
                    cp.width = static_cast<uint32_t>(effW);
                    cp.height = static_cast<uint32_t>(effH);
                    cp.src_x = static_cast<uint32_t>(effOrigX);
                    cp.src_y = static_cast<uint32_t>(effOrigY);
                    cp.bpr = static_cast<uint32_t>(dst_bpr);
                    rc = ninpia_emit_blit_compute_dispatch(
                        ctx, &cb,
                        static_cast<NinpiaMTLComputePipelineState *>(_device->_blitT2BPso[bidx]),
                        cp, dstVa, dst_need,
                        tex, tex->_gpuVA, false, nullptr, 0u, false, rawFmt,
                        blitAcq, blitStatePtr);
                } else {
                    if (!ninpia_ensure_ext_blit_kernels(_device)) {
                        if (outErr) *outErr = @"ext tiled copyFromTexture:toBuffer kernels unavailable";
                        return EIO;
                    }
                    NinpiaMTLComputePipelineState *pso = nil;
                    gfx11_img_dim_t dim = GFX11_IMG_DIM_2D_ARRAY;
                    uint32_t tgX = 8u, tgY = 8u, tgZ = 1u;
                    uint32_t gridX = 1u, gridY = 1u, gridZ = 1u;
                    if (isBC) {
                        pso = static_cast<NinpiaMTLComputePipelineState *>(_device->_blitT2B2DAPso[bidx]);
                        dim = GFX11_IMG_DIM_2D_ARRAY;
                        tgX = 8u; tgY = 8u; tgZ = 1u;
                        gridX = (static_cast<uint32_t>(effW) + 7u) / 8u;
                        gridY = (static_cast<uint32_t>(effH) + 7u) / 8u;
                    } else if (tex->_textureType == MTLTextureType1D) {
                        pso = static_cast<NinpiaMTLComputePipelineState *>(_device->_blitT2B1DPso[bidx]);
                        dim = GFX11_IMG_DIM_1D;
                        tgX = 64u; tgY = 1u; tgZ = 1u;
                        gridX = (static_cast<uint32_t>(effW) + 63u) / 64u;
                    } else if (tex->_textureType == MTLTextureType1DArray) {
                        pso = static_cast<NinpiaMTLComputePipelineState *>(_device->_blitT2B1DAPso[bidx]);
                        dim = GFX11_IMG_DIM_1D_ARRAY;
                        tgX = 64u; tgY = 1u; tgZ = 1u;
                        gridX = (static_cast<uint32_t>(effW) + 63u) / 64u;
                    } else if (is3D) {
                        pso = static_cast<NinpiaMTLComputePipelineState *>(_device->_blitT2B3DPso[bidx]);
                        dim = GFX11_IMG_DIM_3D;
                        tgX = 8u; tgY = 4u; tgZ = 1u;
                        gridX = (static_cast<uint32_t>(effW) + 7u) / 8u;
                        gridY = (static_cast<uint32_t>(effH) + 3u) / 4u;
                        gridZ = static_cast<uint32_t>(op->_texSize.depth);
                    } else {
                        pso = static_cast<NinpiaMTLComputePipelineState *>(_device->_blitT2B2DAPso[bidx]);
                        dim = GFX11_IMG_DIM_2D_ARRAY;
                        tgX = 8u; tgY = 8u; tgZ = 1u;
                        gridX = (static_cast<uint32_t>(effW) + 7u) / 8u;
                        gridY = (static_cast<uint32_t>(effH) + 7u) / 8u;
                    }
                    if (!pso) {
                        if (outErr) *outErr = @"ext tiled copyFromTexture:toBuffer PSO missing";
                        return EIO;
                    }
                    gfx11_image2d_desc_t tdesc{};
                    if (isBC) {
                        if (!ninpia_fill_bc_nbc_tex_desc(_device, &tdesc, tex, absLevel, absSlice,
                                                      false, &rawFmt)) {
                            if (outErr) *outErr = @"BC NBC view computation failed for T2B";
                            return EIO;
                        }
                    } else {
                        ninpia_fill_ext_tex_desc(&tdesc, tex, dim, rawFmt, absLevel,
                                              is3D ? 0u : absSlice, 1u, false);
                    }
                    NinpiaBlitExtParams ep{};
                    ep.w = static_cast<uint32_t>(effW);
                    ep.h = static_cast<uint32_t>(effH);
                    ep.d = static_cast<uint32_t>(op->_texSize.depth);
                    ep.bpr = static_cast<uint32_t>(dst_bpr);
                    ep.bpi = static_cast<uint32_t>(dst_bpi);
                    ep.sx = static_cast<uint32_t>(effOrigX);
                    ep.sy = static_cast<uint32_t>(effOrigY);
                    ep.sz = is3D ? static_cast<uint32_t>(op->_srcOrigin.z) : 0u;
                    rc = ninpia_emit_blit_compute_dispatch_ex(
                        ctx, &cb, pso, ep, tgX, tgY, tgZ, gridX, gridY, gridZ,
                        dstVa, dst_need, &tdesc, nullptr, blitAcq, blitStatePtr);
                }
                if (rc != 0) return rc;
                ++bg.ib_op_count;
            } else {
                uint64_t src_base_va = tex->_gpuVA;
                uint64_t src_bpr = tex->_bytesPerRow;
                if (tex->_hasColorLayout && absLevel < NINPIA_COLOR_MAX_MIP_LEVELS && absLevel > 0u) {
                    const ninpia_color_mip_t &m = tex->_colorLayout.mips[absLevel];
                    uint64_t sOff = 0u;
                    if (!mul_u64_checked(absSlice, tex->_sliceBytes, &sOff) ||
                        !add_u64_checked([tex ninpiaRootGpuVA], sOff, &src_base_va) ||
                        !add_u64_checked(src_base_va, m.offset, &src_base_va)) {
                        return EINVAL;
                    }
                    if (m.pitch_pixels) src_bpr = static_cast<uint64_t>(m.pitch_pixels) * tex->_bpe;
                } else {
                    uint64_t sOff = 0u;
                    if (!mul_u64_checked(op->_srcSlice, tex->_sliceBytes, &sOff) ||
                        !add_u64_checked(tex->_gpuVA, sOff, &src_base_va)) {
                        return EINVAL;
                    }
                }
                const NSUInteger mipEffW = isBC ? ((mipW + 3u) / 4u) : mipW;
                const NSUInteger mipEffH = isBC ? ((mipH + 3u) / 4u) : mipH;
                const uint64_t src_slice_stride = is3D ? (static_cast<uint64_t>(mipEffH) * src_bpr) : tex->_sliceBytes;
                if (effOrigX == 0u && effOrigY == 0u && op->_srcOrigin.z == 0u &&
                    effW == mipEffW && src_bpr == dst_bpr &&
                    (!is3D || op->_texSize.depth == 1u ||
                     (effH == mipEffH && dst_bpi == src_slice_stride))) {
                    rc = prepare_for_dma();
                    if (rc != 0) return rc;
                    const uint64_t dst_va = ninpia_buf_gpu_va(buf, op->_dstOffset);
                    rc = ctx.dma_copy_chunked(&cb, &ib_va, dst_va, src_base_va, dst_need);
                    finish_dma();
                    if (rc != 0) return rc;
                } else {
                    rc = prepare_for_dma();
                    if (rc != 0) return rc;
                    for (NSUInteger z = 0u; z < op->_texSize.depth; ++z) {
                        const uint64_t z_src_off =
                            is3D ? (static_cast<uint64_t>(op->_srcOrigin.z + z) * src_slice_stride) : 0u;
                        const uint64_t z_dst_off = static_cast<uint64_t>(z) * dst_bpi;
                        for (NSUInteger y = 0u; y < effH; ++y) {
                            const uint64_t src_va =
                                src_base_va + z_src_off +
                                static_cast<uint64_t>(effOrigY + y) * src_bpr +
                                static_cast<uint64_t>(effOrigX) * tex->_bpe;
                            const uint64_t dst_va =
                                ninpia_buf_gpu_va(buf, op->_dstOffset) + z_dst_off +
                                static_cast<uint64_t>(y) * dst_bpr;
                            rc = ctx.dma_copy_chunked(&cb, &ib_va, dst_va, src_va, row_bytes);
                            if (rc != 0) return rc;
                        }
                    }
                    finish_dma();
                }
                ++bg.ib_op_count;
            }
            break;
        }

        case NinpiaBlitOpCopyBufToTex: {
            if (op->_texSize.width == 0u || op->_texSize.height == 0u || op->_texSize.depth == 0u) {
                break;
            }
            NinpiaMTLBuffer *buf = op->_srcBuf;
            NinpiaMTLTexture *tex = op->_dstTex;
            if (!buf || !buf->_bo || !tex || tex->_gpuVA == 0u || tex->_bpe == 0u) {
                if (outErr) *outErr = @"blit copyFromBuffer:toTexture missing resource";
                return EINVAL;
            }
            if (tex->_textureType == MTLTextureType2DMultisample) {
                if (outErr) *outErr = @"blit copyFromBuffer:toTexture unsupported on MSAA texture";
                return ENOTSUP;
            }
            const NSUInteger numLevels = tex->_mipmapLevelCount ? tex->_mipmapLevelCount : 1u;
            if (op->_dstLevel >= numLevels) {
                if (outErr) *outErr = @"blit copyFromBuffer:toTexture destination level out of bounds";
                return EINVAL;
            }
            const bool is3D = (tex->_textureType == MTLTextureType3D);
            const bool isBC = tex->_isBC ? true : false;
            const bool isDS = tex->_isDepthStencil ? true : false;
            const NSUInteger mipW = [tex ninpiaMipWidth:op->_dstLevel];
            const NSUInteger mipH = [tex ninpiaMipHeight:op->_dstLevel];
            const NSUInteger mipD = [tex ninpiaMipDepth:op->_dstLevel];
            if (isBC && ((op->_dstOrigin.x & 3u) != 0u || (op->_dstOrigin.y & 3u) != 0u)) {
                if (outErr) *outErr = @"blit BC copyFromBuffer:toTexture origin must be 4x4 aligned";
                return EINVAL;
            }
            bool dsUseStencil = false;
            bool dsUseD24 = false;
            uint64_t elemBytes = tex->_bpe;
            if (isDS) {
                dsUseStencil = ((op->_options & MTLBlitOptionStencilFromDepthStencil) != 0u) ||
                               tex->_isStencilView ||
                               (tex->_pixelFormat == MTLPixelFormatStencil8);
                if (dsUseStencil) {
                    if (tex->_dsLayout.s_format == 0u || tex->_sGpuVA == 0u) {
                        if (outErr) *outErr = @"blit stencil copyFromBuffer:toTexture missing stencil plane";
                        return EINVAL;
                    }
                    elemBytes = 1u;
                } else {
                    if (tex->_dsLayout.z_format == 0u || tex->_zGpuVA == 0u) {
                        if (outErr) *outErr = @"blit depth copyFromBuffer:toTexture missing depth plane";
                        return EINVAL;
                    }
                    dsUseD24 = (tex->_pixelFormat == MTLPixelFormatDepth24Unorm_Stencil8);
                    elemBytes = (tex->_dsLayout.z_format == GFX11_DB_Z_16) ? 2u : 4u;
                }
            }
            const NSUInteger effOrigX = isBC ? (op->_dstOrigin.x / 4u) : op->_dstOrigin.x;
            const NSUInteger effOrigY = isBC ? (op->_dstOrigin.y / 4u) : op->_dstOrigin.y;
            const NSUInteger effW = isBC ? ((op->_texSize.width + 3u) / 4u) : op->_texSize.width;
            const NSUInteger effH = isBC ? ((op->_texSize.height + 3u) / 4u) : op->_texSize.height;
            uint64_t ox_end = 0u, oy_end = 0u, oz_end = 0u, row_bytes = 0u;
            if (!add_u64_checked(op->_dstOrigin.x, op->_texSize.width, &ox_end) || ox_end > mipW ||
                !add_u64_checked(op->_dstOrigin.y, op->_texSize.height, &oy_end) || oy_end > mipH ||
                !mul_u64_checked(effW, elemBytes, &row_bytes)) {
                if (outErr) *outErr = @"blit copyFromBuffer:toTexture texture bounds invalid";
                return EINVAL;
            }
            if (is3D) {
                if (op->_dstSlice != 0u ||
                    !add_u64_checked(op->_dstOrigin.z, op->_texSize.depth, &oz_end) || oz_end > mipD) {
                    if (outErr) *outErr = @"blit copyFromBuffer:toTexture 3D z bounds invalid";
                    return EINVAL;
                }
            } else {
                if (op->_dstOrigin.z != 0u || op->_texSize.depth != 1u ||
                    op->_dstSlice >= [tex ninpiaTotalSlices]) {
                    if (outErr) *outErr = @"blit copyFromBuffer:toTexture destination slice out of bounds";
                    return EINVAL;
                }
            }
            const uint64_t src_bpr = (op->_srcBPR > 0u) ? op->_srcBPR : row_bytes;
            if (src_bpr < row_bytes) {
                if (outErr) *outErr = @"blit sourceBytesPerRow < row bytes";
                return EINVAL;
            }
            uint64_t span_rows = 0u, slice_need = 0u;
            if (!mul_u64_checked(effH - 1u, src_bpr, &span_rows) ||
                !add_u64_checked(span_rows, row_bytes, &slice_need)) {
                if (outErr) *outErr = @"blit copyFromBuffer:toTexture slice size overflow";
                return EINVAL;
            }
            const uint64_t src_bpi = (op->_srcBPI > 0u) ? op->_srcBPI : slice_need;
            if (op->_texSize.depth > 1u && src_bpi < slice_need) {
                if (outErr) *outErr = @"blit sourceBytesPerImage < image bytes";
                return EINVAL;
            }
            uint64_t src_need = 0u, src_end = 0u;
            if (!mul_u64_checked(op->_texSize.depth - 1u, src_bpi, &src_need) ||
                !add_u64_checked(src_need, slice_need, &src_need) ||
                !add_u64_checked(op->_srcOffset, src_need, &src_end) ||
                src_end > buf->_length) {
                if (outErr) *outErr = @"blit copyFromBuffer:toTexture source buffer overflow";
                return EINVAL;
            }

            rc = ensure_ib();
            if (rc != 0) return rc;

            const NSUInteger absLevel = tex->_baseMipLevel + op->_dstLevel;
            const NSUInteger absSlice = tex->_baseArraySlice + op->_dstSlice;
            if (ninpia_diag_level() >= 3 &&
                (ninpia_diag_level() >= 4 || op->_texSize.width >= 400u || op->_texSize.height >= 400u ||
                 tex->_width >= 400u || tex->_height >= 400u) &&
                ninpia_diag3_budget_take()) {
                ninpia_diag_log("blit B2T bpr=%llu off=%lu -> tex=%p(res=%llu %lux%lu fmt=%lu swz=%u dcc=%d io=%d/%d) o=(%lu,%lu) sz=%lux%lu lvl=%lu sl=%lu",
                             (unsigned long long)src_bpr, (unsigned long)op->_srcOffset,
                             (__bridge const void *)tex, (unsigned long long)tex->_resId,
                             (unsigned long)tex->_width, (unsigned long)tex->_height,
                             (unsigned long)tex->_pixelFormat, tex->_swizzleMode,
                             (int)tex->_dccEnabled,
                             (int)(tex->_iosurface != nullptr), (int)tex->_iosurfaceShadow,
                             (unsigned long)op->_dstOrigin.x, (unsigned long)op->_dstOrigin.y,
                             (unsigned long)op->_texSize.width, (unsigned long)op->_texSize.height,
                             (unsigned long)absLevel, (unsigned long)absSlice);
            }

            if (isDS) {
                if (src_bpr > UINT32_MAX) {
                    if (outErr) *outErr = @"depth/stencil copyFromBuffer:toTexture stride exceeds UINT32_MAX";
                    return ENOTSUP;
                }
                const uint64_t srcVa = ninpia_buf_gpu_va(buf, op->_srcOffset);
                if (elemBytes >= 4u && ((srcVa & 3u) != 0u || (src_bpr & 3u) != 0u)) {
                    if (outErr) *outErr = @"depth/stencil copyFromBuffer:toTexture requires 4B alignment";
                    return ENOTSUP;
                }
                const bool partialHtileWrite =
                    (!dsUseStencil && tex->_htileEnabled && tex->_htileVA != 0ull &&
                     [tex ninpiaSyncRoot]->_htileInitialized &&
                     (effOrigX != 0u || effOrigY != 0u || effW != mipW || effH != mipH));
                if (partialHtileWrite) {
                    rc = flush_ib(false);
                    if (rc != 0) return rc;
                    rc = ninpia_emit_htile_decompress(_device, ctx, tex, outErr);
                    if (rc != 0) return rc;
                    rc = ensure_ib();
                    if (rc != 0) return rc;
                }
                if (!ninpia_ensure_ext_blit_kernels(_device)) {
                    if (outErr) *outErr = @"ext blit kernels unavailable for depth/stencil B2T";
                    return EIO;
                }
                if (cb.cap_dw - cb.len_dw < 160u) {
                    rc = flush_ib(false);
                    if (rc != 0) return rc;
                    rc = ensure_ib();
                    if (rc != 0) return rc;
                }
                gfx11_color_format_t rawFmt = GFX11_FMT_R32_UINT;
                NinpiaMTLComputePipelineState *pso = nil;
                if (dsUseD24) {
                    rawFmt = GFX11_FMT_R32_FLOAT;
                    pso = static_cast<NinpiaMTLComputePipelineState *>(ninpia_get_ext_aux_pso(_device, @"b2t_d24_2da"));
                } else {
                    const int bidx = ninpia_bpe_to_blit_idx(elemBytes, &rawFmt);
                    if (bidx < 0) return ENOTSUP;
                    pso = static_cast<NinpiaMTLComputePipelineState *>(_device->_blitB2T2DAPso[bidx]);
                }
                if (!pso) {
                    if (outErr) *outErr = @"depth/stencil B2T PSO missing";
                    return EIO;
                }
                gfx11_image2d_desc_t tdesc{};
                if (!ninpia_fill_ds_plane_desc(&tdesc, tex, dsUseStencil, rawFmt,
                                            absLevel, absSlice, 1u, /*isWrite=*/true)) {
                    return EINVAL;
                }
                NinpiaBlitExtParams ep{};
                ep.w = static_cast<uint32_t>(effW);
                ep.h = static_cast<uint32_t>(effH);
                ep.d = 1u;
                ep.bpr = static_cast<uint32_t>(src_bpr);
                ep.bpi = static_cast<uint32_t>(src_bpi);
                ep.dx = static_cast<uint32_t>(effOrigX);
                ep.dy = static_cast<uint32_t>(effOrigY);
                ep.dz = 0u;
                rc = ninpia_emit_blit_compute_dispatch_ex(
                    ctx, &cb, pso, ep, 8u, 8u, 1u,
                    (ep.w + 7u) / 8u, (ep.h + 7u) / 8u, 1u,
                    srcVa, src_need, &tdesc, nullptr, blitAcq, blitStatePtr);
                if (rc != 0) return rc;
                if (!dsUseStencil && tex->_htileEnabled && tex->_htileVA != 0ull) {
                    rc = prepare_for_dma();
                    if (rc != 0) return rc;
                    rc = ctx.dma_fill_chunked(&cb, &ib_va, NINPIA_AMDGPU_HW_IP_GFX,
                                              tex->_htileVA, NINPIA_HTILE_Z_UNCOMPRESSED,
                                              tex->_htileSize);
                    finish_dma();
                    if (rc != 0) return rc;
                    int ercH = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
                    if (ercH != 0) return -ercH;
                    bg.bst.dma_dirty = false;
                    bg.bst.compute_dirty_l2 = false;
                    [tex ninpiaSyncRoot]->_htileInitialized = YES;
                }
                ++bg.ib_op_count;
            } else if (tex->_swizzleMode != 0u) {
                if (src_bpr > UINT32_MAX || (op->_texSize.depth > 1u && src_bpi > UINT32_MAX)) {
                    if (outErr) *outErr = @"tiled copyFromBuffer:toTexture stride exceeds UINT32_MAX";
                    return ENOTSUP;
                }
                gfx11_color_format_t rawFmt = GFX11_FMT_R32_UINT;
                const int bidx = ninpia_bpe_to_blit_idx(tex->_bpe, &rawFmt);
                const uint64_t srcVa = ninpia_buf_gpu_va(buf, op->_srcOffset);
                if (bidx < 0 || (tex->_bpe >= 4u && ((srcVa & 3u) != 0u || (src_bpr & 3u) != 0u ||
                                                     (op->_texSize.depth > 1u && (src_bpi & 3u) != 0u)))) {
                    if (outErr) *outErr = @"tiled copyFromBuffer:toTexture unsupported alignment/bpe";
                    return ENOTSUP;
                }
                if (cb.cap_dw - cb.len_dw < 160u) {
                    rc = flush_ib(false);
                    if (rc != 0) return rc;
                    rc = ensure_ib();
                    if (rc != 0) return rc;
                }
                const bool isRoot2D = (!isBC &&
                                       tex->_textureType == MTLTextureType2D &&
                                       [tex ninpiaRootTotalSlices] == 1u &&
                                       tex->_rootMipmapLevelCount <= 1u &&
                                       absLevel == 0u && absSlice == 0u);
                if (isRoot2D) {
                    if (!ninpia_ensure_blit_kernels(_device) || !_device->_blitB2TPso[bidx]) {
                        if (outErr) *outErr = @"tiled copyFromBuffer:toTexture kernel unavailable";
                        return EIO;
                    }
                    NinpiaBlitComputeParams cp{};
                    cp.width = static_cast<uint32_t>(effW);
                    cp.height = static_cast<uint32_t>(effH);
                    cp.dst_x = static_cast<uint32_t>(effOrigX);
                    cp.dst_y = static_cast<uint32_t>(effOrigY);
                    cp.bpr = static_cast<uint32_t>(src_bpr);
                    rc = ninpia_emit_blit_compute_dispatch(
                        ctx, &cb,
                        static_cast<NinpiaMTLComputePipelineState *>(_device->_blitB2TPso[bidx]),
                        cp, srcVa, src_need,
                        tex, tex->_gpuVA, true, nullptr, 0u, false, rawFmt,
                        blitAcq, blitStatePtr);
                } else {
                    if (!ninpia_ensure_ext_blit_kernels(_device)) {
                        if (outErr) *outErr = @"ext tiled copyFromBuffer:toTexture kernels unavailable";
                        return EIO;
                    }
                    NinpiaMTLComputePipelineState *pso = nil;
                    gfx11_img_dim_t dim = GFX11_IMG_DIM_2D_ARRAY;
                    uint32_t tgX = 8u, tgY = 8u, tgZ = 1u;
                    uint32_t gridX = 1u, gridY = 1u, gridZ = 1u;
                    if (isBC) {
                        pso = static_cast<NinpiaMTLComputePipelineState *>(_device->_blitB2T2DAPso[bidx]);
                        dim = GFX11_IMG_DIM_2D_ARRAY;
                        tgX = 8u; tgY = 8u; tgZ = 1u;
                        gridX = (static_cast<uint32_t>(effW) + 7u) / 8u;
                        gridY = (static_cast<uint32_t>(effH) + 7u) / 8u;
                    } else if (tex->_textureType == MTLTextureType1D) {
                        pso = static_cast<NinpiaMTLComputePipelineState *>(_device->_blitB2T1DPso[bidx]);
                        dim = GFX11_IMG_DIM_1D;
                        tgX = 64u; tgY = 1u; tgZ = 1u;
                        gridX = (static_cast<uint32_t>(effW) + 63u) / 64u;
                    } else if (tex->_textureType == MTLTextureType1DArray) {
                        pso = static_cast<NinpiaMTLComputePipelineState *>(_device->_blitB2T1DAPso[bidx]);
                        dim = GFX11_IMG_DIM_1D_ARRAY;
                        tgX = 64u; tgY = 1u; tgZ = 1u;
                        gridX = (static_cast<uint32_t>(effW) + 63u) / 64u;
                    } else if (is3D) {
                        pso = static_cast<NinpiaMTLComputePipelineState *>(_device->_blitB2T3DPso[bidx]);
                        dim = GFX11_IMG_DIM_3D;
                        tgX = 8u; tgY = 4u; tgZ = 1u;
                        gridX = (static_cast<uint32_t>(effW) + 7u) / 8u;
                        gridY = (static_cast<uint32_t>(effH) + 3u) / 4u;
                        gridZ = static_cast<uint32_t>(op->_texSize.depth);
                    } else {
                        pso = static_cast<NinpiaMTLComputePipelineState *>(_device->_blitB2T2DAPso[bidx]);
                        dim = GFX11_IMG_DIM_2D_ARRAY;
                        tgX = 8u; tgY = 8u; tgZ = 1u;
                        gridX = (static_cast<uint32_t>(effW) + 7u) / 8u;
                        gridY = (static_cast<uint32_t>(effH) + 7u) / 8u;
                    }
                    if (!pso) {
                        if (outErr) *outErr = @"ext tiled copyFromBuffer:toTexture PSO missing";
                        return EIO;
                    }
                    gfx11_image2d_desc_t tdesc{};
                    if (isBC) {
                        if (!ninpia_fill_bc_nbc_tex_desc(_device, &tdesc, tex, absLevel, absSlice,
                                                      true, &rawFmt)) {
                            if (outErr) *outErr = @"BC NBC view computation failed for B2T";
                            return EIO;
                        }
                    } else {
                        ninpia_fill_ext_tex_desc(&tdesc, tex, dim, rawFmt, absLevel,
                                              is3D ? 0u : absSlice, 1u, true);
                    }
                    NinpiaBlitExtParams ep{};
                    ep.w = static_cast<uint32_t>(effW);
                    ep.h = static_cast<uint32_t>(effH);
                    ep.d = static_cast<uint32_t>(op->_texSize.depth);
                    ep.bpr = static_cast<uint32_t>(src_bpr);
                    ep.bpi = static_cast<uint32_t>(src_bpi);
                    ep.dx = static_cast<uint32_t>(effOrigX);
                    ep.dy = static_cast<uint32_t>(effOrigY);
                    ep.dz = is3D ? static_cast<uint32_t>(op->_dstOrigin.z) : 0u;
                    rc = ninpia_emit_blit_compute_dispatch_ex(
                        ctx, &cb, pso, ep, tgX, tgY, tgZ, gridX, gridY, gridZ,
                        srcVa, src_need, &tdesc, nullptr, blitAcq, blitStatePtr);
                }
                if (rc != 0) return rc;
                ++bg.ib_op_count;
            } else {
                uint64_t dst_base_va = tex->_gpuVA;
                uint64_t dst_bpr = tex->_bytesPerRow;
                if (tex->_hasColorLayout && absLevel < NINPIA_COLOR_MAX_MIP_LEVELS && absLevel > 0u) {
                    const ninpia_color_mip_t &m = tex->_colorLayout.mips[absLevel];
                    uint64_t dOff = 0u;
                    if (!mul_u64_checked(absSlice, tex->_sliceBytes, &dOff) ||
                        !add_u64_checked([tex ninpiaRootGpuVA], dOff, &dst_base_va) ||
                        !add_u64_checked(dst_base_va, m.offset, &dst_base_va)) {
                        return EINVAL;
                    }
                    if (m.pitch_pixels) dst_bpr = static_cast<uint64_t>(m.pitch_pixels) * tex->_bpe;
                } else {
                    uint64_t dOff = 0u;
                    if (!mul_u64_checked(op->_dstSlice, tex->_sliceBytes, &dOff) ||
                        !add_u64_checked(tex->_gpuVA, dOff, &dst_base_va)) {
                        return EINVAL;
                    }
                }
                const NSUInteger mipEffW = isBC ? ((mipW + 3u) / 4u) : mipW;
                const NSUInteger mipEffH = isBC ? ((mipH + 3u) / 4u) : mipH;
                const uint64_t dst_slice_stride = is3D ? (static_cast<uint64_t>(mipEffH) * dst_bpr) : tex->_sliceBytes;
                if (effOrigX == 0u && effOrigY == 0u && op->_dstOrigin.z == 0u &&
                    effW == mipEffW && src_bpr == dst_bpr &&
                    (!is3D || op->_texSize.depth == 1u ||
                     (effH == mipEffH && src_bpi == dst_slice_stride))) {
                    rc = prepare_for_dma();
                    if (rc != 0) return rc;
                    const uint64_t src_va = ninpia_buf_gpu_va(buf, op->_srcOffset);
                    rc = ctx.dma_copy_chunked(&cb, &ib_va, dst_base_va, src_va, src_need);
                    finish_dma();
                    if (rc != 0) return rc;
                } else {
                    rc = prepare_for_dma();
                    if (rc != 0) return rc;
                    for (NSUInteger z = 0u; z < op->_texSize.depth; ++z) {
                        const uint64_t z_src_off = static_cast<uint64_t>(z) * src_bpi;
                        const uint64_t z_dst_off =
                            is3D ? (static_cast<uint64_t>(op->_dstOrigin.z + z) * dst_slice_stride) : 0u;
                        for (NSUInteger y = 0u; y < effH; ++y) {
                            const uint64_t src_va =
                                ninpia_buf_gpu_va(buf, op->_srcOffset) + z_src_off +
                                static_cast<uint64_t>(y) * src_bpr;
                            const uint64_t dst_va =
                                dst_base_va + z_dst_off +
                                static_cast<uint64_t>(effOrigY + y) * dst_bpr +
                                static_cast<uint64_t>(effOrigX) * tex->_bpe;
                            rc = ctx.dma_copy_chunked(&cb, &ib_va, dst_va, src_va, row_bytes);
                            if (rc != 0) return rc;
                        }
                    }
                    finish_dma();
                }
                ++bg.ib_op_count;
            }
            break;
        }

        case NinpiaBlitOpCopyTexToTex: {
            if (op->_sliceCount == 0u || op->_levelCount == 0u) {
                break;
            }
            NinpiaMTLTexture *src = op->_srcTex;
            NinpiaMTLTexture *dst = op->_dstTex;
            if (!src || src->_gpuVA == 0u || !dst || dst->_gpuVA == 0u ||
                src->_bpe == 0u || src->_bpe != dst->_bpe) {
                if (outErr) *outErr = @"blit copyFromTexture:toTexture invalid/mismatched textures";
                return EINVAL;
            }
            if ((src->_isDepthStencil != dst->_isDepthStencil) ||
                (src->_isBC != dst->_isBC) ||
                ((src->_sampleCount ?: 1u) != (dst->_sampleCount ?: 1u))) {
                if (outErr) *outErr = @"blit copyFromTexture:toTexture incompatible depth/BC/sampleCount";
                return ENOTSUP;
            }
            const bool isDS = src->_isDepthStencil ? true : false;
            const bool isBC = src->_isBC ? true : false;
            const bool isMsaa = ((src->_sampleCount ?: 1u) > 1u);
            if (isMsaa) {
                const MTLSize sz = op->_isWholeMipCopy
                                       ? MTLSizeMake(src->_width, src->_height, 1u)
                                       : op->_texSize;
                if (op->_srcOrigin.x != 0u || op->_srcOrigin.y != 0u || op->_srcOrigin.z != 0u ||
                    op->_dstOrigin.x != 0u || op->_dstOrigin.y != 0u || op->_dstOrigin.z != 0u ||
                    sz.width != src->_width || sz.height != src->_height ||
                    src->_width != dst->_width || src->_height != dst->_height ||
                    src->_swizzleMode != dst->_swizzleMode ||
                    src->_dccEnabled || dst->_dccEnabled) {
                    if (outErr) *outErr = @"blit MSAA copyFromTexture:toTexture requires matching full-surface layout";
                    return ENOTSUP;
                }
                if (isDS) {
                    if (src->_dsLayout.z_format != dst->_dsLayout.z_format ||
                        src->_dsLayout.s_format != dst->_dsLayout.s_format) {
                        if (outErr) *outErr = @"blit MSAA depth/stencil format mismatch";
                        return ENOTSUP;
                    }
                    if (src->_htileEnabled && src->_htileVA != 0ull &&
                        [src ninpiaSyncRoot]->_htileInitialized) {
                        rc = flush_ib(false);
                        if (rc != 0) return rc;
                        rc = ninpia_emit_htile_decompress(_device, ctx, src, outErr);
                        if (rc != 0) return rc;
                    }
                }
                rc = prepare_for_dma();
                if (rc != 0) return rc;
                if (isDS) {
                    if (src->_dsLayout.z_format && src->_dsLayout.z_size > 0u) {
                        rc = ctx.dma_copy_chunked(&cb, &ib_va, dst->_zGpuVA, src->_zGpuVA, src->_dsLayout.z_size);
                        if (rc != 0) return rc;
                        if (dst->_htileEnabled && dst->_htileVA != 0ull) {
                            rc = ctx.dma_fill_chunked(&cb, &ib_va, NINPIA_AMDGPU_HW_IP_GFX,
                                                      dst->_htileVA, NINPIA_HTILE_Z_UNCOMPRESSED,
                                                      dst->_htileSize);
                            if (rc != 0) return rc;
                            [dst ninpiaSyncRoot]->_htileInitialized = YES;
                        }
                    }
                    if (src->_dsLayout.s_format && src->_dsLayout.s_size > 0u) {
                        rc = ctx.dma_copy_chunked(&cb, &ib_va, dst->_sGpuVA, src->_sGpuVA, src->_dsLayout.s_size);
                        if (rc != 0) return rc;
                    }
                } else {
                    const uint64_t copySz = src->_hasColorLayout ? src->_colorLayout.surf_size : src->_sliceBytes;
                    if (copySz == 0u) return EINVAL;
                    rc = ctx.dma_copy_chunked(&cb, &ib_va, dst->_gpuVA, src->_gpuVA, copySz);
                    if (rc != 0) return rc;
                }
                finish_dma();
                int erc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
                if (erc != 0) return -erc;
                bg.bst.dma_dirty = false;
                bg.bst.compute_dirty_l2 = false;
                ++bg.ib_op_count;
                break;
            }
            const NSUInteger srcNumLevels = src->_mipmapLevelCount ? src->_mipmapLevelCount : 1u;
            const NSUInteger dstNumLevels = dst->_mipmapLevelCount ? dst->_mipmapLevelCount : 1u;
            if (op->_srcLevel >= srcNumLevels || op->_levelCount > srcNumLevels - op->_srcLevel ||
                op->_dstLevel >= dstNumLevels || op->_levelCount > dstNumLevels - op->_dstLevel) {
                if (outErr) *outErr = @"blit copyFromTexture:toTexture level range out of bounds";
                return EINVAL;
            }
            const bool srcIs3D = (src->_textureType == MTLTextureType3D);
            const bool dstIs3D = (dst->_textureType == MTLTextureType3D);
            if (srcIs3D != dstIs3D) {
                if (outErr) *outErr = @"blit copyFromTexture:toTexture 3D/non-3D mismatch";
                return ENOTSUP;
            }
            const NSUInteger sliceCount = op->_sliceCount;
            if (!srcIs3D &&
                (op->_srcSlice >= [src ninpiaTotalSlices] || sliceCount > [src ninpiaTotalSlices] - op->_srcSlice ||
                 op->_dstSlice >= [dst ninpiaTotalSlices] || sliceCount > [dst ninpiaTotalSlices] - op->_dstSlice)) {
                if (outErr) *outErr = @"blit copyFromTexture:toTexture slice range out of bounds";
                return EINVAL;
            }

            rc = ensure_ib();
            if (rc != 0) return rc;

            for (NSUInteger l = 0u; l < op->_levelCount; ++l) {
                const NSUInteger sLvl = op->_srcLevel + l;
                const NSUInteger dLvl = op->_dstLevel + l;
                const NSUInteger sMipW = [src ninpiaMipWidth:sLvl];
                const NSUInteger sMipH = [src ninpiaMipHeight:sLvl];
                const NSUInteger sMipD = [src ninpiaMipDepth:sLvl];
                const NSUInteger dMipW = [dst ninpiaMipWidth:dLvl];
                const NSUInteger dMipH = [dst ninpiaMipHeight:dLvl];
                const NSUInteger dMipD = [dst ninpiaMipDepth:dLvl];
                const MTLSize sz = op->_isWholeMipCopy
                                       ? MTLSizeMake(sMipW, sMipH, sMipD)
                                       : op->_texSize;
                if (ninpia_diag_level() >= 3 &&
                    (ninpia_diag_level() >= 4 || sz.width >= 400u || sz.height >= 400u ||
                     src->_width >= 400u || dst->_width >= 400u) &&
                    ninpia_diag3_budget_take()) {
                    ninpia_diag_log("blit T2T src=%p(res=%llu %lux%lu fmt=%lu swz=%u dcc=%d io=%d/%d bpr=%lu)@(%lu,%lu) -> dst=%p(res=%llu %lux%lu fmt=%lu swz=%u dcc=%d io=%d/%d bpr=%lu)@(%lu,%lu) sz=%lux%lu lvl=%lu->%lu",
                                 (__bridge const void *)src, (unsigned long long)src->_resId,
                                 (unsigned long)src->_width, (unsigned long)src->_height,
                                 (unsigned long)src->_pixelFormat, src->_swizzleMode,
                                 (int)src->_dccEnabled,
                                 (int)(src->_iosurface != nullptr), (int)src->_iosurfaceShadow,
                                 (unsigned long)src->_bytesPerRow,
                                 (unsigned long)op->_srcOrigin.x, (unsigned long)op->_srcOrigin.y,
                                 (__bridge const void *)dst, (unsigned long long)dst->_resId,
                                 (unsigned long)dst->_width, (unsigned long)dst->_height,
                                 (unsigned long)dst->_pixelFormat, dst->_swizzleMode,
                                 (int)dst->_dccEnabled,
                                 (int)(dst->_iosurface != nullptr), (int)dst->_iosurfaceShadow,
                                 (unsigned long)dst->_bytesPerRow,
                                 (unsigned long)op->_dstOrigin.x, (unsigned long)op->_dstOrigin.y,
                                 (unsigned long)sz.width, (unsigned long)sz.height,
                                 (unsigned long)sLvl, (unsigned long)dLvl);
                }
                if (sz.width == 0u || sz.height == 0u || sz.depth == 0u) {
                    continue;
                }
                if (isBC && ((op->_srcOrigin.x & 3u) != 0u || (op->_srcOrigin.y & 3u) != 0u ||
                             (op->_dstOrigin.x & 3u) != 0u || (op->_dstOrigin.y & 3u) != 0u)) {
                    if (outErr) *outErr = @"blit BC copyFromTexture:toTexture origin must be 4x4 aligned";
                    return EINVAL;
                }
                const NSUInteger effSX = isBC ? (op->_srcOrigin.x / 4u) : op->_srcOrigin.x;
                const NSUInteger effSY = isBC ? (op->_srcOrigin.y / 4u) : op->_srcOrigin.y;
                const NSUInteger effDX = isBC ? (op->_dstOrigin.x / 4u) : op->_dstOrigin.x;
                const NSUInteger effDY = isBC ? (op->_dstOrigin.y / 4u) : op->_dstOrigin.y;
                const NSUInteger effW = isBC ? ((sz.width + 3u) / 4u) : sz.width;
                const NSUInteger effH = isBC ? ((sz.height + 3u) / 4u) : sz.height;
                uint64_t sx_end = 0u, sy_end = 0u, dx_end = 0u, dy_end = 0u, row_bytes = 0u;
                if (!add_u64_checked(op->_srcOrigin.x, sz.width, &sx_end) || sx_end > sMipW ||
                    !add_u64_checked(op->_srcOrigin.y, sz.height, &sy_end) || sy_end > sMipH ||
                    !add_u64_checked(op->_dstOrigin.x, sz.width, &dx_end) || dx_end > dMipW ||
                    !add_u64_checked(op->_dstOrigin.y, sz.height, &dy_end) || dy_end > dMipH ||
                    !mul_u64_checked(effW, src->_bpe, &row_bytes)) {
                    if (outErr) *outErr = @"blit copyFromTexture:toTexture out of bounds";
                    return EINVAL;
                }
                if (srcIs3D) {
                    uint64_t sz_end = 0u, dz_end = 0u;
                    if (!add_u64_checked(op->_srcOrigin.z, sz.depth, &sz_end) || sz_end > sMipD ||
                        !add_u64_checked(op->_dstOrigin.z, sz.depth, &dz_end) || dz_end > dMipD) {
                        if (outErr) *outErr = @"blit copyFromTexture:toTexture 3D z out of bounds";
                        return EINVAL;
                    }
                }
                const NSUInteger absSLvl = src->_baseMipLevel + sLvl;
                const NSUInteger absDLvl = dst->_baseMipLevel + dLvl;
                const bool useGpuT2T = (isDS || src->_swizzleMode != 0u || dst->_swizzleMode != 0u ||
                                        srcIs3D || src->_textureType == MTLTextureType1D ||
                                        src->_textureType == MTLTextureType1DArray ||
                                        dst->_textureType == MTLTextureType1D ||
                                        dst->_textureType == MTLTextureType1DArray);

                /* M13D: Batch multi-slice tiled 2DArray/Cube/CubeArray/1DArray T2T into ONE
                 * parallel compute dispatch (gridZ/gridY = sliceCount) instead of serializing
                 * N dispatches + N CS_PARTIAL_FLUSH drains when src/dst slice ranges are disjoint. */
                const bool canBatchSlices =
                    (coalesce && !isDS && !isBC && !srcIs3D && sliceCount > 1u &&
                     src->_swizzleMode != 0u && dst->_swizzleMode != 0u &&
                     src->_textureType != MTLTextureType1D &&
                     dst->_textureType != MTLTextureType1D);
                const NSUInteger absSSlice0 = src->_baseArraySlice + op->_srcSlice;
                const NSUInteger absDSlice0 = dst->_baseArraySlice + op->_dstSlice;
                const bool slicesDisjoint =
                    ([src ninpiaSyncRoot] != [dst ninpiaSyncRoot]) ||
                    (absSLvl != absDLvl) ||
                    (absSSlice0 + sliceCount <= absDSlice0) ||
                    (absDSlice0 + sliceCount <= absSSlice0);
                if (canBatchSlices && slicesDisjoint) {
                    gfx11_color_format_t rawFmt = GFX11_FMT_R32_UINT;
                    const int bidx = ninpia_bpe_to_blit_idx(src->_bpe, &rawFmt);
                    if (bidx < 0) {
                        if (outErr) *outErr = @"tiled copyFromTexture:toTexture unsupported bpe";
                        return ENOTSUP;
                    }
                    if (!ninpia_ensure_ext_blit_kernels(_device)) {
                        if (outErr) *outErr = @"ext tiled copyFromTexture:toTexture kernels unavailable";
                        return EIO;
                    }
                    if (cb.cap_dw - cb.len_dw < 160u) {
                        rc = flush_ib(false);
                        if (rc != 0) return rc;
                        rc = ensure_ib();
                        if (rc != 0) return rc;
                    }
                    const bool is1DA = (src->_textureType == MTLTextureType1DArray ||
                                        dst->_textureType == MTLTextureType1DArray);
                    const gfx11_img_dim_t dim = is1DA ? GFX11_IMG_DIM_1D_ARRAY : GFX11_IMG_DIM_2D_ARRAY;
                    NSString *psoName = is1DA ? @"t2t_1da" : @"t2t_2da";
                    const uint32_t tgX = is1DA ? 64u : 8u;
                    const uint32_t tgY = is1DA ? 1u : 8u;
                    const uint32_t tgZ = 1u;
                    const uint32_t gridX = is1DA ? ((static_cast<uint32_t>(effW) + 63u) / 64u)
                                                 : ((static_cast<uint32_t>(effW) + 7u) / 8u);
                    const uint32_t gridY = is1DA ? static_cast<uint32_t>(sliceCount)
                                                 : ((static_cast<uint32_t>(effH) + 7u) / 8u);
                    const uint32_t gridZ = is1DA ? 1u : static_cast<uint32_t>(sliceCount);
                    NinpiaMTLComputePipelineState *pso =
                        static_cast<NinpiaMTLComputePipelineState *>(
                            ninpia_get_ext_aux_pso(_device, psoName));
                    if (!pso) {
                        if (outErr) *outErr = @"ext tiled t2t PSO missing";
                        return EIO;
                    }
                    gfx11_image2d_desc_t sdesc{}, ddesc{};
                    ninpia_fill_ext_tex_desc(&sdesc, src, dim, rawFmt, absSLvl, absSSlice0, sliceCount, false);
                    ninpia_fill_ext_tex_desc(&ddesc, dst, dim, rawFmt, absDLvl, absDSlice0, sliceCount, true);
                    NinpiaBlitExtParams ep{};
                    ep.w = static_cast<uint32_t>(effW);
                    ep.h = static_cast<uint32_t>(effH);
                    ep.d = static_cast<uint32_t>(sliceCount);
                    ep.sx = static_cast<uint32_t>(effSX);
                    ep.sy = static_cast<uint32_t>(effSY);
                    ep.sz = 0u;
                    ep.dx = static_cast<uint32_t>(effDX);
                    ep.dy = static_cast<uint32_t>(effDY);
                    ep.dz = 0u;
                    rc = ninpia_emit_blit_compute_dispatch_ex(
                        ctx, &cb, pso, ep, tgX, tgY, tgZ, gridX, gridY, gridZ,
                        0u, 0u, &sdesc, &ddesc, blitAcq, blitStatePtr);
                    if (rc != 0) return rc;
                    ++bg.ib_op_count;
                    continue;
                }

                for (NSUInteger s = 0u; s < (srcIs3D ? 1u : sliceCount); ++s) {
                    const NSUInteger absSSlice = src->_baseArraySlice + op->_srcSlice + s;
                    const NSUInteger absDSlice = dst->_baseArraySlice + op->_dstSlice + s;

                    if (isDS) {
                        if (!ninpia_ensure_ext_blit_kernels(_device)) {
                            if (outErr) *outErr = @"ext blit kernels unavailable for depth/stencil T2T";
                            return EIO;
                        }
                        NinpiaMTLComputePipelineState *pso =
                            static_cast<NinpiaMTLComputePipelineState *>(
                                ninpia_get_ext_aux_pso(_device, @"t2t_2da"));
                        if (!pso) return EIO;
                        auto copy_ds_plane = [&](bool isStencilPlane, gfx11_color_format_t pFmt) -> int {
                            if (cb.cap_dw - cb.len_dw < 160u) {
                                int frc = flush_ib(false);
                                if (frc != 0) return frc;
                                frc = ensure_ib();
                                if (frc != 0) return frc;
                            }
                            gfx11_image2d_desc_t sdesc{}, ddesc{};
                            if (!ninpia_fill_ds_plane_desc(&sdesc, src, isStencilPlane, pFmt,
                                                        absSLvl, absSSlice, 1u, false) ||
                                !ninpia_fill_ds_plane_desc(&ddesc, dst, isStencilPlane, pFmt,
                                                        absDLvl, absDSlice, 1u, true)) {
                                return EINVAL;
                            }
                            NinpiaBlitExtParams ep{};
                            ep.w = static_cast<uint32_t>(effW);
                            ep.h = static_cast<uint32_t>(effH);
                            ep.d = 1u;
                            ep.sx = static_cast<uint32_t>(effSX);
                            ep.sy = static_cast<uint32_t>(effSY);
                            ep.dx = static_cast<uint32_t>(effDX);
                            ep.dy = static_cast<uint32_t>(effDY);
                            return ninpia_emit_blit_compute_dispatch_ex(
                                ctx, &cb, pso, ep, 8u, 8u, 1u,
                                (ep.w + 7u) / 8u, (ep.h + 7u) / 8u, 1u,
                                0u, 0u, &sdesc, &ddesc, blitAcq, blitStatePtr);
                        };
                        const bool wantZ = (src->_dsLayout.z_format != 0u && dst->_dsLayout.z_format != 0u &&
                                            src->_dsLayout.z_format == dst->_dsLayout.z_format &&
                                            !src->_isStencilView && !dst->_isStencilView &&
                                            ((op->_options & MTLBlitOptionStencilFromDepthStencil) == 0u));
                        const bool wantS = (src->_dsLayout.s_format != 0u && dst->_dsLayout.s_format != 0u &&
                                            ((op->_options & MTLBlitOptionDepthFromDepthStencil) == 0u));
                        if (wantZ) {
                            if (src->_htileEnabled && src->_htileVA != 0ull &&
                                [src ninpiaSyncRoot]->_htileInitialized) {
                                rc = flush_ib(false);
                                if (rc != 0) return rc;
                                rc = ninpia_emit_htile_decompress(_device, ctx, src, outErr);
                                if (rc != 0) return rc;
                                rc = ensure_ib();
                                if (rc != 0) return rc;
                            }
                            if (dst->_htileEnabled && dst->_htileVA != 0ull &&
                                [dst ninpiaSyncRoot]->_htileInitialized &&
                                (effDX != 0u || effDY != 0u || effW != dMipW || effH != dMipH)) {
                                rc = flush_ib(false);
                                if (rc != 0) return rc;
                                rc = ninpia_emit_htile_decompress(_device, ctx, dst, outErr);
                                if (rc != 0) return rc;
                                rc = ensure_ib();
                                if (rc != 0) return rc;
                            }
                            const gfx11_color_format_t zFmt =
                                (src->_dsLayout.z_format == GFX11_DB_Z_16) ? GFX11_FMT_R16_UINT : GFX11_FMT_R32_UINT;
                            rc = copy_ds_plane(false, zFmt);
                            if (rc != 0) return rc;
                            if (dst->_htileEnabled && dst->_htileVA != 0ull) {
                                rc = prepare_for_dma();
                                if (rc != 0) return rc;
                                rc = ctx.dma_fill_chunked(&cb, &ib_va, NINPIA_AMDGPU_HW_IP_GFX,
                                                          dst->_htileVA, NINPIA_HTILE_Z_UNCOMPRESSED,
                                                          dst->_htileSize);
                                finish_dma();
                                if (rc != 0) return rc;
                                int ercH = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
                                if (ercH != 0) return -ercH;
                                bg.bst.dma_dirty = false;
                                bg.bst.compute_dirty_l2 = false;
                                [dst ninpiaSyncRoot]->_htileInitialized = YES;
                            }
                        }
                        if (wantS) {
                            rc = copy_ds_plane(true, GFX11_FMT_R8_UINT);
                            if (rc != 0) return rc;
                        }
                    } else if (useGpuT2T) {
                        gfx11_color_format_t rawFmt = GFX11_FMT_R32_UINT;
                        const int bidx = ninpia_bpe_to_blit_idx(src->_bpe, &rawFmt);
                        if (bidx < 0) {
                            if (outErr) *outErr = @"tiled copyFromTexture:toTexture unsupported bpe";
                            return ENOTSUP;
                        }
                        if (cb.cap_dw - cb.len_dw < 160u) {
                            rc = flush_ib(false);
                            if (rc != 0) return rc;
                            rc = ensure_ib();
                            if (rc != 0) return rc;
                        }
                        const bool isFast2D = (!isBC && !srcIs3D &&
                                               src->_textureType == MTLTextureType2D &&
                                               dst->_textureType == MTLTextureType2D &&
                                               [src ninpiaRootTotalSlices] == 1u &&
                                               [dst ninpiaRootTotalSlices] == 1u &&
                                               src->_rootMipmapLevelCount <= 1u &&
                                               dst->_rootMipmapLevelCount <= 1u &&
                                               absSLvl == 0u && absDLvl == 0u &&
                                               absSSlice == 0u && absDSlice == 0u);
                        if (isFast2D) {
                            if (!ninpia_ensure_blit_kernels(_device) || !_device->_blitT2TPso[bidx]) {
                                if (outErr) *outErr = @"tiled copyFromTexture:toTexture kernel unavailable";
                                return EIO;
                            }
                            NinpiaBlitComputeParams cp{};
                            cp.width = static_cast<uint32_t>(effW);
                            cp.height = static_cast<uint32_t>(effH);
                            cp.src_x = static_cast<uint32_t>(effSX);
                            cp.src_y = static_cast<uint32_t>(effSY);
                            cp.dst_x = static_cast<uint32_t>(effDX);
                            cp.dst_y = static_cast<uint32_t>(effDY);
                            rc = ninpia_emit_blit_compute_dispatch(
                                ctx, &cb,
                                static_cast<NinpiaMTLComputePipelineState *>(_device->_blitT2TPso[bidx]),
                                cp, 0u, 0u,
                                src, src->_gpuVA, false, dst, dst->_gpuVA, true, rawFmt,
                                blitAcq, blitStatePtr);
                        } else {
                            if (!ninpia_ensure_ext_blit_kernels(_device)) {
                                if (outErr) *outErr = @"ext tiled copyFromTexture:toTexture kernels unavailable";
                                return EIO;
                            }
                            gfx11_img_dim_t dim = GFX11_IMG_DIM_2D_ARRAY;
                            NSString *psoName = @"t2t_2da";
                            uint32_t tgX = 8u, tgY = 8u, tgZ = 1u;
                            uint32_t gridX = 1u, gridY = 1u, gridZ = 1u;
                            if (isBC) {
                                dim = GFX11_IMG_DIM_2D_ARRAY;
                                psoName = @"t2t_2da";
                                tgX = 8u; tgY = 8u; tgZ = 1u;
                                gridX = (static_cast<uint32_t>(effW) + 7u) / 8u;
                                gridY = (static_cast<uint32_t>(effH) + 7u) / 8u;
                            } else if (srcIs3D) {
                                dim = GFX11_IMG_DIM_3D;
                                psoName = @"t2t_3d";
                                tgX = 8u; tgY = 4u; tgZ = 1u;
                                gridX = (static_cast<uint32_t>(effW) + 7u) / 8u;
                                gridY = (static_cast<uint32_t>(effH) + 3u) / 4u;
                                gridZ = static_cast<uint32_t>(sz.depth);
                            } else if (src->_textureType == MTLTextureType1D &&
                                       dst->_textureType == MTLTextureType1D) {
                                dim = GFX11_IMG_DIM_1D;
                                psoName = @"t2t_1d";
                                tgX = 64u; tgY = 1u; tgZ = 1u;
                                gridX = (static_cast<uint32_t>(effW) + 63u) / 64u;
                            } else if (src->_textureType == MTLTextureType1DArray ||
                                       dst->_textureType == MTLTextureType1DArray) {
                                dim = GFX11_IMG_DIM_1D_ARRAY;
                                psoName = @"t2t_1da";
                                tgX = 64u; tgY = 1u; tgZ = 1u;
                                gridX = (static_cast<uint32_t>(effW) + 63u) / 64u;
                            } else {
                                dim = GFX11_IMG_DIM_2D_ARRAY;
                                psoName = @"t2t_2da";
                                tgX = 8u; tgY = 8u; tgZ = 1u;
                                gridX = (static_cast<uint32_t>(effW) + 7u) / 8u;
                                gridY = (static_cast<uint32_t>(effH) + 7u) / 8u;
                            }
                            NinpiaMTLComputePipelineState *pso =
                                static_cast<NinpiaMTLComputePipelineState *>(
                                    ninpia_get_ext_aux_pso(_device, psoName));
                            if (!pso) {
                                if (outErr) *outErr = @"ext tiled t2t PSO missing";
                                return EIO;
                            }
                            gfx11_image2d_desc_t sdesc{}, ddesc{};
                            if (isBC) {
                                if (src->_swizzleMode != 0u) {
                                    if (!ninpia_fill_bc_nbc_tex_desc(_device, &sdesc, src, absSLvl, absSSlice, false, &rawFmt)) {
                                        return EIO;
                                    }
                                } else {
                                    ninpia_fill_ext_tex_desc(&sdesc, src, dim, rawFmt, absSLvl, absSSlice, 1u, false);
                                    sdesc.width = static_cast<uint32_t>((sMipW + 3u) / 4u);
                                    sdesc.height = static_cast<uint32_t>((sMipH + 3u) / 4u);
                                }
                                if (dst->_swizzleMode != 0u) {
                                    if (!ninpia_fill_bc_nbc_tex_desc(_device, &ddesc, dst, absDLvl, absDSlice, true, &rawFmt)) {
                                        return EIO;
                                    }
                                } else {
                                    ninpia_fill_ext_tex_desc(&ddesc, dst, dim, rawFmt, absDLvl, absDSlice, 1u, true);
                                    ddesc.width = static_cast<uint32_t>((dMipW + 3u) / 4u);
                                    ddesc.height = static_cast<uint32_t>((dMipH + 3u) / 4u);
                                }
                            } else {
                                ninpia_fill_ext_tex_desc(&sdesc, src, dim, rawFmt, absSLvl,
                                                      srcIs3D ? 0u : absSSlice, 1u, false);
                                ninpia_fill_ext_tex_desc(&ddesc, dst, dim, rawFmt, absDLvl,
                                                      srcIs3D ? 0u : absDSlice, 1u, true);
                            }
                            NinpiaBlitExtParams ep{};
                            ep.w = static_cast<uint32_t>(effW);
                            ep.h = static_cast<uint32_t>(effH);
                            ep.d = static_cast<uint32_t>(sz.depth);
                            ep.sx = static_cast<uint32_t>(effSX);
                            ep.sy = static_cast<uint32_t>(effSY);
                            ep.sz = srcIs3D ? static_cast<uint32_t>(op->_srcOrigin.z) : 0u;
                            ep.dx = static_cast<uint32_t>(effDX);
                            ep.dy = static_cast<uint32_t>(effDY);
                            ep.dz = srcIs3D ? static_cast<uint32_t>(op->_dstOrigin.z) : 0u;
                            rc = ninpia_emit_blit_compute_dispatch_ex(
                                ctx, &cb, pso, ep, tgX, tgY, tgZ, gridX, gridY, gridZ,
                                0u, 0u, &sdesc, &ddesc, blitAcq, blitStatePtr);
                        }
                        if (rc != 0) return rc;
                        ++bg.ib_op_count;
                    } else {
                        uint64_t s_base_va = src->_gpuVA, d_base_va = dst->_gpuVA;
                        uint64_t s_bpr = src->_bytesPerRow, d_bpr = dst->_bytesPerRow;
                        if (src->_hasColorLayout && absSLvl < NINPIA_COLOR_MAX_MIP_LEVELS && absSLvl > 0u) {
                            const ninpia_color_mip_t &m = src->_colorLayout.mips[absSLvl];
                            uint64_t sOff = 0u;
                            if (!mul_u64_checked(absSSlice, src->_sliceBytes, &sOff) ||
                                !add_u64_checked([src ninpiaRootGpuVA], sOff, &s_base_va) ||
                                !add_u64_checked(s_base_va, m.offset, &s_base_va)) return EINVAL;
                            if (m.pitch_pixels) s_bpr = static_cast<uint64_t>(m.pitch_pixels) * src->_bpe;
                        } else {
                            uint64_t sOff = 0u;
                            if (!mul_u64_checked(op->_srcSlice + s, src->_sliceBytes, &sOff) ||
                                !add_u64_checked(src->_gpuVA, sOff, &s_base_va)) return EINVAL;
                        }
                        if (dst->_hasColorLayout && absDLvl < NINPIA_COLOR_MAX_MIP_LEVELS && absDLvl > 0u) {
                            const ninpia_color_mip_t &m = dst->_colorLayout.mips[absDLvl];
                            uint64_t dOff = 0u;
                            if (!mul_u64_checked(absDSlice, dst->_sliceBytes, &dOff) ||
                                !add_u64_checked([dst ninpiaRootGpuVA], dOff, &d_base_va) ||
                                !add_u64_checked(d_base_va, m.offset, &d_base_va)) return EINVAL;
                            if (m.pitch_pixels) d_bpr = static_cast<uint64_t>(m.pitch_pixels) * dst->_bpe;
                        } else {
                            uint64_t dOff = 0u;
                            if (!mul_u64_checked(op->_dstSlice + s, dst->_sliceBytes, &dOff) ||
                                !add_u64_checked(dst->_gpuVA, dOff, &d_base_va)) return EINVAL;
                        }
                        if (op->_srcOrigin.x == 0u && op->_srcOrigin.y == 0u && op->_srcOrigin.z == 0u &&
                            op->_dstOrigin.x == 0u && op->_dstOrigin.y == 0u && op->_dstOrigin.z == 0u &&
                            sz.width == sMipW && sz.width == dMipW && s_bpr == d_bpr) {
                            uint64_t span_rows = 0u, tight_bytes = 0u;
                            if (!mul_u64_checked(sz.height - 1u, s_bpr, &span_rows) ||
                                !add_u64_checked(span_rows, row_bytes, &tight_bytes)) return EINVAL;
                            rc = prepare_for_dma();
                            if (rc != 0) return rc;
                            rc = ctx.dma_copy_chunked(&cb, &ib_va, d_base_va, s_base_va, tight_bytes);
                            finish_dma();
                            if (rc != 0) return rc;
                        } else {
                            rc = prepare_for_dma();
                            if (rc != 0) return rc;
                            for (NSUInteger y = 0u; y < sz.height; ++y) {
                                const uint64_t src_va =
                                    s_base_va +
                                    static_cast<uint64_t>(op->_srcOrigin.y + y) * s_bpr +
                                    static_cast<uint64_t>(op->_srcOrigin.x) * src->_bpe;
                                const uint64_t dst_va =
                                    d_base_va +
                                    static_cast<uint64_t>(op->_dstOrigin.y + y) * d_bpr +
                                    static_cast<uint64_t>(op->_dstOrigin.x) * dst->_bpe;
                                rc = ctx.dma_copy_chunked(&cb, &ib_va, dst_va, src_va, row_bytes);
                                if (rc != 0) return rc;
                            }
                            finish_dma();
                        }
                        ++bg.ib_op_count;
                    }
                }
            }
            break;
        }

        case NinpiaBlitOpGenerateMipmaps: {
            NinpiaMTLTexture *tex = op->_dstTex;
            if (!tex || tex->_gpuVA == 0u || tex->_isDepthStencil ||
                (tex->_sampleCount ? tex->_sampleCount : 1u) != 1u) {
                if (outErr) *outErr = @"generateMipmapsForTexture requires non-MSAA color texture";
                return EINVAL;
            }
            const NSUInteger numLevels = tex->_mipmapLevelCount ? tex->_mipmapLevelCount : 1u;
            if (numLevels <= 1u) {
                break;
            }
            if (ninpia_diag_level() >= 3 &&
                (ninpia_diag_level() >= 4 || tex->_width >= 400u || tex->_height >= 400u) &&
                ninpia_diag3_budget_take()) {
                ninpia_diag_log("blit GenMips tex=%p(res=%llu %lux%lu fmt=%lu swz=%u dcc=%d io=%d/%d) levels=%lu",
                             (__bridge const void *)tex, (unsigned long long)tex->_resId,
                             (unsigned long)tex->_width, (unsigned long)tex->_height,
                             (unsigned long)tex->_pixelFormat, tex->_swizzleMode,
                             (int)tex->_dccEnabled,
                             (int)(tex->_iosurface != nullptr), (int)tex->_iosurfaceShadow,
                             (unsigned long)numLevels);
            }
            uint32_t bpe = 0u;
            gfx11_color_format_t gfmt = GFX11_FMT_BGRA8_UNORM;
            bool samp = false, rend = false;
            if (!ninpia_mtl_format_info(tex->_pixelFormat, &bpe, &gfmt, &samp, &rend) || !samp ||
                ninpia_format_is_uint(tex->_pixelFormat) || ninpia_format_is_sint(tex->_pixelFormat)) {
                if (outErr) *outErr = @"generateMipmapsForTexture unsupported pixel format";
                return ENOTSUP;
            }
            if (!ninpia_ensure_ext_blit_kernels(_device)) {
                if (outErr) *outErr = @"generateMipmaps kernels unavailable";
                return EIO;
            }
            const bool is3D = (tex->_textureType == MTLTextureType3D);
            const NSUInteger totalSlices = is3D ? 1u : [tex ninpiaTotalSlices];
            gfx11_img_dim_t dim = GFX11_IMG_DIM_2D;
            NinpiaMTLComputePipelineState *gmPso = nil;
            if (is3D) {
                dim = GFX11_IMG_DIM_3D;
                gmPso = static_cast<NinpiaMTLComputePipelineState *>(_device->_genMip3DPso);
            } else if (tex->_textureType == MTLTextureType1D) {
                dim = GFX11_IMG_DIM_1D;
                gmPso = static_cast<NinpiaMTLComputePipelineState *>(
                    ninpia_get_ext_aux_pso(_device, @"genmip_1d"));
            } else if (tex->_textureType == MTLTextureType1DArray) {
                dim = GFX11_IMG_DIM_1D_ARRAY;
                gmPso = static_cast<NinpiaMTLComputePipelineState *>(
                    ninpia_get_ext_aux_pso(_device, @"genmip_1da"));
            } else if (tex->_textureType == MTLTextureType2D &&
                       tex->_baseArraySlice == 0u && [tex ninpiaRootTotalSlices] == 1u) {
                dim = GFX11_IMG_DIM_2D;
                gmPso = static_cast<NinpiaMTLComputePipelineState *>(_device->_genMip2DPso);
            } else {
                dim = GFX11_IMG_DIM_2D_ARRAY;
                gmPso = static_cast<NinpiaMTLComputePipelineState *>(_device->_genMip2DAPso);
            }
            if (!gmPso) {
                if (outErr) *outErr = @"generateMipmaps PSO missing";
                return EIO;
            }
            rc = ensure_ib();
            if (rc != 0) return rc;
            for (NSUInteger lvl = 1u; lvl < numLevels; ++lvl) {
                if (cb.cap_dw - cb.len_dw < 160u) {
                    rc = flush_ib(false);
                    if (rc != 0) return rc;
                    rc = ensure_ib();
                    if (rc != 0) return rc;
                }
                const uint32_t srcW = static_cast<uint32_t>([tex ninpiaMipWidth:lvl - 1u]);
                const uint32_t srcH = static_cast<uint32_t>([tex ninpiaMipHeight:lvl - 1u]);
                const uint32_t srcD = static_cast<uint32_t>([tex ninpiaMipDepth:lvl - 1u]);
                const uint32_t dstW = static_cast<uint32_t>([tex ninpiaMipWidth:lvl]);
                const uint32_t dstH = static_cast<uint32_t>([tex ninpiaMipHeight:lvl]);
                const uint32_t dstD = static_cast<uint32_t>([tex ninpiaMipDepth:lvl]);
                const NSUInteger absSLvl = tex->_baseMipLevel + lvl - 1u;
                const NSUInteger absDLvl = tex->_baseMipLevel + lvl;

                gfx11_image2d_desc_t sdesc{}, ddesc{};
                ninpia_fill_ext_tex_desc(&sdesc, tex, dim, gfmt, absSLvl,
                                      is3D ? 0u : tex->_baseArraySlice, totalSlices, false);
                ninpia_fill_ext_tex_desc(&ddesc, tex, dim, gfmt, absDLvl,
                                      is3D ? 0u : tex->_baseArraySlice, totalSlices, true);

                NinpiaBlitExtParams ep{};
                ep.w = dstW;
                ep.h = dstH;
                ep.d = is3D ? dstD : static_cast<uint32_t>(totalSlices);
                ep.src_w = srcW;
                ep.src_h = srcH;
                ep.src_d = srcD;

                uint32_t tgX = 8u, tgY = 8u, tgZ = 1u;
                uint32_t gridX = 1u, gridY = 1u, gridZ = 1u;
                if (dim == GFX11_IMG_DIM_1D) {
                    tgX = 64u; tgY = 1u; tgZ = 1u;
                    gridX = (dstW + 63u) / 64u;
                } else if (dim == GFX11_IMG_DIM_1D_ARRAY) {
                    tgX = 64u; tgY = 1u; tgZ = 1u;
                    gridX = (dstW + 63u) / 64u;
                    gridY = static_cast<uint32_t>(totalSlices);
                } else if (dim == GFX11_IMG_DIM_2D) {
                    tgX = 8u; tgY = 8u; tgZ = 1u;
                    gridX = (dstW + 7u) / 8u;
                    gridY = (dstH + 7u) / 8u;
                } else if (dim == GFX11_IMG_DIM_2D_ARRAY) {
                    tgX = 8u; tgY = 8u; tgZ = 1u;
                    gridX = (dstW + 7u) / 8u;
                    gridY = (dstH + 7u) / 8u;
                    gridZ = static_cast<uint32_t>(totalSlices);
                } else {
                    tgX = 8u; tgY = 4u; tgZ = 1u;
                    gridX = (dstW + 7u) / 8u;
                    gridY = (dstH + 3u) / 4u;
                    gridZ = dstD;
                }
                const uint32_t acq = (coalesce || (lvl + 1u < numLevels))
                                         ? GFX11_GCR_CNTL_COMPUTE_L1_ONLY
                                         : GFX11_GCR_CNTL_COMPUTE_ALL;
                rc = ninpia_emit_blit_compute_dispatch_ex(
                    ctx, &cb, gmPso, ep, tgX, tgY, tgZ, gridX, gridY, gridZ,
                    0u, 0u, &sdesc, &ddesc, acq, blitStatePtr);
                if (rc != 0) return rc;
                ++bg.ib_op_count;
            }
            break;
        }

        case NinpiaBlitOpFillBuf: {
            if (op->_size == 0u) break;
            NinpiaMTLBuffer *buf = op->_dstBuf;
            if (!buf || !buf->_bo) {
                if (outErr) *outErr = @"blit fillBuffer missing buffer BO";
                return EINVAL;
            }
            uint64_t end = 0u;
            if (!add_u64_checked(op->_dstOffset, op->_size, &end) || end > buf->_length) {
                if (outErr) *outErr = @"blit fillBuffer range out of bounds";
                return EINVAL;
            }
            const uint64_t dst_va = ninpia_buf_gpu_va(buf, op->_dstOffset);
            const uint32_t pat = op->_fillPattern;
            if ((dst_va & 3u) == 0u && (op->_size & 3u) == 0u) {
                bool didComputeFill = false;
                if (!ninpia_compute_clear_disabled() &&
                    op->_size >= 65536ull &&
                    op->_size <= 0xFFFF0000ull) {
                    rc = ensure_ib();
                    if (rc != 0) return rc;
                    if (cb.cap_dw - cb.len_dw < 160u) {
                        rc = flush_ib(/*sync=*/false);
                        if (rc != 0) return rc;
                        rc = ensure_ib();
                        if (rc != 0) return rc;
                    }
                    int crc = ninpia_try_compute_fill_u32(
                        ctx, _device, &cb, dst_va, pat, op->_size, blitAcq, blitStatePtr);
                    if (crc == 0) {
                        didComputeFill = true;
                    } else if (crc != EAGAIN && crc != ENOBUFS) {
                        if (outErr) *outErr = @"blit fillBuffer compute failed";
                        return crc;
                    }
                }
                if (!didComputeFill) {
                    rc = prepare_for_dma();
                    if (rc != 0) return rc;
                    rc = ctx.dma_fill_chunked(&cb, &ib_va, NINPIA_AMDGPU_HW_IP_GFX,
                                              dst_va, pat, op->_size);
                    finish_dma();
                    if (rc != 0) {
                        if (outErr) *outErr = @"blit fillBuffer DMA failed";
                        return rc;
                    }
                }
                ++bg.ib_op_count;
            } else {
                /* Flush prior GPU DMA before CPU fill to preserve exact batch order. */
                rc = flush_ib(/*sync=*/true);
                if (rc != 0) return rc;
                uint8_t *cpu = ninpia_buf_cpu_ptr(buf);
                if (!cpu) {
                    if (outErr) *outErr = @"unaligned fillBuffer on non-CPU-mapped buffer";
                    return EINVAL;
                }
                if (op->_fillIsPattern4) {
                    uint8_t *dst = cpu + op->_dstOffset;
                    const uint8_t pb[4] = {
                        static_cast<uint8_t>(pat & 0xFFu),
                        static_cast<uint8_t>((pat >> 8) & 0xFFu),
                        static_cast<uint8_t>((pat >> 16) & 0xFFu),
                        static_cast<uint8_t>((pat >> 24) & 0xFFu),
                    };
                    for (NSUInteger bi = 0u; bi < op->_size; ++bi) {
                        dst[bi] = pb[bi & 3u];
                    }
                } else {
                    memset(cpu + op->_dstOffset, static_cast<int>(pat & 0xFFu), op->_size);
                }
                __asm__ __volatile__("sfence" ::: "memory");
            }
            break;
        }

        case NinpiaBlitOpSyncResource: {
            rc = flush_ib(/*sync=*/true);
            if (rc != 0) return rc;
            __asm__ __volatile__("sfence" ::: "memory");
            break;
        }

        case NinpiaBlitOpResetIcb: {
            NinpiaMTLIndirectCommandBuffer *icb = op->_dstIcb;
            if (!icb || !icb->_slotBo) {
                if (outErr) *outErr = @"resetCommandsInBuffer missing ICB BO";
                return EINVAL;
            }
            const NSUInteger loc = op->_icbRange.location;
            const NSUInteger len = op->_icbRange.length;
            if (loc >= icb->_size || len == 0u) break;
            const NSUInteger cnt = (len > icb->_size - loc) ? (icb->_size - loc) : len;
            const uint64_t dstVa = ninpia_va_canonical(icb->_slotBo->gpu_va + NINPIA_ICB_HEADER_BYTES +
                                                    static_cast<uint64_t>(loc) * NINPIA_ICB_SLOT_SIZE);
            const uint64_t bytes = static_cast<uint64_t>(cnt) * NINPIA_ICB_SLOT_SIZE;
            bool didComputeReset = false;
            if (!ninpia_compute_clear_disabled() && bytes >= 65536ull && bytes <= 0xFFFF0000ull) {
                rc = ensure_ib();
                if (rc != 0) return rc;
                if (cb.cap_dw - cb.len_dw < 160u) {
                    rc = flush_ib(/*sync=*/false);
                    if (rc != 0) return rc;
                    rc = ensure_ib();
                    if (rc != 0) return rc;
                }
                int crc = ninpia_try_compute_fill_u32(
                    ctx, _device, &cb, dstVa, 0u, bytes, blitAcq, blitStatePtr);
                if (crc == 0) {
                    didComputeReset = true;
                } else if (crc != EAGAIN && crc != ENOBUFS) {
                    if (outErr) *outErr = @"resetCommandsInBuffer compute failed";
                    return crc;
                }
            }
            if (!didComputeReset) {
                rc = prepare_for_dma();
                if (rc != 0) return rc;
                rc = ctx.dma_fill_chunked(&cb, &ib_va, NINPIA_AMDGPU_HW_IP_GFX, dstVa, 0u, bytes);
                finish_dma();
                if (rc != 0) {
                    if (outErr) *outErr = @"resetCommandsInBuffer DMA fill failed";
                    return rc;
                }
            }
            ++bg.ib_op_count;
            break;
        }

        case NinpiaBlitOpCopyIcb: {
            NinpiaMTLIndirectCommandBuffer *srcIcb = op->_srcIcb;
            NinpiaMTLIndirectCommandBuffer *dstIcb = op->_dstIcb;
            if (!srcIcb || !srcIcb->_slotBo || !dstIcb || !dstIcb->_slotBo) {
                if (outErr) *outErr = @"copyCommandsInBuffer missing ICB BO";
                return EINVAL;
            }
            const NSUInteger srcLoc = op->_icbRange.location;
            const NSUInteger dstLoc = op->_icbDstIndex;
            const NSUInteger len = op->_icbRange.length;
            if (len == 0u || srcLoc >= srcIcb->_size || dstLoc >= dstIcb->_size) break;
            NSUInteger cnt = len;
            if (cnt > srcIcb->_size - srcLoc) cnt = srcIcb->_size - srcLoc;
            if (cnt > dstIcb->_size - dstLoc) cnt = dstIcb->_size - dstLoc;
            if (cnt == 0u) break;
            const uint64_t srcVa = ninpia_va_canonical(srcIcb->_slotBo->gpu_va + NINPIA_ICB_HEADER_BYTES +
                                                    static_cast<uint64_t>(srcLoc) * NINPIA_ICB_SLOT_SIZE);
            const uint64_t dstVa = ninpia_va_canonical(dstIcb->_slotBo->gpu_va + NINPIA_ICB_HEADER_BYTES +
                                                    static_cast<uint64_t>(dstLoc) * NINPIA_ICB_SLOT_SIZE);
            const uint64_t bytes = static_cast<uint64_t>(cnt) * NINPIA_ICB_SLOT_SIZE;
            rc = prepare_for_dma();
            if (rc != 0) return rc;
            rc = ctx.dma_copy_chunked(&cb, &ib_va, dstVa, srcVa, bytes);
            finish_dma();
            if (rc != 0) {
                if (outErr) *outErr = @"copyCommandsInBuffer DMA copy failed";
                return rc;
            }
            ++bg.ib_op_count;
            break;
        }

        case NinpiaBlitOpSampleCounters: {
            const uint64_t tsVa = op->_counterBuf
                                      ? [op->_counterBuf ninpiaSampleGpuVA:op->_counterIndex]
                                      : 0ull;
            if (tsVa == 0ull) break;
            rc = ensure_ib();
            if (rc != 0) return rc;
            if (cb.cap_dw - cb.len_dw < 24u) {
                rc = flush_ib(/*sync=*/false);
                if (rc != 0) return rc;
                rc = ensure_ib();
                if (rc != 0) return rc;
            }
            int trc = 0;
            if (op->_counterBarrier) {
                trc = pm4_emit_cs_partial_flush(&cb);
                if (trc == 0) trc = pm4_emit_timestamp_eop(&cb, tsVa);
            } else {
                trc = pm4_emit_timestamp_top(&cb, tsVa);
            }
            if (trc != 0) return -trc;
            ++bg.ib_op_count;
            break;
        }

        case NinpiaBlitOpResolveCounters: {
            NinpiaMTLCounterSampleBuffer *csb = op->_counterBuf;
            NinpiaMTLBuffer *dst = op->_dstBuf;
            if (!csb || !dst || !dst->_bo || op->_counterRange.length == 0u) break;
            /* Wait for all prior GPU timestamps to settle before resolving.
             * _gpuSubmitLock is already held here: use ninpiaResolveCounterRangeLocked:
             * to avoid self-deadlocking inside ninpiaEnsureGpuTimestampCalibrated. */
            rc = flush_ib(/*sync=*/true);
            if (rc != 0) return rc;
            NSData *resolved = [csb ninpiaResolveCounterRangeLocked:op->_counterRange];
            if (!resolved || resolved.length == 0u) break;
            const uint64_t bytes = static_cast<uint64_t>(resolved.length);
            if (op->_dstOffset > dst->_length || bytes > dst->_length - op->_dstOffset) {
                if (outErr) *outErr = @"resolveCounters destinationBuffer out of bounds";
                return EINVAL;
            }
            if (dst->_bo->cpu_ptr) {
                uint8_t *dstPtr = static_cast<uint8_t *>(dst->_bo->cpu_ptr) + dst->_boOffset + op->_dstOffset;
                memcpy(dstPtr, resolved.bytes, static_cast<size_t>(bytes));
                __asm__ volatile("sfence" ::: "memory");
            } else {
                uint64_t stgVa = 0ull;
                void *stgPtr = nullptr;
                int arc = ctx.alloc_ring(static_cast<size_t>(bytes), 16u, &stgPtr, &stgVa);
                if (arc != 0 || !stgPtr || stgVa == 0ull) {
                    if (outErr) *outErr = @"resolveCounters ring staging allocation failed";
                    return arc ? arc : ENOMEM;
                }
                memcpy(stgPtr, resolved.bytes, static_cast<size_t>(bytes));
                __asm__ volatile("sfence" ::: "memory");
                rc = prepare_for_dma();
                if (rc != 0) return rc;
                const uint64_t dstVa = ninpia_va_canonical(ninpia_buf_gpu_va(dst, op->_dstOffset));
                rc = ctx.dma_copy_chunked(&cb, &ib_va, dstVa, stgVa, bytes);
                finish_dma();
                if (rc != 0) {
                    if (outErr) *outErr = @"resolveCounters DMA copy to Private buffer failed";
                    return rc;
                }
                ++bg.ib_op_count;
            }
            break;
        }
        }
        }

        /* Defer odd-pitch IOSurface / buffer shadow writeback to coalesced group completion,
         * while recording immediately so subsequent batches in this range see dirtyShadowOuts. */
        for (const NinpiaBlitOpRec &opRef : batch->_ops) {
            const NinpiaBlitOpRec *op = &opRef;
            if ((op->_kind == NinpiaBlitOpCopyBufToTex ||
                 op->_kind == NinpiaBlitOpCopyTexToTex ||
                 op->_kind == NinpiaBlitOpGenerateMipmaps) &&
                op->_dstTex && (op->_dstTex->_iosurfaceShadow || op->_dstTex->_bufferShadow)) {
                if (!dirtyShadowOuts) dirtyShadowOuts = [NSMutableSet set];
                [dirtyShadowOuts addObject:[op->_dstTex ninpiaSyncRoot]];
            }
        }
        ++bg.ib_batch_count;
        if (!coalesce) {
            int frc = flush_ib(/*sync=*/false);
            if (frc != 0) {
                if (outErr) {
                    *outErr = [NSString stringWithFormat:@"blit submit failed (%d)", frc];
                }
                return frc;
            }
        }
    }

    int rc = flush_ib(/*sync=*/false);
    if (rc != 0) {
        if (outErr) {
            *outErr = [NSString stringWithFormat:@"blit submit failed (%d)", rc];
        }
        return rc;
    }
    return 0;
}

/* --------------------------------------------------------------------------
 * M9E: Hardware Ray Tracing GPU Compute BVH4 Builder & AS Operations
 *      (100% precompiled kernels from kNinpiaBlitExtMetallib — ZERO runtime metalfe)
 * -------------------------------------------------------------------------- */
static NinpiaMTLComputePipelineState *ninpia_get_bvh_pso(NinpiaMTLDevice *dev, NSString *kernelName) {
    if (!dev || !kernelName) return nil;
    id cached = ninpia_get_ext_aux_pso(dev, kernelName);
    if (cached && [cached isKindOfClass:[NinpiaMTLComputePipelineState class]]) {
        return static_cast<NinpiaMTLComputePipelineState *>(cached);
    }
    if (!ninpia_ensure_ext_blit_kernels(dev)) return nil;
    id<MTLLibrary> lib = nil;
    pthread_mutex_lock(&dev->_lock);
    lib = dev->_blitExtLib;
    pthread_mutex_unlock(&dev->_lock);
    if (!lib) return nil;

    id hit = ninpia_get_ext_aux_pso(dev, kernelName);
    if (hit && [hit isKindOfClass:[NinpiaMTLComputePipelineState class]]) {
        return static_cast<NinpiaMTLComputePipelineState *>(hit);
    }

    id<MTLFunction> fn = [lib newFunctionWithName:kernelName];
    if (!fn) return nil;
    NSError *err = nil;
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!pso || ![pso isKindOfClass:[NinpiaMTLComputePipelineState class]]) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("M9E BVH PSO %s compile failed: %s",
                         kernelName.UTF8String,
                         err ? err.localizedDescription.UTF8String : "nil");
        }
        return nil;
    }
    ninpia_set_ext_aux_pso(dev, kernelName, pso);
    return static_cast<NinpiaMTLComputePipelineState *>(pso);
}

static int ninpia_bvh_emit_dispatch(NinpiaMTLDevice *dev,
                                 NinpiaExecCtx &ctx,
                                 pm4_cmdbuf_t &cb,
                                 uint64_t &ibVa,
                                 bool &cbOpen,
                                 NSString *kernelName,
                                 const uint64_t *bufVas,
                                 const uint64_t *bufLens,
                                 uint32_t nBufs,
                                 uint32_t gridX,
                                 uint32_t tgX,
                                 NSString **outErr) {
    if (gridX == 0u || tgX == 0u) return 0;
    NinpiaMTLComputePipelineState *pso = ninpia_get_bvh_pso(dev, kernelName);
    if (!pso) {
        if (outErr) *outErr = [NSString stringWithFormat:@"M9E missing BVH PSO: %@", kernelName];
        return ENOTSUP;
    }
    const ninpia_compiled_shader_t *sh = nullptr;
    uint64_t isaVa = 0ull;
    NSError *verr = nil;
    if (![pso ninpiaVariantForWGX:tgX y:1u z:1u outShader:&sh outIsaVa:&isaVa error:&verr] ||
        !sh || isaVa == 0ull) {
        if (outErr) *outErr = [NSString stringWithFormat:@"M9E BVH variant failed: %@", kernelName];
        return EIO;
    }

    uint32_t effRtblBytes = (sh->res_table_bytes > 0u)
                                ? static_cast<uint32_t>(sh->res_table_bytes)
                                : NINPIA_RES_TABLE_MIN_BYTES;
    if (effRtblBytes < 512u) effRtblBytes = 512u;
    effRtblBytes = (effRtblBytes + 63u) & ~63u;
    if (effRtblBytes > NINPIA_RES_TABLE_MIN_BYTES) effRtblBytes = NINPIA_RES_TABLE_MIN_BYTES;
    void *rtblCpu = nullptr;
    uint64_t rtblVa = 0ull;
    int rc = ctx.alloc_ring(effRtblBytes, 64u, &rtblCpu, &rtblVa);
    if (rc != 0) return rc;
    memset(rtblCpu, 0, effRtblBytes);
    uint64_t *tbl64 = static_cast<uint64_t *>(rtblCpu);
    for (uint32_t i = 0u; i < nBufs && i < 32u; ++i) {
        tbl64[i] = ninpia_va_canonical(bufVas[i]);
        tbl64[32u + i] = bufLens[i];
    }

    if (!cbOpen || (cb.cap_dw - cb.len_dw < 128u)) {
        if (cbOpen && cb.len_dw > 0u) {
            rc = ctx.submit_async(NINPIA_AMDGPU_HW_IP_GFX, ibVa, &cb, nullptr);
            if (rc != 0) return rc;
        }
        rc = ctx.begin_ib_slot(&cb, &ibVa);
        if (rc != 0) return rc;
        int erc = ctx.emit_leading_acquire_if_needed(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
        if (erc != 0) return -erc;
        cbOpen = true;
    }

    gfx11_compute_state_t cst{};
    cst.pgm_va = isaVa;
    cst.pgm_rsrc1 = sh->rsrc1;
    cst.pgm_rsrc2 = sh->rsrc2;
    cst.pgm_rsrc3 = sh->rsrc3;
    cst.num_thread_x = tgX;
    cst.num_thread_y = 1u;
    cst.num_thread_z = 1u;
    cst.emit_static_mgmt = true;
    cst.cu_en_se0 = 0xFFFFFFFFu;
    cst.user_data[0] = static_cast<uint32_t>(ninpia_va_canonical(rtblVa) & 0xFFFFFFFFu);
    cst.user_data[1] = static_cast<uint32_t>(ninpia_va_canonical(rtblVa) >> 32);
    cst.num_user_data = 2u;
    if (sh->user_sgpr_count >= 5u) {
        cst.user_data[2] = gridX;
        cst.user_data[3] = 1u;
        cst.user_data[4] = 1u;
        cst.num_user_data = 5u;
    }
    uint32_t dispInit = GFX11_TEST_KERNEL_DISPATCH_INITIATOR;
    if (sh->wave_size == 64u) dispInit &= ~GFX11_CDI_CS_W32_EN;

    int erc = pm4_emit_compute_state(&cb, &cst);
    if (erc == 0) erc = pm4_emit_dispatch_direct(&cb, gridX, 1u, 1u, dispInit);
    if (erc == 0) erc = pm4_emit_cs_partial_flush(&cb);
    if (erc == 0) {
        erc = pm4_emit_acquire_mem_gfx11(
            &cb, ninpia_hot_gl2_enabled() ? GFX11_GCR_CNTL_COMPUTE_L1_ONLY : GFX11_GCR_CNTL_COMPUTE_ALL);
    }
    return (erc == 0) ? 0 : -erc;
}

static int ninpia_bvh_build_tree_gpu(NinpiaMTLDevice *dev,
                                  NinpiaExecCtx &ctx,
                                  pm4_cmdbuf_t &cb,
                                  uint64_t &ibVa,
                                  bool &cbOpen,
                                  uint64_t asVa,
                                  uint64_t asSize,
                                  uint64_t boundsVa,
                                  uint64_t pingVa,
                                  uint64_t pingBytes,
                                  uint64_t pongVa,
                                  uint64_t pongBytes,
                                  uint32_t totalLeaves,
                                  uint32_t totalBoxes,
                                  uint32_t asType,
                                  uint32_t leafStride,
                                  bool doMortonSort,
                                  NSString **outErr) {
    /* 1. Optional Morton code sort (LBVH spatial ordering for >4 leaves, <=16384 leaves) */
    if (doMortonSort && totalLeaves > 4u && totalLeaves <= 16384u) {
        uint32_t paddedN = 1u;
        while (paddedN < totalLeaves) paddedN <<= 1u;

        NinpiaBvhMortonParams mp{ totalLeaves, paddedN, { 0u, 0u } };
        void *mpCpu = nullptr;
        uint64_t mpVa = 0ull;
        int rc = ctx.alloc_ring(sizeof(mp), 16u, &mpCpu, &mpVa);
        if (rc != 0) return rc;
        memcpy(mpCpu, &mp, sizeof(mp));

        uint64_t sbVas[3]  = { mpVa, pingVa, boundsVa };
        uint64_t sbLens[3] = { sizeof(mp), pingBytes, 64ull };
        rc = ninpia_bvh_emit_dispatch(dev, ctx, cb, ibVa, cbOpen,
                                   @"ninpia_bvh_scene_bounds", sbVas, sbLens, 3u, 1u, 64u, outErr);
        if (rc != 0) return rc;

        uint64_t mkVas[3]  = { mpVa, boundsVa, pingVa };
        uint64_t mkLens[3] = { sizeof(mp), 64ull, pingBytes };
        rc = ninpia_bvh_emit_dispatch(dev, ctx, cb, ibVa, cbOpen,
                                   @"ninpia_bvh_morton_keys", mkVas, mkLens, 3u,
                                   (paddedN + 63u) / 64u, 64u, outErr);
        if (rc != 0) return rc;

        for (uint32_t k = 2u; k <= paddedN; k <<= 1u) {
            for (uint32_t j = k >> 1u; j > 0u; j >>= 1u) {
                NinpiaBvhBitonicParams bp{ paddedN, k, j, 0u };
                void *bpCpu = nullptr;
                uint64_t bpVa = 0ull;
                rc = ctx.alloc_ring(sizeof(bp), 16u, &bpCpu, &bpVa);
                if (rc != 0) return rc;
                memcpy(bpCpu, &bp, sizeof(bp));
                uint64_t bsVas[2]  = { bpVa, pingVa };
                uint64_t bsLens[2] = { sizeof(bp), pingBytes };
                rc = ninpia_bvh_emit_dispatch(dev, ctx, cb, ibVa, cbOpen,
                                           @"ninpia_bvh_bitonic_step", bsVas, bsLens, 2u,
                                           (paddedN + 63u) / 64u, 64u, outErr);
                if (rc != 0) return rc;
            }
        }
    }

    /* 2. Bottom-up 4-ary BOX32 reduction levels (root always at box_base_idx == 0 -> node_id 5) */
    uint32_t lvlIn[16]{};
    uint32_t lvlOut[16]{};
    uint32_t boxBase[16]{};
    uint32_t numLvls = 0u;

    if (totalLeaves == 0u) {
        lvlIn[0] = 0u;
        lvlOut[0] = 1u;
        numLvls = 1u;
    } else {
        uint32_t cur = totalLeaves;
        do {
            uint32_t parents = (cur + 3u) >> 2u;
            if (parents == 0u) parents = 1u;
            lvlIn[numLvls] = cur;
            lvlOut[numLvls] = parents;
            ++numLvls;
            cur = parents;
        } while (cur > 1u && numLvls < 16u);
    }

    boxBase[numLvls - 1u] = 0u;
    uint32_t cursor = 1u;
    for (int l = static_cast<int>(numLvls) - 2; l >= 0; --l) {
        boxBase[l] = cursor;
        cursor += lvlOut[l];
    }

    uint64_t curInVa = pingVa, curInBytes = pingBytes;
    uint64_t curOutVa = pongVa, curOutBytes = pongBytes;
    for (uint32_t l = 0u; l < numLvls; ++l) {
        NinpiaBvhReduceParams rp{};
        rp.in_count     = lvlIn[l];
        rp.out_count    = lvlOut[l];
        rp.box_base_idx = boxBase[l];
        rp.is_root      = (l + 1u == numLvls) ? 1u : 0u;
        rp.as_type      = asType;
        rp.total_leaves = totalLeaves;
        rp.total_boxes  = totalBoxes;
        rp.leaf_stride  = leafStride;

        void *rpCpu = nullptr;
        uint64_t rpVa = 0ull;
        int rc = ctx.alloc_ring(sizeof(rp), 16u, &rpCpu, &rpVa);
        if (rc != 0) return rc;
        memcpy(rpCpu, &rp, sizeof(rp));

        uint64_t rdVas[4]  = { rpVa, curInVa, curOutVa, asVa };
        uint64_t rdLens[4] = { sizeof(rp), curInBytes, curOutBytes, asSize };
        const uint32_t tgX = (lvlOut[l] <= 32u) ? 32u : 64u;
        const uint32_t gridX = (lvlOut[l] + tgX - 1u) / tgX;
        rc = ninpia_bvh_emit_dispatch(dev, ctx, cb, ibVa, cbOpen,
                                   @"ninpia_bvh_reduce_level", rdVas, rdLens, 4u,
                                   gridX, tgX, outErr);
        if (rc != 0) return rc;
        std::swap(curInVa, curOutVa);
        std::swap(curInBytes, curOutBytes);
    }
    return 0;
}

- (int)ninpiaExecAccelStructBatch:(NinpiaAccelStructBatch *)batch
                           ctx:(NinpiaExecCtx &)ctx
                        errMsg:(NSString **)outErr {
    if (!batch || batch->_ops.count == 0u) return 0;

    pm4_cmdbuf_t cb{};
    uint64_t ibVa = 0ull;
    bool cbOpen = false;
    int rc = 0;

    for (NinpiaAccelStructOp *op in batch->_ops) {
        if (op->_kind == NinpiaDisplayOpBuild || op->_kind == NinpiaDisplayOpRefit) {
            const bool isRefit = (op->_kind == NinpiaDisplayOpRefit);
            NinpiaMTLAccelerationStructure *dstAS = op->_dstAS ? op->_dstAS : op->_srcAS;
            MTLAccelerationStructureDescriptor *desc = op->_descriptor;
            if (!dstAS || !dstAS->_bo || !desc) {
                if (outErr) *outErr = @"M9E build/refit: missing acceleration structure or descriptor";
                rc = EINVAL;
                break;
            }
            const uint64_t asVa = [dstAS ninpiaGpuVA];
            const uint64_t asSize = static_cast<uint64_t>(dstAS->_size);
            const MTLAccelerationStructureSizes reqSz = ninpia_rt_calc_sizes(desc);
            if (asSize < reqSz.accelerationStructureSize) {
                if (outErr) *outErr = @"M9E acceleration structure allocation too small for descriptor";
                rc = EINVAL;
                break;
            }

            /* Resolve scratch buffer (caller scratch or ctx.extra_bos transient fallback) */
            uint64_t scratchBaseVa = 0ull;
            uint64_t scratchAvail = 0ull;
            if (op->_scratchBuffer && op->_scratchBuffer->_bo &&
                op->_scratchOffset < op->_scratchBuffer->_length) {
                scratchBaseVa = ninpia_buf_gpu_va(op->_scratchBuffer, op->_scratchOffset);
                scratchAvail = static_cast<uint64_t>(op->_scratchBuffer->_length - op->_scratchOffset);
            }
            if (scratchAvail < reqSz.buildScratchBufferSize) {
                ninpia_bo_t *tScratch = nullptr;
                rc = ninpia_alloc_mtl_bo_for_device(_device, reqSz.buildScratchBufferSize, 4096ull,
                                                 MTLStorageModePrivate, 0u, false, &tScratch);
                if (rc != 0 || !tScratch) {
                    if (tScratch) ninpia_bo_free(_device->_dev, tScratch);
                    if (outErr) *outErr = @"M9E failed to allocate transient BVH scratch BO";
                    rc = ENOMEM;
                    break;
                }
                ctx.extra_bos.push_back(tScratch);
                scratchBaseVa = ninpia_va_canonical(tScratch->gpu_va);
                scratchAvail = tScratch->size;
            }

            if ([desc isKindOfClass:[MTLPrimitiveAccelerationStructureDescriptor class]]) {
                MTLPrimitiveAccelerationStructureDescriptor *pd =
                    static_cast<MTLPrimitiveAccelerationStructureDescriptor *>(desc);
                uint64_t totalLeaves64 = 0ull;
                for (MTLAccelerationStructureGeometryDescriptor *gd in pd.geometryDescriptors) {
                    uint64_t add = 0ull;
                    if ([gd isKindOfClass:[MTLAccelerationStructureTriangleGeometryDescriptor class]]) {
                        add = static_cast<uint64_t>(
                            static_cast<MTLAccelerationStructureTriangleGeometryDescriptor *>(gd).triangleCount);
                    } else if ([gd isKindOfClass:[MTLAccelerationStructureBoundingBoxGeometryDescriptor class]]) {
                        add = static_cast<uint64_t>(
                            static_cast<MTLAccelerationStructureBoundingBoxGeometryDescriptor *>(gd).boundingBoxCount);
                    }
                    if (add > NINPIA_BVH_MAX_LEAVES || totalLeaves64 > NINPIA_BVH_MAX_LEAVES - add) {
                        if (outErr) *outErr = @"M9E BLAS primitive count exceeds 16M limit";
                        rc = EINVAL;
                        break;
                    }
                    totalLeaves64 += add;
                }
                if (rc != 0) break;
                const uint32_t totalLeaves = static_cast<uint32_t>(totalLeaves64);
                const uint32_t totalBoxes = ninpia_bvh4_box_count(totalLeaves);
                const uint32_t leafByteOff = NINPIA_BVH_HEADER_BYTES + totalBoxes * NINPIA_BVH_BOX32_BYTES;

                uint32_t paddedN = (totalLeaves > 0u) ? totalLeaves : 1u;
                if (totalLeaves > 4u && totalLeaves <= 16384u) {
                    uint32_t p2 = 1u;
                    while (p2 < totalLeaves) p2 <<= 1u;
                    paddedN = p2;
                }
                const uint64_t boundsVa = scratchBaseVa;
                const uint64_t pingVa   = scratchBaseVa + 64ull;
                const uint64_t pingBytes = ((static_cast<uint64_t>(paddedN) * sizeof(NinpiaBvhBuildPrim)) + 63ull) & ~63ull;
                const uint64_t pongNeed = ((((static_cast<uint64_t>(paddedN) + 3ull) >> 2u) ?: 1ull) * sizeof(NinpiaBvhBuildPrim) + 63ull) & ~63ull;
                if (scratchAvail < 64ull + pingBytes + pongNeed) {
                    if (outErr) *outErr = @"M9E BLAS scratch buffer too small";
                    rc = EINVAL;
                    break;
                }
                const uint64_t pongVa   = pingVa + pingBytes;
                const uint64_t pongBytes = scratchAvail - 64ull - pingBytes;

                uint32_t baseLeaf = 0u;
                uint32_t geomIdx = 0u;
                for (MTLAccelerationStructureGeometryDescriptor *gd in pd.geometryDescriptors) {
                    const uint32_t gidFlags = (geomIdx & 0x0FFFFFFFu) |
                                              (gd.opaque ? NINPIA_BVH_GEOM_FLAG_OPAQUE : 0u);
                    const uint32_t iftOff = static_cast<uint32_t>(gd.intersectionFunctionTableOffset);

                    if ([gd isKindOfClass:[MTLAccelerationStructureTriangleGeometryDescriptor class]]) {
                        MTLAccelerationStructureTriangleGeometryDescriptor *td =
                            static_cast<MTLAccelerationStructureTriangleGeometryDescriptor *>(gd);
                        const uint32_t tcnt = static_cast<uint32_t>(td.triangleCount);
                        if (tcnt > 0u) {
                            NinpiaMTLBuffer *vbuf = [td.vertexBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                                                     ? static_cast<NinpiaMTLBuffer *>(td.vertexBuffer) : nil;
                            if (!vbuf || !vbuf->_bo || td.vertexBufferOffset >= vbuf->_length) {
                                if (outErr) *outErr = @"M9E triangle geometry missing valid vertexBuffer";
                                rc = EINVAL;
                                break;
                            }
                            uint32_t vfmt = 0u;
                            uint32_t defStride = 12u;
                            switch (td.vertexFormat) {
                            case MTLAttributeFormatFloat4: vfmt = 1u; defStride = 16u; break;
                            case MTLAttributeFormatHalf3:  vfmt = 2u; defStride = 6u;  break;
                            case MTLAttributeFormatHalf4:  vfmt = 3u; defStride = 8u;  break;
                            default:                       vfmt = 0u; defStride = 12u; break;
                            }
                            const uint32_t vstride = td.vertexStride ? static_cast<uint32_t>(td.vertexStride) : defStride;

                            NinpiaMTLBuffer *ibuf = [td.indexBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                                                     ? static_cast<NinpiaMTLBuffer *>(td.indexBuffer) : nil;
                            uint32_t itype = 0u;
                            uint64_t idxBufVa = ninpia_buf_gpu_va(vbuf, td.vertexBufferOffset);
                            uint64_t idxBufLen = static_cast<uint64_t>(vbuf->_length - td.vertexBufferOffset);
                            if (ibuf && ibuf->_bo && td.indexBufferOffset < ibuf->_length) {
                                itype = (td.indexType == MTLIndexTypeUInt16) ? 1u : 2u;
                                idxBufVa = ninpia_buf_gpu_va(ibuf, td.indexBufferOffset);
                                idxBufLen = static_cast<uint64_t>(ibuf->_length - td.indexBufferOffset);
                            }

                            NinpiaMTLBuffer *xbuf = [td.transformationMatrixBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                                                     ? static_cast<NinpiaMTLBuffer *>(td.transformationMatrixBuffer) : nil;
                            uint32_t hasXform = 0u;
                            uint32_t rowMajor = 0u;
                            uint64_t xbVa = idxBufVa;
                            uint64_t xbLen = idxBufLen;
                            if (xbuf && xbuf->_bo && td.transformationMatrixBufferOffset < xbuf->_length) {
                                hasXform = 1u;
                                xbVa = ninpia_buf_gpu_va(xbuf, td.transformationMatrixBufferOffset);
                                xbLen = static_cast<uint64_t>(xbuf->_length - td.transformationMatrixBufferOffset);
                                if ([td respondsToSelector:@selector(transformationMatrixLayout)] &&
                                    td.transformationMatrixLayout == MTLMatrixLayoutRowMajor) {
                                    rowMajor = 1u;
                                }
                            }

                            NinpiaBvhEmitTriParams tp{};
                            tp.tri_count         = tcnt;
                            tp.base_leaf_idx     = baseLeaf;
                            tp.leaf_byte_offset  = leafByteOff;
                            tp.vtx_stride        = vstride;
                            tp.vtx_fmt           = vfmt;
                            tp.idx_type          = itype;
                            tp.geom_id_and_flags = gidFlags;
                            tp.ift_offset        = iftOff;
                            tp.has_xform         = hasXform;
                            tp.xform_row_major   = rowMajor;

                            void *tpCpu = nullptr;
                            uint64_t tpVa = 0ull;
                            rc = ctx.alloc_ring(sizeof(tp), 16u, &tpCpu, &tpVa);
                            if (rc != 0) break;
                            memcpy(tpCpu, &tp, sizeof(tp));

                            uint64_t bVas[6] = {
                                tpVa,
                                ninpia_buf_gpu_va(vbuf, td.vertexBufferOffset),
                                idxBufVa,
                                xbVa,
                                asVa,
                                pingVa
                            };
                            uint64_t bLens[6] = {
                                sizeof(tp),
                                static_cast<uint64_t>(vbuf->_length - td.vertexBufferOffset),
                                idxBufLen,
                                xbLen,
                                asSize,
                                pingBytes
                            };
                            rc = ninpia_bvh_emit_dispatch(_device, ctx, cb, ibVa, cbOpen,
                                                       @"ninpia_bvh_emit_tri_leaves", bVas, bLens, 6u,
                                                       (tcnt + 63u) / 64u, 64u, outErr);
                            if (rc != 0) break;
                            baseLeaf += tcnt;
                        }
                    } else if ([gd isKindOfClass:[MTLAccelerationStructureBoundingBoxGeometryDescriptor class]]) {
                        MTLAccelerationStructureBoundingBoxGeometryDescriptor *bd =
                            static_cast<MTLAccelerationStructureBoundingBoxGeometryDescriptor *>(gd);
                        const uint32_t bcnt = static_cast<uint32_t>(bd.boundingBoxCount);
                        if (bcnt > 0u) {
                            NinpiaMTLBuffer *abuf = [bd.boundingBoxBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                                                     ? static_cast<NinpiaMTLBuffer *>(bd.boundingBoxBuffer) : nil;
                            if (!abuf || !abuf->_bo || bd.boundingBoxBufferOffset >= abuf->_length) {
                                if (outErr) *outErr = @"M9E bounding box geometry missing valid buffer";
                                rc = EINVAL;
                                break;
                            }
                            NinpiaBvhEmitAabbParams ap{};
                            ap.aabb_count        = bcnt;
                            ap.base_leaf_idx     = baseLeaf;
                            ap.leaf_byte_offset  = leafByteOff;
                            ap.aabb_stride       = bd.boundingBoxStride ? static_cast<uint32_t>(bd.boundingBoxStride) : 24u;
                            ap.geom_id_and_flags = gidFlags;
                            ap.ift_offset        = iftOff;

                            void *apCpu = nullptr;
                            uint64_t apVa = 0ull;
                            rc = ctx.alloc_ring(sizeof(ap), 16u, &apCpu, &apVa);
                            if (rc != 0) break;
                            memcpy(apCpu, &ap, sizeof(ap));

                            uint64_t bVas[4] = {
                                apVa,
                                ninpia_buf_gpu_va(abuf, bd.boundingBoxBufferOffset),
                                asVa,
                                pingVa
                            };
                            uint64_t bLens[4] = {
                                sizeof(ap),
                                static_cast<uint64_t>(abuf->_length - bd.boundingBoxBufferOffset),
                                asSize,
                                pingBytes
                            };
                            rc = ninpia_bvh_emit_dispatch(_device, ctx, cb, ibVa, cbOpen,
                                                       @"ninpia_bvh_emit_aabb_leaves", bVas, bLens, 4u,
                                                       (bcnt + 63u) / 64u, 64u, outErr);
                            if (rc != 0) break;
                            baseLeaf += bcnt;
                        }
                    }
                    ++geomIdx;
                }
                if (rc != 0) break;

                rc = ninpia_bvh_build_tree_gpu(_device, ctx, cb, ibVa, cbOpen,
                                            asVa, asSize, boundsVa,
                                            pingVa, pingBytes, pongVa, pongBytes,
                                            totalLeaves, totalBoxes,
                                            NINPIA_BVH_TYPE_BLAS, NINPIA_BVH_TRI_BYTES,
                                            !isRefit, outErr);
                if (rc != 0) break;

            } else if ([desc isKindOfClass:[MTLInstanceAccelerationStructureDescriptor class]] ||
                       [desc isKindOfClass:[MTLIndirectInstanceAccelerationStructureDescriptor class]]) {
                const bool isIndirect = [desc isKindOfClass:[MTLIndirectInstanceAccelerationStructureDescriptor class]];
                NinpiaMTLBuffer *instBuf = nil;
                NSUInteger instBufOff = 0u;
                NSUInteger instStride = 0u;
                uint32_t instCount = 0u;
                uint32_t descType = 0u;
                uint32_t rowMajor = 0u;
                NSArray<id<MTLAccelerationStructure>> *blasList = nil;

                if (!isIndirect) {
                    MTLInstanceAccelerationStructureDescriptor *id_d =
                        static_cast<MTLInstanceAccelerationStructureDescriptor *>(desc);
                    if (id_d.instanceCount > NINPIA_BVH_MAX_LEAVES) {
                        if (outErr) *outErr = @"M9E TLAS instanceCount exceeds 16M limit";
                        rc = EINVAL;
                        break;
                    }
                    instBuf = [id_d.instanceDescriptorBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                                  ? static_cast<NinpiaMTLBuffer *>(id_d.instanceDescriptorBuffer) : nil;
                    instBufOff = id_d.instanceDescriptorBufferOffset;
                    instStride = id_d.instanceDescriptorStride;
                    instCount = static_cast<uint32_t>(id_d.instanceCount);
                    blasList = id_d.instancedAccelerationStructures;
                    if (id_d.instanceDescriptorType == MTLAccelerationStructureInstanceDescriptorTypeUserID) {
                        descType = 1u;
                    } else if (id_d.instanceDescriptorType == MTLAccelerationStructureInstanceDescriptorTypeIndirect) {
                        descType = 3u;
                    }
                    if ([id_d respondsToSelector:@selector(instanceTransformationMatrixLayout)] &&
                        id_d.instanceTransformationMatrixLayout == MTLMatrixLayoutRowMajor) {
                        rowMajor = 1u;
                    }
                } else {
                    MTLIndirectInstanceAccelerationStructureDescriptor *iid =
                        static_cast<MTLIndirectInstanceAccelerationStructureDescriptor *>(desc);
                    if (iid.maxInstanceCount > NINPIA_BVH_MAX_LEAVES) {
                        if (outErr) *outErr = @"M9E indirect TLAS maxInstanceCount exceeds 16M limit";
                        rc = EINVAL;
                        break;
                    }
                    instBuf = [iid.instanceDescriptorBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                                  ? static_cast<NinpiaMTLBuffer *>(iid.instanceDescriptorBuffer) : nil;
                    instBufOff = iid.instanceDescriptorBufferOffset;
                    instStride = iid.instanceDescriptorStride;
                    descType = 3u;
                    if ([iid respondsToSelector:@selector(instanceTransformationMatrixLayout)] &&
                        iid.instanceTransformationMatrixLayout == MTLMatrixLayoutRowMajor) {
                        rowMajor = 1u;
                    }
                    /* Read GPU-written instanceCount if buffer supplied */
                    NinpiaMTLBuffer *cntBuf = [iid.instanceCountBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                                               ? static_cast<NinpiaMTLBuffer *>(iid.instanceCountBuffer) : nil;
                    uint64_t cntEnd = 0ull;
                    if (cntBuf && cntBuf->_bo &&
                        add_u64_checked(iid.instanceCountBufferOffset, 4ull, &cntEnd) &&
                        cntEnd <= cntBuf->_length) {
                        if (cbOpen && cb.len_dw > 0u) {
                            rc = ctx.submit_async(NINPIA_AMDGPU_HW_IP_GFX, ibVa, &cb, nullptr);
                            cbOpen = false;
                            if (rc != 0) break;
                        }
                        rc = ctx.drain_all_slots();
                        if (rc != 0) break;
                        if (cntBuf->_bo->cpu_ptr) {
                            uint32_t c32 = 0u;
                            memcpy(&c32, static_cast<const uint8_t *>(cntBuf->_bo->cpu_ptr) +
                                             cntBuf->_boOffset + iid.instanceCountBufferOffset, 4u);
                            instCount = std::min<uint32_t>(c32, static_cast<uint32_t>(iid.maxInstanceCount));
                        } else {
                            void *stgCpu = nullptr;
                            uint64_t stgVa = 0ull;
                            rc = ctx.alloc_ring(16u, 16u, &stgCpu, &stgVa);
                            if (rc != 0) break;
                            pm4_cmdbuf_t scb{};
                            uint64_t sibVa = 0ull;
                            rc = ctx.begin_ib_slot(&scb, &sibVa);
                            if (rc != 0) break;
                            int erc = pm4_emit_dma_data_copy(&scb, ninpia_va_canonical(stgVa),
                                                             ninpia_buf_gpu_va(cntBuf, iid.instanceCountBufferOffset), 4u);
                            if (erc == 0) erc = pm4_emit_acquire_mem_gfx11(&scb, GFX11_GCR_CNTL_COMPUTE_ALL);
                            if (erc != 0) { rc = -erc; break; }
                            rc = ctx.submit_and_wait(NINPIA_AMDGPU_HW_IP_GFX, sibVa, &scb);
                            if (rc != 0) break;
                            uint32_t c32 = 0u;
                            memcpy(&c32, stgCpu, 4u);
                            instCount = std::min<uint32_t>(c32, static_cast<uint32_t>(iid.maxInstanceCount));
                        }
                    } else {
                        instCount = static_cast<uint32_t>(iid.maxInstanceCount);
                    }
                }

                if (instStride == 0u) {
                    if (descType == 1u) instStride = sizeof(MTLAccelerationStructureUserIDInstanceDescriptor);
                    else if (descType == 3u) instStride = sizeof(MTLIndirectAccelerationStructureInstanceDescriptor);
                    else instStride = sizeof(MTLAccelerationStructureInstanceDescriptor);
                }

                const uint32_t totalBoxes = ninpia_bvh4_box_count(instCount);
                const uint32_t leafByteOff = NINPIA_BVH_HEADER_BYTES + totalBoxes * NINPIA_BVH_BOX32_BYTES;
                uint32_t paddedN = (instCount > 0u) ? instCount : 1u;
                if (instCount > 4u && instCount <= 16384u) {
                    uint32_t p2 = 1u;
                    while (p2 < instCount) p2 <<= 1u;
                    paddedN = p2;
                }
                const uint64_t boundsVa = scratchBaseVa;
                const uint64_t pingVa   = scratchBaseVa + 64ull;
                const uint64_t pingBytes = ((static_cast<uint64_t>(paddedN) * sizeof(NinpiaBvhBuildPrim)) + 63ull) & ~63ull;
                const uint64_t pongNeed = ((((static_cast<uint64_t>(paddedN) + 3ull) >> 2u) ?: 1ull) * sizeof(NinpiaBvhBuildPrim) + 63ull) & ~63ull;
                if (scratchAvail < 64ull + pingBytes + pongNeed) {
                    if (outErr) *outErr = @"M9E TLAS scratch buffer too small";
                    rc = EINVAL;
                    break;
                }
                const uint64_t pongVa   = pingVa + pingBytes;
                const uint64_t pongBytes = scratchAvail - 64ull - pingBytes;

                /* Populate GPU-synchronized BLAS summary table via CP-DMA (handles same-CB BLAS+TLAS!) */
                const uint32_t blasCnt = blasList ? static_cast<uint32_t>(blasList.count) : 0u;
                const uint64_t tblBytes = std::max<uint64_t>(sizeof(NinpiaBvhBlasSummary),
                                                             static_cast<uint64_t>(blasCnt) * sizeof(NinpiaBvhBlasSummary));
                void *tblCpu = nullptr;
                uint64_t tblVa = 0ull;
                if (tblBytes <= 65536ull) {
                    rc = ctx.alloc_ring(static_cast<uint32_t>(tblBytes), 64u, &tblCpu, &tblVa);
                    if (rc != 0) break;
                } else {
                    ninpia_bo_t *tTbl = nullptr;
                    rc = ninpia_alloc_mtl_bo_for_device(_device, tblBytes, 4096ull,
                                                     MTLStorageModeShared, 0u, true, &tTbl);
                    if (rc != 0 || !tTbl || !tTbl->cpu_ptr) {
                        if (tTbl) ninpia_bo_free(_device->_dev, tTbl);
                        rc = ENOMEM;
                        break;
                    }
                    ctx.extra_bos.push_back(tTbl);
                    tblCpu = tTbl->cpu_ptr;
                    tblVa = ninpia_va_canonical(tTbl->gpu_va);
                }
                memset(tblCpu, 0, tblBytes);
                NinpiaBvhBlasSummary *sumArr = static_cast<NinpiaBvhBlasSummary *>(tblCpu);

                for (uint32_t k = 0u; k < blasCnt; ++k) {
                    id<MTLAccelerationStructure> bObj = blasList[k];
                    if (![bObj isKindOfClass:[NinpiaMTLAccelerationStructure class]]) {
                        sumArr[k].root_node_id = NINPIA_BVH_INVALID_NODE;
                        continue;
                    }
                    NinpiaMTLAccelerationStructure *bas = static_cast<NinpiaMTLAccelerationStructure *>(bObj);
                    const uint64_t bva = [bas ninpiaGpuVA];
                    sumArr[k].blas_va = bva;
                    sumArr[k].bvh_offset = NINPIA_BVH_HEADER_BYTES;
                    sumArr[k].root_node_id = NINPIA_BVH_INVALID_NODE;
                    if (bva != 0ull) {
                        if (!cbOpen || (cb.cap_dw - cb.len_dw < 64u)) {
                            if (cbOpen && cb.len_dw > 0u) {
                                rc = ctx.submit_async(NINPIA_AMDGPU_HW_IP_GFX, ibVa, &cb, nullptr);
                                if (rc != 0) break;
                            }
                            rc = ctx.begin_ib_slot(&cb, &ibVa);
                            if (rc != 0) break;
                            cbOpen = true;
                        }
                        const uint64_t dstEntryVa = ninpia_va_canonical(tblVa + static_cast<uint64_t>(k) * sizeof(NinpiaBvhBlasSummary));
                        /* Copy header.bvh_offset (+8) & header.root_node_id (+12) -> summary +8 (8B) */
                        int erc = pm4_emit_dma_data_copy(&cb, dstEntryVa + 8ull, bva + 8ull, 8u);
                        /* Copy header.root_aabb[6] (+40) -> summary +16 (24B) */
                        if (erc == 0) erc = pm4_emit_dma_data_copy(&cb, dstEntryVa + 16ull, bva + 40ull, 24u);
                        if (erc != 0) { rc = -erc; break; }
                    }
                }
                if (rc != 0) break;
                if (blasCnt > 0u && cbOpen) {
                    int erc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
                    if (erc != 0) { rc = -erc; break; }
                }

                if (instCount > 0u) {
                    if (!instBuf || !instBuf->_bo || instBufOff >= instBuf->_length) {
                        if (outErr) *outErr = @"M9E TLAS missing valid instanceDescriptorBuffer";
                        rc = EINVAL;
                        break;
                    }
                    NinpiaBvhEmitInstParams ip{};
                    ip.inst_count       = instCount;
                    ip.leaf_byte_offset = leafByteOff;
                    ip.desc_stride      = static_cast<uint32_t>(instStride);
                    ip.desc_type        = descType;
                    ip.xform_row_major  = rowMajor;
                    ip.blas_table_count = blasCnt;

                    void *ipCpu = nullptr;
                    uint64_t ipVa = 0ull;
                    rc = ctx.alloc_ring(sizeof(ip), 16u, &ipCpu, &ipVa);
                    if (rc != 0) break;
                    memcpy(ipCpu, &ip, sizeof(ip));

                    uint64_t bVas[5] = {
                        ipVa,
                        ninpia_buf_gpu_va(instBuf, instBufOff),
                        tblVa,
                        asVa,
                        pingVa
                    };
                    uint64_t bLens[5] = {
                        sizeof(ip),
                        static_cast<uint64_t>(instBuf->_length - instBufOff),
                        tblBytes,
                        asSize,
                        pingBytes
                    };
                    rc = ninpia_bvh_emit_dispatch(_device, ctx, cb, ibVa, cbOpen,
                                               @"ninpia_bvh_emit_inst_leaves", bVas, bLens, 5u,
                                               (instCount + 63u) / 64u, 64u, outErr);
                    if (rc != 0) break;
                }

                rc = ninpia_bvh_build_tree_gpu(_device, ctx, cb, ibVa, cbOpen,
                                            asVa, asSize, boundsVa,
                                            pingVa, pingBytes, pongVa, pongBytes,
                                            instCount, totalBoxes,
                                            NINPIA_BVH_TYPE_TLAS, NINPIA_BVH_INST_BYTES,
                                            !isRefit, outErr);
                if (rc != 0) break;
            }
        } else if (op->_kind == NinpiaDisplayOpCopy) {
            if (!op->_srcAS || !op->_srcAS->_bo || !op->_dstAS || !op->_dstAS->_bo) {
                rc = EINVAL;
                break;
            }
            const uint64_t copySz = std::min<uint64_t>(op->_srcAS->_size, op->_dstAS->_size);
            if (copySz > 0ull) {
                if (!cbOpen) {
                    rc = ctx.begin_ib_slot(&cb, &ibVa);
                    if (rc != 0) break;
                    cbOpen = true;
                }
                rc = ctx.dma_copy_chunked(&cb, &ibVa, [op->_dstAS ninpiaGpuVA], [op->_srcAS ninpiaGpuVA], copySz);
                if (rc != 0) break;
                int erc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
                if (erc != 0) { rc = -erc; break; }
            }
        } else if (op->_kind == NinpiaDisplayOpWriteCompactedSize) {
            if (!op->_srcAS || !op->_srcAS->_bo || !op->_sizeBuffer || !op->_sizeBuffer->_bo) {
                rc = EINVAL;
                break;
            }
            const uint32_t szBytes = (op->_sizeDataType == MTLDataTypeULong) ? 8u : 4u;
            uint64_t szEnd = 0ull;
            if (!add_u64_checked(op->_sizeOffset, szBytes, &szEnd) || szEnd > op->_sizeBuffer->_length) {
                rc = EINVAL;
                break;
            }
            if (!cbOpen || (cb.cap_dw - cb.len_dw < 32u)) {
                if (cbOpen && cb.len_dw > 0u) {
                    rc = ctx.submit_async(NINPIA_AMDGPU_HW_IP_GFX, ibVa, &cb, nullptr);
                    if (rc != 0) break;
                }
                rc = ctx.begin_ib_slot(&cb, &ibVa);
                if (rc != 0) break;
                cbOpen = true;
            }
            /* Header +16 stores uint64_t compacted_size (little-endian: low 32 bits match uint32_t!) */
            int erc = pm4_emit_dma_data_copy(&cb,
                                             ninpia_buf_gpu_va(op->_sizeBuffer, op->_sizeOffset),
                                             [op->_srcAS ninpiaGpuVA] + 16ull,
                                             szBytes);
            if (erc == 0) erc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
            if (erc != 0) { rc = -erc; break; }
        } else if (op->_kind == NinpiaDisplayOpCopyAndCompact) {
            if (!op->_srcAS || !op->_srcAS->_bo || !op->_dstAS || !op->_dstAS->_bo) {
                rc = EINVAL;
                break;
            }
            if (cbOpen && cb.len_dw > 0u) {
                int erc = pm4_emit_cs_partial_flush(&cb);
                if (erc == 0) erc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
                if (erc != 0) { rc = -erc; break; }
                rc = ctx.submit_async(NINPIA_AMDGPU_HW_IP_GFX, ibVa, &cb, nullptr);
                cbOpen = false;
                if (rc != 0) break;
            }
            rc = ctx.drain_all_slots();
            if (rc != 0) break;
            uint64_t compSz = op->_srcAS->_size;
            if (op->_srcAS->_bo->cpu_ptr) {
                const NinpiaAccelStructHeader *hdr = reinterpret_cast<const NinpiaAccelStructHeader *>(
                    static_cast<const uint8_t *>(op->_srcAS->_bo->cpu_ptr) + op->_srcAS->_boOffset);
                if (hdr->magic == NINPIA_BVH_MAGIC && hdr->compacted_size >= NINPIA_BVH_HEADER_BYTES) {
                    compSz = hdr->compacted_size;
                }
            } else {
                void *stgCpu = nullptr;
                uint64_t stgVa = 0ull;
                rc = ctx.alloc_ring(16u, 16u, &stgCpu, &stgVa);
                if (rc != 0) break;
                pm4_cmdbuf_t scb{};
                uint64_t sibVa = 0ull;
                rc = ctx.begin_ib_slot(&scb, &sibVa);
                if (rc != 0) break;
                int erc = pm4_emit_dma_data_copy(&scb, ninpia_va_canonical(stgVa),
                                                 [op->_srcAS ninpiaGpuVA] + 16ull, 8u);
                if (erc == 0) erc = pm4_emit_acquire_mem_gfx11(&scb, GFX11_GCR_CNTL_COMPUTE_ALL);
                if (erc != 0) { rc = -erc; break; }
                rc = ctx.submit_and_wait(NINPIA_AMDGPU_HW_IP_GFX, sibVa, &scb);
                if (rc != 0) break;
                uint64_t c64 = 0ull;
                memcpy(&c64, stgCpu, 8u);
                if (c64 >= NINPIA_BVH_HEADER_BYTES) compSz = c64;
            }
            const uint64_t copySz = std::min<uint64_t>(compSz,
                                                       std::min<uint64_t>(op->_srcAS->_size, op->_dstAS->_size));
            if (copySz > 0ull) {
                rc = ctx.begin_ib_slot(&cb, &ibVa);
                if (rc != 0) break;
                cbOpen = true;
                rc = ctx.dma_copy_chunked(&cb, &ibVa, [op->_dstAS ninpiaGpuVA], [op->_srcAS ninpiaGpuVA], copySz);
                if (rc != 0) break;
                int erc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
                if (erc != 0) { rc = -erc; break; }
            }
        }
    }

    if (rc == 0 && cbOpen && cb.len_dw > 0u) {
        int erc = pm4_emit_cs_partial_flush(&cb);
        if (erc == 0) erc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
        if (erc != 0) {
            rc = -erc;
        } else {
            rc = ctx.submit_async(NINPIA_AMDGPU_HW_IP_GFX, ibVa, &cb, nullptr);
        }
    }
    return rc;
}

- (int)ninpiaExecResourceStateBatch:(NinpiaResourceStateBatch *)batch
                             ctx:(NinpiaExecCtx &)ctx
                          errMsg:(NSString **)outErr {
    if (!batch || batch->_ops.count == 0u) return 0;
    /* Drain ALL submit slots across queues before unmapping or recycling sparse PRT pages. */
    int drc = ctx.drain_all_slots();
    if (drc != 0) return drc;
    ninpia_bo_t *zeroBo = [_device ninpiaEnsureSparseZeroBo];
    if (!zeroBo) {
        if (outErr) *outErr = @"failed to allocate sparse zero page BO";
        return ENOMEM;
    }

    auto compute_tile_index = [](NinpiaMTLTexture *tex, uint32_t slice, uint32_t lvl,
                                 uint32_t tx, uint32_t ty, uint32_t tz,
                                 uint32_t *outIdx) -> bool {
        if (!tex || !tex->_isSparse || lvl >= tex->_sparseLayout.color.num_levels) return false;
        const ninpia_sparse_layout_t &sl = tex->_sparseLayout;
        const uint32_t totalSlices = static_cast<uint32_t>([tex ninpiaTotalSlices]);
        if (slice >= totalSlices) return false;
        const uint64_t sliceOff = static_cast<uint64_t>(slice) * sl.color.slice_size;
        const uint64_t lvlOff = sl.prt_level_offset[lvl];
        const uint32_t pitchBlks = sl.prt_level_pitch[lvl] ? sl.prt_level_pitch[lvl] : sl.color.pitch_pixels;
        const uint32_t twb = sl.tile_width_blks ? sl.tile_width_blks : 1u;
        const uint32_t thb = sl.tile_height_blks ? sl.tile_height_blks : 1u;
        const uint32_t tdb = sl.tile_depth_blks ? sl.tile_depth_blks : 1u;
        const uint32_t mwBlks = (sl.color.mips[lvl].width + sl.color.blk_w - 1u) / sl.color.blk_w;
        const uint32_t mhBlks = (sl.color.mips[lvl].height + sl.color.blk_h - 1u) / sl.color.blk_h;
        const uint32_t md = sl.color.mips[lvl].depth ? sl.color.mips[lvl].depth : 1u;
        const uint32_t tilesX = std::max(1u, (std::max(pitchBlks, mwBlks) + twb - 1u) / twb);
        const uint32_t tilesY = std::max(1u, (mhBlks + thb - 1u) / thb);
        const uint32_t tilesZ = std::max(1u, (md + tdb - 1u) / tdb);
        if (tx >= tilesX || ty >= tilesY || tz >= tilesZ) return false;
        const uint64_t tileByteOff = sliceOff + lvlOff +
                                     (static_cast<uint64_t>(tz * tilesY + ty) * tilesX + tx) *
                                         NINPIA_SPARSE_TILE_BYTES;
        const uint64_t idx64 = tileByteOff / NINPIA_SPARSE_TILE_BYTES;
        if (idx64 >= tex->_sparseTileCount) return false;
        *outIdx = static_cast<uint32_t>(idx64);
        return true;
    };

    auto apply_tile_mode = [&](NinpiaMTLTexture *tex, uint32_t ti, MTLSparseTextureMappingMode mode) -> int {
        if (!tex || !tex->_isSparse || !tex->_sparseTiles || ti >= tex->_sparseTileCount || !tex->_heap || !tex->_heap->_bo) {
            return EINVAL;
        }
        NinpiaSparseTileEntry &e = tex->_sparseTiles[ti];
        const uint64_t tva = tex->_gpuVA + static_cast<uint64_t>(ti) * NINPIA_SPARSE_TILE_BYTES;
        if (mode == MTLSparseTextureMappingModeMap) {
            if (e.isMapped) return 0;
            const uint32_t hSlot = [tex->_heap ninpiaAllocSparseTile];
            if (hSlot == UINT32_MAX) {
                return 0;
            }
            const uint64_t hOff = static_cast<uint64_t>(hSlot) * NINPIA_SPARSE_TILE_BYTES;
            int urc = ninpia_va_unmap_bo_range(_device->_dev, e.mappedHandle, tva, e.mappedOffset, NINPIA_SPARSE_TILE_BYTES);
            if (urc != 0) {
                [tex->_heap ninpiaFreeSparseTile:hSlot];
                return urc;
            }
            int mrc = ninpia_va_map_bo_range(_device->_dev, tex->_heap->_bo->handle, tva, hOff, NINPIA_SPARSE_TILE_BYTES, 0u);
            if (mrc != 0) {
                (void)ninpia_va_map_bo_range(_device->_dev, zeroBo->handle, tva, 0ull, NINPIA_SPARSE_TILE_BYTES, 0u);
                [tex->_heap ninpiaFreeSparseTile:hSlot];
                return mrc;
            }
            e.mappedHandle = tex->_heap->_bo->handle;
            e.mappedOffset = hOff;
            e.heapTileIdx = hSlot;
            e.isMapped = true;
        } else {
            if (!e.isMapped) return 0;
            int urc = ninpia_va_unmap_bo_range(_device->_dev, e.mappedHandle, tva, e.mappedOffset, NINPIA_SPARSE_TILE_BYTES);
            if (urc != 0) return urc;
            const uint32_t oldSlot = e.heapTileIdx;
            int mrc = ninpia_va_map_bo_range(_device->_dev, zeroBo->handle, tva, 0ull, NINPIA_SPARSE_TILE_BYTES, 0u);
            [tex->_heap ninpiaFreeSparseTile:oldSlot];
            e.mappedHandle = (mrc == 0) ? zeroBo->handle : 0u;
            e.mappedOffset = 0ull;
            e.heapTileIdx = UINT32_MAX;
            e.isMapped = false;
            if (mrc != 0) return mrc;
        }
        return 0;
    };

    auto level_tile_dims = [](NinpiaMTLTexture *tex, uint32_t lvl,
                              uint32_t *outX, uint32_t *outY, uint32_t *outZ) {
        const ninpia_sparse_layout_t &sl = tex->_sparseLayout;
        const uint32_t pitchBlks = sl.prt_level_pitch[lvl] ? sl.prt_level_pitch[lvl] : sl.color.pitch_pixels;
        const uint32_t twb = sl.tile_width_blks ? sl.tile_width_blks : 1u;
        const uint32_t thb = sl.tile_height_blks ? sl.tile_height_blks : 1u;
        const uint32_t tdb = sl.tile_depth_blks ? sl.tile_depth_blks : 1u;
        const uint32_t mwBlks = (sl.color.mips[lvl].width + sl.color.blk_w - 1u) / sl.color.blk_w;
        const uint32_t mhBlks = (sl.color.mips[lvl].height + sl.color.blk_h - 1u) / sl.color.blk_h;
        const uint32_t md = sl.color.mips[lvl].depth ? sl.color.mips[lvl].depth : 1u;
        *outX = std::max(1u, (std::max(pitchBlks, mwBlks) + twb - 1u) / twb);
        *outY = std::max(1u, (mhBlks + thb - 1u) / thb);
        *outZ = std::max(1u, (md + tdb - 1u) / tdb);
    };

    auto apply_region = [&](NinpiaMTLTexture *tex, MTLSparseTextureMappingMode mode,
                            MTLRegion r, uint32_t lvl, uint32_t slice) -> int {
        if (!tex || !tex->_isSparse) return 0;
        const ninpia_sparse_layout_t &sl = tex->_sparseLayout;
        const uint32_t totalSlices = static_cast<uint32_t>([tex ninpiaTotalSlices]);
        if (lvl >= sl.color.num_levels || slice >= totalSlices) return 0;
        if (lvl >= sl.first_mip_in_tail) {
            const uint64_t tailOff = (static_cast<uint64_t>(slice) * sl.color.slice_size +
                                      sl.prt_level_offset[sl.first_mip_in_tail]) &
                                     ~(NINPIA_SPARSE_TILE_BYTES - 1ull);
            const uint64_t firstTile64 = tailOff / NINPIA_SPARSE_TILE_BYTES;
            if (firstTile64 >= tex->_sparseTileCount) return 0;
            const uint32_t firstTile = static_cast<uint32_t>(firstTile64);
            const uint32_t tailTiles = static_cast<uint32_t>(
                std::max<uint64_t>(1ull, sl.tail_size_bytes / NINPIA_SPARSE_TILE_BYTES));
            for (uint32_t k = 0u; k < tailTiles && (firstTile + k) < tex->_sparseTileCount; ++k) {
                int rc = apply_tile_mode(tex, firstTile + k, mode);
                if (rc != 0) return rc;
            }
            return 0;
        }
        uint32_t tilesX = 1u, tilesY = 1u, tilesZ = 1u;
        level_tile_dims(tex, lvl, &tilesX, &tilesY, &tilesZ);
        if (r.origin.x >= tilesX || r.origin.y >= tilesY || r.origin.z >= tilesZ) return 0;
        const uint32_t nx = static_cast<uint32_t>(std::min<NSUInteger>(r.size.width,  tilesX - r.origin.x));
        const uint32_t ny = static_cast<uint32_t>(std::min<NSUInteger>(r.size.height, tilesY - r.origin.y));
        const uint32_t nz = static_cast<uint32_t>(std::min<NSUInteger>(r.size.depth,  tilesZ - r.origin.z));
        for (uint32_t dz = 0u; dz < nz; ++dz) {
            for (uint32_t dy = 0u; dy < ny; ++dy) {
                for (uint32_t dx = 0u; dx < nx; ++dx) {
                    uint32_t ti = 0u;
                    if (compute_tile_index(tex, slice, lvl,
                                           static_cast<uint32_t>(r.origin.x) + dx,
                                           static_cast<uint32_t>(r.origin.y) + dy,
                                           static_cast<uint32_t>(r.origin.z) + dz,
                                           &ti)) {
                        int rc = apply_tile_mode(tex, ti, mode);
                        if (rc != 0) return rc;
                    }
                }
            }
        }
        return 0;
    };

    for (NinpiaResourceStateOp *op in batch->_ops) {
        if (op->_kind == NinpiaResourceStateOpUpdateDirect) {
            int rc = apply_region(op->_texture, op->_mode, op->_region,
                                  static_cast<uint32_t>(op->_mipLevel),
                                  static_cast<uint32_t>(op->_slice));
            if (rc != 0) {
                if (outErr) *outErr = [NSString stringWithFormat:@"sparse texture mapping update failed (%d)", rc];
                return rc;
            }
        } else if (op->_kind == NinpiaResourceStateOpUpdateIndirect) {
            NinpiaMTLBuffer *ib = op->_indirectBuffer;
            uint64_t indEnd = 0ull;
            if (!ib || !ib->_bo ||
                !add_u64_checked(op->_indirectOffset, 4ull, &indEnd) ||
                indEnd > ib->_length) {
                if (outErr) *outErr = @"sparse indirect mapping buffer invalid";
                return EINVAL;
            }
            std::vector<uint8_t> tmp;
            const uint8_t *base = ninpia_buf_cpu_ptr(ib);
            size_t avail = static_cast<size_t>(ib->_length - op->_indirectOffset);
            if (!base) {
                const size_t capRead = std::min<size_t>(avail, 4u + 256u * sizeof(MTLMapIndirectArguments));
                void *stgCpu = nullptr;
                uint64_t stgVa = 0ull;
                int arc = ctx.alloc_ring(capRead, 16u, &stgCpu, &stgVa);
                if (arc != 0) return arc;
                pm4_cmdbuf_t rcb{};
                uint64_t rib_va = 0ull;
                arc = ctx.begin_ib_slot(&rcb, &rib_va);
                if (arc != 0) return arc;
                int erc = pm4_emit_acquire_mem_gfx11(&rcb, GFX11_GCR_CNTL_COMPUTE_ALL);
                if (erc == 0) {
                    erc = pm4_emit_dma_data_copy(&rcb, ninpia_va_canonical(stgVa),
                                                 ninpia_va_canonical(ninpia_buf_gpu_va(ib, op->_indirectOffset)),
                                                 static_cast<uint32_t>(capRead));
                }
                if (erc == 0) erc = pm4_emit_acquire_mem_gfx11(&rcb, GFX11_GCR_CNTL_COMPUTE_ALL);
                if (erc != 0) return -erc;
                arc = ctx.submit_and_wait(NINPIA_AMDGPU_HW_IP_GFX, rib_va, &rcb);
                if (arc != 0) return arc;
                tmp.assign(static_cast<const uint8_t *>(stgCpu),
                           static_cast<const uint8_t *>(stgCpu) + capRead);
                base = tmp.data();
                avail = capRead;
            } else {
                base += op->_indirectOffset;
            }
            uint32_t numMappings = 0u;
            memcpy(&numMappings, base, 4u);
            const size_t maxFit = (avail - 4u) / sizeof(MTLMapIndirectArguments);
            if (numMappings > maxFit) numMappings = static_cast<uint32_t>(maxFit);
            for (uint32_t mi = 0u; mi < numMappings; ++mi) {
                MTLMapIndirectArguments a{};
                memcpy(&a, base + 4u + static_cast<size_t>(mi) * sizeof(a), sizeof(a));
                MTLRegion r = MTLRegionMake3D(a.regionOriginX, a.regionOriginY, a.regionOriginZ,
                                              a.regionSizeWidth, a.regionSizeHeight, a.regionSizeDepth);
                int rc = apply_region(op->_texture, op->_mode, r, a.mipMapLevel, a.sliceId);
                if (rc != 0) {
                    if (outErr) *outErr = [NSString stringWithFormat:@"sparse indirect mapping failed (%d)", rc];
                    return rc;
                }
            }
        } else if (op->_kind == NinpiaResourceStateOpMove) {
            NinpiaMTLTexture *st = op->_texture;
            NinpiaMTLTexture *dt = op->_dstTexture;
            if (!st || !dt || !st->_isSparse || !dt->_isSparse || st->_heap != dt->_heap ||
                !st->_heap || !st->_heap->_bo ||
                op->_mipLevel >= st->_sparseLayout.color.num_levels ||
                op->_dstLevel >= dt->_sparseLayout.color.num_levels) {
                continue;
            }
            uint32_t stx = 1u, sty = 1u, stz = 1u, dtx = 1u, dty = 1u, dtz = 1u;
            level_tile_dims(st, static_cast<uint32_t>(op->_mipLevel), &stx, &sty, &stz);
            level_tile_dims(dt, static_cast<uint32_t>(op->_dstLevel), &dtx, &dty, &dtz);
            if (op->_region.origin.x >= stx || op->_region.origin.y >= sty || op->_region.origin.z >= stz ||
                op->_dstOrigin.x >= dtx || op->_dstOrigin.y >= dty || op->_dstOrigin.z >= dtz) {
                continue;
            }
            const uint32_t mx = static_cast<uint32_t>(std::min<NSUInteger>(
                op->_region.size.width, std::min<NSUInteger>(stx - op->_region.origin.x, dtx - op->_dstOrigin.x)));
            const uint32_t my = static_cast<uint32_t>(std::min<NSUInteger>(
                op->_region.size.height, std::min<NSUInteger>(sty - op->_region.origin.y, dty - op->_dstOrigin.y)));
            const uint32_t mz = static_cast<uint32_t>(std::min<NSUInteger>(
                op->_region.size.depth, std::min<NSUInteger>(stz - op->_region.origin.z, dtz - op->_dstOrigin.z)));
            for (uint32_t dz = 0u; dz < mz; ++dz) {
                for (uint32_t dy = 0u; dy < my; ++dy) {
                    for (uint32_t dx = 0u; dx < mx; ++dx) {
                        uint32_t sti = 0u, dti = 0u;
                        if (!compute_tile_index(st, static_cast<uint32_t>(op->_slice),
                                                static_cast<uint32_t>(op->_mipLevel),
                                                static_cast<uint32_t>(op->_region.origin.x) + dx,
                                                static_cast<uint32_t>(op->_region.origin.y) + dy,
                                                static_cast<uint32_t>(op->_region.origin.z) + dz,
                                                &sti) ||
                            !compute_tile_index(dt, static_cast<uint32_t>(op->_dstSlice),
                                                static_cast<uint32_t>(op->_dstLevel),
                                                static_cast<uint32_t>(op->_dstOrigin.x) + dx,
                                                static_cast<uint32_t>(op->_dstOrigin.y) + dy,
                                                static_cast<uint32_t>(op->_dstOrigin.z) + dz,
                                                &dti)) {
                            continue;
                        }
                        NinpiaSparseTileEntry &se = st->_sparseTiles[sti];
                        NinpiaSparseTileEntry &de = dt->_sparseTiles[dti];
                        if (!se.isMapped || de.isMapped) continue;
                        const uint64_t sva = st->_gpuVA + static_cast<uint64_t>(sti) * NINPIA_SPARSE_TILE_BYTES;
                        const uint64_t dva = dt->_gpuVA + static_cast<uint64_t>(dti) * NINPIA_SPARSE_TILE_BYTES;
                        const uint32_t movedSlot = se.heapTileIdx;
                        const uint64_t movedOff = se.mappedOffset;
                        const uint32_t movedHandle = se.mappedHandle;
                        int rc = ninpia_va_unmap_bo_range(_device->_dev, movedHandle, sva, movedOff, NINPIA_SPARSE_TILE_BYTES);
                        if (rc != 0) return rc;
                        rc = ninpia_va_map_bo_range(_device->_dev, zeroBo->handle, sva, 0ull, NINPIA_SPARSE_TILE_BYTES, 0u);
                        se.mappedHandle = (rc == 0) ? zeroBo->handle : 0u;
                        se.mappedOffset = 0ull;
                        se.heapTileIdx = UINT32_MAX;
                        se.isMapped = false;
                        if (rc != 0) {
                            [st->_heap ninpiaFreeSparseTile:movedSlot];
                            return rc;
                        }
                        rc = ninpia_va_unmap_bo_range(_device->_dev, de.mappedHandle, dva, de.mappedOffset, NINPIA_SPARSE_TILE_BYTES);
                        if (rc != 0) {
                            [st->_heap ninpiaFreeSparseTile:movedSlot];
                            return rc;
                        }
                        rc = ninpia_va_map_bo_range(_device->_dev, movedHandle, dva, movedOff, NINPIA_SPARSE_TILE_BYTES, 0u);
                        if (rc != 0) {
                            (void)ninpia_va_map_bo_range(_device->_dev, zeroBo->handle, dva, 0ull, NINPIA_SPARSE_TILE_BYTES, 0u);
                            de.mappedHandle = zeroBo->handle;
                            de.mappedOffset = 0ull;
                            [st->_heap ninpiaFreeSparseTile:movedSlot];
                            return rc;
                        }
                        de.mappedHandle = movedHandle;
                        de.mappedOffset = movedOff;
                        de.heapTileIdx = movedSlot;
                        de.isMapped = true;
                    }
                }
            }
        }
    }
    return 0;
}

- (int)ninpiaExecEventBatch:(NinpiaEventBatch *)batch errMsg:(NSString **)outErr {
    id<MTLEvent> ev = batch->_event;
    if (!ev) return 0;

    if (batch->_isSignal) {
        if ([ev isKindOfClass:[NinpiaMTLSharedEvent class]]) {
            NinpiaMTLSharedEvent *se = static_cast<NinpiaMTLSharedEvent *>(ev);
            /* GPU-side encodeSignalEvent: is monotonic per Metal specification. */
            [se ninpiaSignalMonotonic:batch->_value];
        } else if ([ev isKindOfClass:[NinpiaMTLEvent class]]) {
            NinpiaMTLEvent *me = static_cast<NinpiaMTLEvent *>(ev);
            if (me->_syncInit) {
                pthread_mutex_lock(&me->_mutex);
                if (batch->_value > me->_signaledValue) {
                    me->_signaledValue = batch->_value;
                }
                pthread_cond_broadcast(&me->_cond);
                pthread_mutex_unlock(&me->_mutex);
            } else if (batch->_value > me->_signaledValue) {
                me->_signaledValue = batch->_value;
            }
        } else if ([ev conformsToProtocol:@protocol(MTLSharedEvent)]) {
            id<MTLSharedEvent> se = static_cast<id<MTLSharedEvent>>(ev);
            if (batch->_value > se.signaledValue) {
                se.signaledValue = batch->_value;
            }
        }
        return 0;
    }

    /* Monotonic wait until signaledValue >= batch->_value (bounded by 10s). */
    static constexpr uint64_t kEvWaitCapNs = 10000000000ull;
    const uint64_t start_ns = ninpia_monotonic_ns();
    auto make_step_rel = [&](struct timespec *out_rel) -> bool {
        const uint64_t elapsed = ninpia_monotonic_ns() - start_ns;
        if (elapsed >= kEvWaitCapNs) return false;
        const uint64_t rem = kEvWaitCapNs - elapsed;
        const uint64_t step = std::min<uint64_t>(rem, 5000000ull);
        out_rel->tv_sec = static_cast<time_t>(step / 1000000000ull);
        out_rel->tv_nsec = static_cast<long>(step % 1000000000ull);
        return true;
    };

    if ([ev isKindOfClass:[NinpiaMTLSharedEvent class]]) {
        NinpiaMTLSharedEvent *se = static_cast<NinpiaMTLSharedEvent *>(ev);
        if (se->_ioSharedEvent) {
            if (![se waitUntilSignaledValue:batch->_value timeoutMS:10000ull]) {
                if (outErr) *outErr = @"timed out waiting for NinpiaMTLSharedEvent";
                return ETIMEDOUT;
            }
            return 0;
        }
        if (se->_syncInit) {
            pthread_mutex_lock(&se->_mutex);
            while (se->_signaledValue < batch->_value) {
                struct timespec rel{};
                if (!make_step_rel(&rel)) {
                    pthread_mutex_unlock(&se->_mutex);
                    if (outErr) *outErr = @"timed out waiting for NinpiaMTLSharedEvent";
                    return ETIMEDOUT;
                }
                (void)pthread_cond_timedwait_relative_np(&se->_cond, &se->_mutex, &rel);
            }
            pthread_mutex_unlock(&se->_mutex);
        } else {
            while (se.signaledValue < batch->_value) {
                struct timespec rel{};
                if (!make_step_rel(&rel)) {
                    if (outErr) *outErr = @"timed out waiting for NinpiaMTLSharedEvent";
                    return ETIMEDOUT;
                }
                struct timespec nap{ 0, 1000000 };
                nanosleep(&nap, nullptr);
            }
        }
        return 0;
    }

    if ([ev isKindOfClass:[NinpiaMTLEvent class]]) {
        NinpiaMTLEvent *me = static_cast<NinpiaMTLEvent *>(ev);
        if (me->_syncInit) {
            pthread_mutex_lock(&me->_mutex);
            while (me->_signaledValue < batch->_value) {
                struct timespec rel{};
                if (!make_step_rel(&rel)) {
                    pthread_mutex_unlock(&me->_mutex);
                    if (outErr) *outErr = @"timed out waiting for NinpiaMTLEvent";
                    return ETIMEDOUT;
                }
                (void)pthread_cond_timedwait_relative_np(&me->_cond, &me->_mutex, &rel);
            }
            pthread_mutex_unlock(&me->_mutex);
        }
        return 0;
    }

    if ([ev conformsToProtocol:@protocol(MTLSharedEvent)]) {
        id<MTLSharedEvent> se = static_cast<id<MTLSharedEvent>>(ev);
        while (se.signaledValue < batch->_value) {
            struct timespec rel{};
            if (!make_step_rel(&rel)) {
                if (outErr) *outErr = @"timed out waiting for MTLSharedEvent";
                return ETIMEDOUT;
            }
            struct timespec nap{ 0, 1000000 };
            nanosleep(&nap, nullptr);
        }
    }
    return 0;
}

static void ninpia_collect_written_iosurfaces(NSArray *batchesToRun,
                                           std::vector<uint32_t> &outSurfIds,
                                           NSMutableSet<NinpiaMTLTexture *> *__strong &outDirectMultiPlane) {
    uint32_t seenStack[4];
    uint32_t seenStackN = 0u;
    std::unordered_set<uint32_t> seenBig;
    auto recordTex = [&](NinpiaMTLTexture *tex) {
        if (!tex) return;
        NinpiaMTLTexture *root = [tex ninpiaSyncRoot];
        if (!root || !root->_iosurface) return;
        const uint32_t sid = IOSurfaceGetID(root->_iosurface);
        if (sid != 0u) {
            bool inserted = false;
            if (seenBig.empty()) {
                bool found = false;
                for (uint32_t si = 0u; si < seenStackN; ++si) {
                    if (seenStack[si] == sid) {
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    if (seenStackN < 4u) {
                        seenStack[seenStackN++] = sid;
                        inserted = true;
                    } else {
                        for (uint32_t si = 0u; si < seenStackN; ++si) {
                            seenBig.insert(seenStack[si]);
                        }
                        inserted = seenBig.insert(sid).second;
                    }
                }
            } else {
                inserted = seenBig.insert(sid).second;
            }
            if (inserted) {
                outSurfIds.push_back(sid);
            }
        }
        if (!root->_iosurfaceShadow &&
            IOSurfaceGetPlaneCount(root->_iosurface) > 1u) {
            if (!outDirectMultiPlane) {
                outDirectMultiPlane = [NSMutableSet set];
            }
            [outDirectMultiPlane addObject:root];
        }
    };
    for (id batch in batchesToRun) {
        if ([batch isKindOfClass:[NinpiaRenderBatch class]]) {
            NinpiaRenderBatch *rb = static_cast<NinpiaRenderBatch *>(batch);
            for (uint32_t i = 0u; i < 8u; ++i) {
                if (rb->_colorTextures[i] && rb->_storeActions[i] != MTLStoreActionDontCare) {
                    recordTex(rb->_colorTextures[i]);
                }
                if (rb->_resolveTextures[i] &&
                    (rb->_storeActions[i] == MTLStoreActionMultisampleResolve ||
                     rb->_storeActions[i] == MTLStoreActionStoreAndMultisampleResolve)) {
                    recordTex(rb->_resolveTextures[i]);
                }
            }
            if (rb->_hasIOSurfTex) {
                for (const NinpiaRenderDrawRec &dc : rb->_draws) {
                    if (!dc.pso || !dc.fsState || !dc.fsState->hasIOSurfTex) continue;
                    const NinpiaTexEntry *td = dc.fsState->texData();
                    const uint32_t nt = dc.fsState->numTexs();
                    for (uint32_t ti = 0u; ti < nt; ++ti) {
                        NinpiaMTLTexture *tex = td[ti].tex;
                        const uint32_t t = td[ti].slot;
                        if (tex && tex->_iosurface &&
                            (ninpia_tex_mask_get(dc.pso->_ps.image_write_mask, t) ||
                             (dc.pso->_ps.uses_images && (tex->_usage & MTLTextureUsageShaderWrite)))) {
                            recordTex(tex);
                        }
                    }
                }
            }
        } else if ([batch isKindOfClass:[NinpiaBlitBatch class]]) {
            NinpiaBlitBatch *bb = static_cast<NinpiaBlitBatch *>(batch);
            for (const NinpiaBlitOpRec &opRef : bb->_ops) {
                const NinpiaBlitOpRec *op = &opRef;
                if (op->_kind == NinpiaBlitOpCopyBufToTex ||
                    op->_kind == NinpiaBlitOpCopyTexToTex ||
                    op->_kind == NinpiaBlitOpGenerateMipmaps) {
                    recordTex(op->_dstTex);
                }
            }
        } else if ([batch isKindOfClass:[NinpiaComputeBatch class]]) {
            NinpiaComputeBatch *cbBatch = static_cast<NinpiaComputeBatch *>(batch);
            if (cbBatch->_hasIOSurfTex) {
                for (const NinpiaComputeDispatchRec &dc : cbBatch->_dispatches) {
                    if (!dc.pso || !dc.state || !dc.state->hasIOSurfTex) continue;
                    const ninpia_compiled_shader_t *sh = &dc.pso->_compiled;
                    const NinpiaTexEntry *td = dc.state->texData();
                    const uint32_t nt = dc.state->numTexs();
                    for (uint32_t ti = 0u; ti < nt; ++ti) {
                        NinpiaMTLTexture *tex = td[ti].tex;
                        const uint32_t t = td[ti].slot;
                        const bool shWrites = (t < 128u) &&
                            (((sh->tex_write_mask[t >> 6] >> (t & 63u)) & 1ull) != 0ull);
                        if (tex && tex->_iosurface &&
                            (shWrites ||
                             (sh->uses_images && (tex->_usage & MTLTextureUsageShaderWrite)))) {
                            recordTex(tex);
                        }
                    }
                }
            }
        }
    }
}

- (void)ninpiaMarkScheduledWithKStart:(double)kStart
                       didSchedule:(bool *)ioDidSchedule
                        schedGroup:(dispatch_group_t __strong *)ioSchedGroup {
    if (!ioDidSchedule || *ioDidSchedule) return;
    *ioDidSchedule = true;
    NSArray<MTLCommandBufferHandler> *schedCopy = nil;
    pthread_mutex_lock(&self->_stateLock);
    self->_kernelStartTime = kStart;
    if (self->_status < MTLCommandBufferStatusScheduled) {
        self->_status = MTLCommandBufferStatusScheduled;
    }
    if (self->_scheduledHandlers.count > 0u) {
        schedCopy = [self->_scheduledHandlers copy];
        [self->_scheduledHandlers removeAllObjects];
    } else {
        self->_schedHandlersDone = true;
    }
    pthread_cond_broadcast(&self->_doneCond);
    pthread_mutex_unlock(&self->_stateLock);
    if (schedCopy.count > 0u) {
        /* v76: Use the queue's single serial _handlerQueue (when user supplied no custom
         * completionQueue) instead of waking 6 concurrent GCD threads + allocating a
         * dispatch_group_t per CB. Serial FIFO ordering guarantees completedHandlers run
         * strictly after scheduledHandlers with zero dispatch_group overhead. */
        NinpiaMTLCommandBuffer *cbSelf = self;
        dispatch_queue_t compQ = cbSelf->_queue ? [cbSelf->_queue completionQueue] : nil;
        const bool useSerialDefault = (compQ == nil && cbSelf->_queue != nil &&
                                       cbSelf->_queue->_handlerQueue != nil);
        dispatch_queue_t schedQ = compQ ?: (useSerialDefault
                                                ? cbSelf->_queue->_handlerQueue
                                                : dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
        dispatch_group_t g = useSerialDefault ? nil : dispatch_group_create();
        if (ioSchedGroup) *ioSchedGroup = g;
        if (g) dispatch_group_enter(g);
        dispatch_async(schedQ, ^{
            pthread_mutex_lock(&cbSelf->_stateLock);
            cbSelf->_schedHandlerThread = pthread_self();
            cbSelf->_hasSchedHandlerThread = true;
            pthread_mutex_unlock(&cbSelf->_stateLock);
            @try {
                for (MTLCommandBufferHandler h in schedCopy) {
                    h(cbSelf);
                }
            } @finally {
                pthread_mutex_lock(&cbSelf->_stateLock);
                cbSelf->_hasSchedHandlerThread = false;
                cbSelf->_schedHandlersDone = true;
                pthread_cond_broadcast(&cbSelf->_doneCond);
                pthread_mutex_unlock(&cbSelf->_stateLock);
                if (g) dispatch_group_leave(g);
            }
        });
    }
}

- (void)ninpiaFinalizeAfterExecWithRc:(int)rc
                            errMsg:(NSString *)errMsg
                            kStart:(double)kStart
                            gStart:(double)gStart
                              gEnd:(double)gEnd
                       didSchedule:(bool)didSchedule
                        schedGroup:(dispatch_group_t)schedGroup
                          heldSids:(std::vector<uint32_t> *)heldSids
                           batches:(NSArray *__strong *)batchesPtr
              directMultiPlaneOuts:(NSMutableSet<NinpiaMTLTexture *> *__strong *)mpPtr {
    double kEnd = 0.0;
    @autoreleasepool {
        if (heldSids && !heldSids->empty() && self->_device && self->_device->_dev) {
            ninpia_ws_surf_unmark_pending(self->_device->_dev, *heldSids);
            heldSids->clear();
        }

        kEnd = ninpia_monotonic_sec();
        NSArray<dispatch_block_t> *presentCopy = nil;
        if (rc == 0) {
            pthread_mutex_lock(&self->_stateLock);
            if (self->_presentations.count > 0u) {
                presentCopy = [self->_presentations copy];
                [self->_presentations removeAllObjects];
            }
            pthread_mutex_unlock(&self->_stateLock);
            if (presentCopy.count > 0u) {
                /* Preserve exact presentDrawable: ordering: Scheduled fires before present. */
                [self ninpiaMarkScheduledWithKStart:kStart didSchedule:&didSchedule schedGroup:&schedGroup];
                for (dispatch_block_t p in presentCopy) {
                    p();
                }
            }
        }

        /* M12D/M12E/M13A: Drop ALL encoded batches, temporary autoreleased objects, and captured
         * resource references inside this inner @autoreleasepool BEFORE broadcasting _doneCond
         * so [cb waitUntilCompleted] deterministically observes reclaimed MTLHeap/auto-heap
         * allocations immediately on wakeup. */
        {
            NSMutableArray *oldBatches = nil;
            NSMutableArray *oldRes = nil;
            pthread_mutex_lock(&self->_stateLock);
            oldBatches = self->_batches;
            self->_batches = nil;
            oldRes = self->_residencyRetained;
            self->_residencyRetained = nil;
            pthread_mutex_unlock(&self->_stateLock);
            if (self->_queue) {
                if (batchesPtr && *batchesPtr) {
                    [self->_queue ninpiaRecycleRenderBatches:*batchesPtr];
                } else if (oldBatches) {
                    [self->_queue ninpiaRecycleRenderBatches:oldBatches];
                }
            }
            [oldBatches removeAllObjects];
            oldBatches = nil;
            [oldRes removeAllObjects];
            oldRes = nil;
            if (batchesPtr) *batchesPtr = nil;
            if (mpPtr) *mpPtr = nil;
            presentCopy = nil;
        }
    } /* @autoreleasepool */

    NSArray<MTLCommandBufferHandler> *lateSchedCopy = nil;
    NSArray<MTLCommandBufferHandler> *compCopy = nil;
    bool needTailDispatch = false;
    pthread_mutex_lock(&self->_stateLock);
    if (self->_kernelStartTime == 0.0) {
        self->_kernelStartTime = kStart;
    }
    self->_gpuStartTime = gStart;
    self->_gpuEndTime = gEnd;
    self->_kernelEndTime = kEnd;
    if (rc == 0) {
        self->_status = MTLCommandBufferStatusCompleted;
        self->_error = nil;
    } else {
        self->_status = MTLCommandBufferStatusError;
        self->_error = ninpia_mtl_make_error(errMsg ?: @"command buffer execution failed", rc);
        [self->_presentations removeAllObjects];
    }
    self->_batches = nil;
    if (self->_scheduledHandlers.count > 0u) {
        lateSchedCopy = [self->_scheduledHandlers copy];
        [self->_scheduledHandlers removeAllObjects];
    }
    if (self->_completedHandlers.count > 0u) {
        compCopy = [self->_completedHandlers copy];
        [self->_completedHandlers removeAllObjects];
    }
    const bool schedStillPending = (didSchedule && !self->_schedHandlersDone);
    needTailDispatch = (lateSchedCopy.count > 0u || compCopy.count > 0u || schedStillPending);
    if (!needTailDispatch) {
        self->_schedHandlersDone = true;
        self->_compHandlersDone = true;
    } else if (lateSchedCopy.count == 0u && !schedStillPending) {
        self->_schedHandlersDone = true;
    }
    /* Broadcast so any re-entrant waitUntilCompleted from a running scheduledHandler
     * observes Completed/Error immediately, while external callers of waitUntilCompleted
     * remain blocked until _compHandlersDone is set after all completion handlers finish
     * (matching Apple _MTLCommandBuffer._completedCallbacksDone and preventing stack UAR
     * when callers capture stack references in addCompletedHandler: + waitUntilCompleted). */
    pthread_cond_broadcast(&self->_doneCond);
    pthread_mutex_unlock(&self->_stateLock);
    if (self->_device) {
        [self->_device ninpiaTrackCbFinish];
    }

    if (needTailDispatch) {
        NinpiaMTLCommandBuffer *cbSelf = self;
        dispatch_queue_t compQ = cbSelf->_queue ? [cbSelf->_queue completionQueue] : nil;
        dispatch_queue_t targetQ = compQ ?: ((cbSelf->_queue && cbSelf->_queue->_handlerQueue)
                                                 ? cbSelf->_queue->_handlerQueue
                                                 : dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
        dispatch_block_t runTail = ^{
            @try {
                if (lateSchedCopy.count > 0u) {
                    pthread_mutex_lock(&cbSelf->_stateLock);
                    cbSelf->_schedHandlerThread = pthread_self();
                    cbSelf->_hasSchedHandlerThread = true;
                    pthread_mutex_unlock(&cbSelf->_stateLock);
                    @try {
                        for (MTLCommandBufferHandler h in lateSchedCopy) {
                            h(cbSelf);
                        }
                    } @finally {
                        pthread_mutex_lock(&cbSelf->_stateLock);
                        cbSelf->_hasSchedHandlerThread = false;
                        cbSelf->_schedHandlersDone = true;
                        pthread_cond_broadcast(&cbSelf->_doneCond);
                        pthread_mutex_unlock(&cbSelf->_stateLock);
                    }
                }
                if (compCopy.count > 0u) {
                    pthread_mutex_lock(&cbSelf->_stateLock);
                    cbSelf->_compHandlerThread = pthread_self();
                    cbSelf->_hasCompHandlerThread = true;
                    pthread_mutex_unlock(&cbSelf->_stateLock);
                    for (MTLCommandBufferHandler h in compCopy) {
                        h(cbSelf);
                    }
                }
            } @finally {
                pthread_mutex_lock(&cbSelf->_stateLock);
                cbSelf->_hasSchedHandlerThread = false;
                cbSelf->_hasCompHandlerThread = false;
                cbSelf->_schedHandlersDone = true;
                cbSelf->_compHandlersDone = true;
                pthread_cond_broadcast(&cbSelf->_doneCond);
                pthread_mutex_unlock(&cbSelf->_stateLock);
            }
        };
        if (schedGroup) {
            dispatch_group_notify(schedGroup, targetQ, runTail);
        } else {
            dispatch_async(targetQ, runTail);
        }
    }
}

- (void)commit {
    NSArray *batchesToRun = nil;
    bool hasPresentations = false;
    pthread_mutex_lock(&_stateLock);
    if (_committed) {
        pthread_mutex_unlock(&_stateLock);
        return;
    }
    _committed = YES;
    _status = MTLCommandBufferStatusCommitted;
    batchesToRun = _batches;
    _batches = nil;
    hasPresentations = (_presentations.count > 0u);
    pthread_mutex_unlock(&_stateLock);

    NSArray<NinpiaMTLResidencySet *> *queueSets = _queue ? [_queue ninpiaResidencySetsSnapshot] : nil;
    if (queueSets.count > 0u) {
        NSMutableArray *qHeld = [NSMutableArray arrayWithCapacity:queueSets.count * 2u];
        for (NinpiaMTLResidencySet *rs in queueSets) {
            [qHeld addObject:rs];
            NSArray<id<MTLAllocation>> *snap = [rs ninpiaCommittedSnapshot];
            if (snap.count > 0u) [qHeld addObject:snap];
        }
        pthread_mutex_lock(&_stateLock);
        if (!_residencyRetained) _residencyRetained = qHeld;
        else [_residencyRetained addObjectsFromArray:qHeld];
        pthread_mutex_unlock(&_stateLock);
    }

    std::vector<uint32_t> writtenSids;
    NSMutableSet<NinpiaMTLTexture *> *directMultiPlaneOuts = nil;
    ninpia_collect_written_iosurfaces(batchesToRun, writtenSids, directMultiPlaneOuts);
    if (!writtenSids.empty()) {
        pthread_mutex_lock(&_stateLock);
        _writesIOSurfaces = YES;
        pthread_mutex_unlock(&_stateLock);
    }

    std::vector<uint32_t> wsHeldSids;
    bool wsAllowEarlySched = false;
    if (!writtenSids.empty() && _device && _device->_dev &&
        ninpia_ws_kernel_waits(_device->_dev)) {
        wsHeldSids = std::move(writtenSids);
        wsAllowEarlySched = ninpia_ws_surf_mark_pending(_device->_dev, wsHeldSids);
    }
    if (wsAllowEarlySched) {
        pthread_mutex_lock(&_stateLock);
        _wsAllowEarlySchedule = YES;
        pthread_mutex_unlock(&_stateLock);
    }

    NinpiaPendingCbItem item{};
    item.cb = self;
    item.batches = batchesToRun;
    item.directMultiPlaneOuts = directMultiPlaneOuts;
    item.heldSids = std::move(wsHeldSids);
    item.allowEarlySchedule = wsAllowEarlySched;
    {
        uint32_t gpuCnt = 0u;
        uint32_t sigCnt = 0u;
        bool seenSync = false;
        bool badSync = false;
        for (id b in batchesToRun) {
            if ([b isKindOfClass:[NinpiaEventBatch class]]) {
                NinpiaEventBatch *eb = static_cast<NinpiaEventBatch *>(b);
                seenSync = true;
                if (eb->_isSignal) ++sigCnt;
                else badSync = true;
            } else if ([b isKindOfClass:[NinpiaFenceBatch class]]) {
                NinpiaFenceBatch *fb = static_cast<NinpiaFenceBatch *>(b);
                seenSync = true;
                if (fb->_isSignal) ++sigCnt;
                else badSync = true;
            } else {
                if (seenSync) badSync = true;
                else ++gpuCnt;
            }
        }
        item.desc.gpu_batch_count = gpuCnt;
        item.desc.trailing_signal_count = sigCnt;
        item.desc.has_non_trailing_sync = badSync;
        item.desc.has_presentations = hasPresentations;
        item.desc.has_valid_device =
            (_device != nil && _device->_dev != nullptr && _device->_gpuLockInit);
    }

    if (_device) {
        [_device ninpiaTrackCbStart];
    }

    /* v77+v80: Enqueue onto per-queue C++ deque _pendingCbs (zero ObjC alloc/dealloc)
     * so _execQueue drains with 0ns latency when GPU is idle and adaptively coalesces
     * in-flight micro-bursts (2..8 compatible CBs -> 1 _gpuSubmitLock + 1 ninpia_submit_ibs). */
    if (_queue && _queue->_execQueue && _queue->_pendingLockInit) {
        [_queue ninpiaEnqueuePendingCbItem:std::move(item)];
        return;
    }

    dispatch_queue_t execQueue = (_queue && _queue->_execQueue)
                                     ? _queue->_execQueue
                                     : dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    auto boxedItem = std::make_shared<NinpiaPendingCbItem>(std::move(item));
    dispatch_async(execQueue, ^{
        [self ninpiaExecutePendingItem:std::move(*boxedItem)];
    });
}

- (void)ninpiaExecutePendingItem:(NinpiaPendingCbItem &&)item {
    __block NSArray *batchesToRun = item.batches;
    item.batches = nil;
    __block NSMutableSet<NinpiaMTLTexture *> *directMultiPlaneOuts = item.directMultiPlaneOuts;
    item.directMultiPlaneOuts = nil;
    __block std::vector<uint32_t> heldSids = std::move(item.heldSids);
    item.heldSids.clear();
    const bool allowEarlySched = item.allowEarlySchedule;
    item.cb = nil;

    const double kStart = ninpia_monotonic_sec();

    bool didSchedule = false;
    dispatch_group_t schedGroup = nil;

    int rc = 0;
    NSString *errMsg = nil;
    double gStart = 0.0;
    double gEnd = 0.0;

    @autoreleasepool {
        if (!self->_device || !self->_device->_dev || !self->_device->_gpuLockInit) {
            rc = EINVAL;
            errMsg = @"command buffer missing valid device";
        } else {
            gStart = ninpia_monotonic_sec();
            const NSUInteger nBatches = batchesToRun.count;
            NSUInteger bi = 0u;
            while (bi < nBatches && rc == 0) {
                id batch = batchesToRun[bi];
                if ([batch isKindOfClass:[NinpiaEventBatch class]]) {
                    /* Drain any prior pipelined CBs on _waitQueue before signaling/waiting
                     * events so an Event signal on CB #2 never overtakes CB #1. */
                    if (self->_queue) {
                        [self->_queue ninpiaDrainWaitQueue];
                    }
                    /* Event wait/signal NEVER holds _device->_gpuSubmitLock.
                     * Mark scheduled before blocking on a cross-CB event wait to avoid deadlocks. */
                    NinpiaEventBatch *eb = static_cast<NinpiaEventBatch *>(batch);
                    if (!eb->_isSignal) {
                        [self ninpiaMarkScheduledWithKStart:kStart
                                             didSchedule:&didSchedule
                                              schedGroup:&schedGroup];
                    }
                    rc = [self ninpiaExecEventBatch:batch errMsg:&errMsg];
                    ++bi;
                } else if ([batch isKindOfClass:[NinpiaFenceBatch class]]) {
                    if (self->_queue) {
                        [self->_queue ninpiaDrainWaitQueue];
                    }
                    /* Fence wait/signal NEVER holds _device->_gpuSubmitLock. */
                    NinpiaFenceBatch *fb = static_cast<NinpiaFenceBatch *>(batch);
                    if (fb->_fence) {
                        fb->_dispatched = YES;
                        if (fb->_isSignal) {
                            [fb->_fence ninpiaSignalNext];
                        } else {
                            /* Mark scheduled before blocking on a cross-CB fence wait to avoid deadlocks. */
                            [self ninpiaMarkScheduledWithKStart:kStart
                                                 didSchedule:&didSchedule
                                                  schedGroup:&schedGroup];
                            rc = [fb->_fence ninpiaWaitForGenerationAtLeast:fb->_waitGen
                                                               timeoutNS:10000000000ull];
                            if (rc != 0 && !errMsg) {
                                errMsg = (rc == ECANCELED)
                                             ? @"NinpiaMTLFence update was aborted or failed"
                                             : @"timed out waiting for NinpiaMTLFence";
                            }
                        }
                    }
                    ++bi;
                } else {
                    /* Coalesce consecutive GPU batches under a single _gpuSubmitLock + NinpiaExecCtx,
                     * then release _gpuSubmitLock BEFORE waiting on the final async seq so other
                     * queues/threads and subsequent CBs on this queue pipeline into the remaining
                     * 7 submit ring slots. */
                    uint64_t async_seq = 0u;
                    uint32_t async_slot = 0u;
                    ninpia_bo_t *async_ring_bo = nullptr;
                    ninpia_bo_t *async_ib_bo = nullptr;
                    NSMutableSet<NinpiaMTLTexture *> *dirtyShadowOuts = nil;
                    NSMutableArray<NinpiaMTLTexture *> *gpuShadowDone = nil;
                    NSMutableArray<NinpiaMTLTexture *> *cpuShadowOuts = nil;
                    NSMutableArray<NinpiaMTLTexture *> *dccClearKeep = nil;
                    /* Pre-compile any lazy compute/mesh/VS shader variants OUTSIDE _gpuSubmitLock
                     * so AIR->NIR->ACO compilation & disk cache never stalls other command queues. */
                    for (NSUInteger pi = bi; pi < nBatches; ++pi) {
                        id pb = batchesToRun[pi];
                        if ([pb isKindOfClass:[NinpiaEventBatch class]] ||
                            [pb isKindOfClass:[NinpiaFenceBatch class]]) {
                            break;
                        }
                        if ([pb isKindOfClass:[NinpiaComputeBatch class]]) {
                            NinpiaComputeBatch *cb = static_cast<NinpiaComputeBatch *>(pb);
                            for (const NinpiaComputeDispatchRec &d : cb->_dispatches) {
                                NinpiaMTLComputePipelineState *pso = d.pso;
                                if (!pso) continue;
                                const uint32_t tx = static_cast<uint32_t>(d.threadsPerTG.width ? d.threadsPerTG.width : 1u);
                                const uint32_t ty = static_cast<uint32_t>(d.threadsPerTG.height ? d.threadsPerTG.height : 1u);
                                const uint32_t tz = static_cast<uint32_t>(d.threadsPerTG.depth ? d.threadsPerTG.depth : 1u);
                                const bool partial = (!d.isIndirect && d.isDispatchThreads) &&
                                    ((d.gridDim.width % tx) != 0u || (d.gridDim.height % ty) != 0u || (d.gridDim.depth % tz) != 0u);
                                if (partial || tx != pso->_primaryWG[0] || ty != pso->_primaryWG[1] || tz != pso->_primaryWG[2]) {
                                    const ninpia_compiled_shader_t *tmpSh = nullptr;
                                    uint64_t tmpVa = 0ull;
                                    [pso ninpiaVariantForWGX:tx y:ty z:tz partialTg:partial ? YES : NO
                                                outShader:&tmpSh outIsaVa:&tmpVa error:nil];
                                }
                            }
                        } else if ([pb isKindOfClass:[NinpiaRenderBatch class]]) {
                            NinpiaRenderBatch *rb = static_cast<NinpiaRenderBatch *>(pb);
                            for (const NinpiaRenderDrawRec &dr : rb->_draws) {
                                NinpiaMTLRenderPipelineState *pso = dr.pso;
                                if (!pso) continue;
                                if (dr.isMeshDraw && pso->_isMeshPipeline) {
                                    const ninpia_compiled_vs_t *tmpMs = nullptr;
                                    uint64_t tmpVa = 0ull;
                                    [pso ninpiaMeshVariantForWGX:static_cast<uint32_t>(dr.threadsPerMeshTG.width)
                                                            y:static_cast<uint32_t>(dr.threadsPerMeshTG.height)
                                                            z:static_cast<uint32_t>(dr.threadsPerMeshTG.depth)
                                                        outMs:&tmpMs outVa:&tmpVa error:nil];
                                } else if (!dr.isMeshDraw && !dr.isCounterSample) {
                                    uint32_t pt = 0u, nvp = 3u;
                                    if (map_primitive_type(dr.primType, &pt, &nvp)) {
                                        const uint32_t primN = pso->_vs.num_verts_per_prim ? pso->_vs.num_verts_per_prim : 3u;
                                        if (nvp != primN) {
                                            const ninpia_compiled_vs_t *tmpVs = nullptr;
                                            uint64_t tmpVa = 0ull;
                                            [pso ninpiaVsVariantForNumVerts:nvp outVs:&tmpVs outVa:&tmpVa error:nil];
                                        }
                                    }
                                }
                            }
                        }
                    }

                    NSUInteger segEnd = bi;
                    while (segEnd < nBatches &&
                           ![batchesToRun[segEnd] isKindOfClass:[NinpiaEventBatch class]] &&
                           ![batchesToRun[segEnd] isKindOfClass:[NinpiaFenceBatch class]]) {
                        ++segEnd;
                    }
                    const bool segUseComp0 =
                        !item.desc.has_presentations &&
                        ninpia_batches_can_use_comp0(self->_device, batchesToRun,
                                                     NSMakeRange(bi, segEnd - bi), dirtyShadowOuts);
                    const uint32_t segTargetIp =
                        segUseComp0 ? NINPIA_AMDGPU_HW_IP_COMPUTE : NINPIA_AMDGPU_HW_IP_GFX;
                    if (self->_queue && self->_queue->_lastSubmittedIp != segTargetIp &&
                        self->_queue->_pendingWaitCount.load(std::memory_order_acquire) > 0u) {
                        /* Preserve strict Metal FIFO ordering when switching Gfx0 <-> Comp0 on the SAME queue. */
                        [self->_queue ninpiaDrainWaitQueue];
                    }

                    pthread_mutex_lock(&self->_device->_gpuSubmitLock);
                    {
                        NinpiaExecCtx ctx(self->_device);
                        rc = ctx.init();
                        if (rc != 0) {
                            errMsg = [NSString stringWithFormat:@"persistent ring/IB init failed (%d)", rc];
                        }
                        while (bi < nBatches && rc == 0) {
                            id gb = batchesToRun[bi];
                            if ([gb isKindOfClass:[NinpiaEventBatch class]] ||
                                [gb isKindOfClass:[NinpiaFenceBatch class]]) {
                                break;
                            }
                            if ([gb isKindOfClass:[NinpiaComputeBatch class]]) {
                                NSUInteger endBi = bi + 1u;
                                while (endBi < nBatches &&
                                       [batchesToRun[endBi] isKindOfClass:[NinpiaComputeBatch class]]) {
                                    ++endBi;
                                }
                                rc = [self ninpiaExecComputeBatches:batchesToRun
                                                           range:NSMakeRange(bi, endBi - bi)
                                                             ctx:ctx
                                                 dirtyShadowOuts:dirtyShadowOuts
                                                 useAsyncCompute:segUseComp0 ? YES : NO
                                                          errMsg:&errMsg];
                                bi = endBi;
                                continue;
                            } else if ([gb isKindOfClass:[NinpiaRenderBatch class]]) {
                                NSUInteger endBi = bi + 1u;
                                while (endBi < nBatches &&
                                       [batchesToRun[endBi] isKindOfClass:[NinpiaRenderBatch class]]) {
                                    ++endBi;
                                }
                                rc = [self ninpiaExecRenderBatches:batchesToRun
                                                          range:NSMakeRange(bi, endBi - bi)
                                                            ctx:ctx
                                                dirtyShadowOuts:dirtyShadowOuts
                                                         errMsg:&errMsg];
                                bi = endBi;
                                continue;
                            } else if ([gb isKindOfClass:[NinpiaBlitBatch class]]) {
                                NSUInteger endBi = bi + 1u;
                                while (endBi < nBatches &&
                                       [batchesToRun[endBi] isKindOfClass:[NinpiaBlitBatch class]]) {
                                    ++endBi;
                                }
                                rc = [self ninpiaExecBlitBatches:batchesToRun
                                                        range:NSMakeRange(bi, endBi - bi)
                                                          ctx:ctx
                                              dirtyShadowOuts:dirtyShadowOuts
                                                       errMsg:&errMsg];
                                bi = endBi;
                                continue;
                            } else if ([gb isKindOfClass:[NinpiaResourceStateBatch class]]) {
                                rc = [self ninpiaExecResourceStateBatch:gb
                                                                 ctx:ctx
                                                              errMsg:&errMsg];
                            } else if ([gb isKindOfClass:[NinpiaAccelStructBatch class]]) {
                                rc = [self ninpiaExecAccelStructBatch:gb
                                                               ctx:ctx
                                                            errMsg:&errMsg];
                            }
                            ++bi;
                        }
                        /* Partition dirty odd-pitch IOSurface shadows (deduped by backing/syncRoot)
                         * and emit GPU t2b writeback dispatches INSIDE _gpuSubmitLock while ctx is live. */
                        if (rc == 0 && dirtyShadowOuts.count > 0u) {
                            NSMutableSet<NSValue *> *seenOut = [NSMutableSet set];
                            NSMutableArray<NinpiaMTLTexture *> *gpuShadowPending = [NSMutableArray array];
                            for (NinpiaMTLTexture *st in dirtyShadowOuts) {
                                NinpiaIOSurfaceBacking *bk = [st ninpiaSyncBacking];
                                NSValue *key = [NSValue valueWithPointer:bk ? (__bridge const void *)bk
                                                                            : (__bridge const void *)[st ninpiaSyncRoot]];
                                if ([seenOut containsObject:key]) {
                                    continue;
                                }
                                [seenOut addObject:key];
                                if (bk && bk->_hostBo) {
                                    [gpuShadowPending addObject:st];
                                } else {
                                    if (!cpuShadowOuts) cpuShadowOuts = [NSMutableArray array];
                                    [cpuShadowOuts addObject:st];
                                }
                            }
                            if (gpuShadowPending.count > 0u) {
                                pm4_cmdbuf_t scb{};
                                uint64_t sib_va = 0u;
                                bool sib_open = false;
                                uint32_t sib_cnt = 0u;
                                NinpiaBlitIbState shadowBst{};
                                for (NinpiaMTLTexture *st in gpuShadowPending) {
                                    if (!sib_open || (scb.cap_dw - scb.len_dw) < 168u || sib_cnt >= 64u) {
                                        if (sib_open && sib_cnt > 0u) {
                                            if (shadowBst.compute_dirty_l2) {
                                                int aerc = pm4_emit_acquire_mem_gfx11(&scb, GFX11_GCR_CNTL_COMPUTE_ALL);
                                                if (aerc != 0) {
                                                    ctx.abandon_ib_slot(sib_va);
                                                    rc = -aerc;
                                                    errMsg = [NSString stringWithFormat:@"shadow t2b GL2 WB failed (%d)", rc];
                                                    sib_open = false;
                                                    break;
                                                }
                                                shadowBst.compute_dirty_l2 = false;
                                            }
                                            snprintf(ctx.cur_ib_tag, sizeof(ctx.cur_ib_tag), "shadow_rb cnt=%u", sib_cnt);
                                            int src = ctx.submit_async(NINPIA_AMDGPU_HW_IP_GFX, sib_va, &scb, nullptr);
                                            if (src != 0) {
                                                rc = src;
                                                errMsg = [NSString stringWithFormat:@"shadow t2b submit failed (%d)", src];
                                                sib_open = false;
                                                break;
                                            }
                                            sib_open = false;
                                            sib_cnt = 0u;
                                            shadowBst.reset();
                                        }
                                        if (!sib_open) {
                                            int brc = ctx.begin_ib_slot(&scb, &sib_va);
                                            if (brc != 0) {
                                                if (!cpuShadowOuts) cpuShadowOuts = [NSMutableArray array];
                                                [cpuShadowOuts addObject:st];
                                                continue;
                                            }
                                            int lerc = ctx.emit_leading_acquire_if_needed(&scb, GFX11_GCR_CNTL_COMPUTE_ALL);
                                            if (lerc != 0) {
                                                if (!cpuShadowOuts) cpuShadowOuts = [NSMutableArray array];
                                                [cpuShadowOuts addObject:st];
                                                continue;
                                            }
                                            sib_open = true;
                                            shadowBst.reset();
                                        }
                                    }
                                    int xrc = ninpia_emit_shadow_iosurface_xfer(
                                        ctx, &scb, st, /*isUpload=*/false,
                                        ninpia_hot_gl2_enabled() ? GFX11_GCR_CNTL_COMPUTE_L1_ONLY : GFX11_GCR_CNTL_COMPUTE_ALL,
                                        &shadowBst);
                                    if (xrc == 0) {
                                        if (!gpuShadowDone) gpuShadowDone = [NSMutableArray array];
                                        [gpuShadowDone addObject:st];
                                        sib_cnt++;
                                    } else {
                                        if (!cpuShadowOuts) cpuShadowOuts = [NSMutableArray array];
                                        [cpuShadowOuts addObject:st];
                                    }
                                }
                                if (rc == 0 && sib_open && sib_cnt > 0u) {
                                    if (shadowBst.compute_dirty_l2) {
                                        int aerc = pm4_emit_acquire_mem_gfx11(&scb, GFX11_GCR_CNTL_COMPUTE_ALL);
                                        if (aerc != 0) {
                                            ctx.abandon_ib_slot(sib_va);
                                            rc = -aerc;
                                            errMsg = [NSString stringWithFormat:@"shadow t2b GL2 WB failed (%d)", rc];
                                            sib_open = false;
                                        } else {
                                            shadowBst.compute_dirty_l2 = false;
                                        }
                                    }
                                }
                                if (rc == 0 && sib_open && sib_cnt > 0u) {
                                    snprintf(ctx.cur_ib_tag, sizeof(ctx.cur_ib_tag), "shadow_rb cnt=%u", sib_cnt);
                                    int src = ctx.submit_async(NINPIA_AMDGPU_HW_IP_GFX, sib_va, &scb, nullptr);
                                    if (src != 0) {
                                        rc = src;
                                        errMsg = [NSString stringWithFormat:@"shadow t2b submit failed (%d)", src];
                                    }
                                }
                            }
                        }
                        /* Flush all queued multi-IB submissions into a single kernel CS ioctl
                         * (1 ACQUIRE_MEM + N INDIRECT_BUFFERs + 1 RELEASE_MEM + 1 EOP MSI IRQ). */
                        if (ctx.queued_ib_count > 0u) {
                            int frc = ctx.flush_queued(nullptr);
                            if (frc != 0 && rc == 0) {
                                rc = frc;
                                errMsg = [NSString stringWithFormat:@"GPU batch submit failed (%d)", frc];
                            }
                        }
                        /* Never let ~NinpiaExecCtx() free transient overflow BOs while in flight. */
                        if (ctx.has_transient_bos() && ctx.last_seq != 0u) {
                            int wrc = ctx.wait_pending_slot();
                            if (wrc != 0 && rc == 0) {
                                rc = wrc;
                                errMsg = [NSString stringWithFormat:@"GPU wait failed (%d)", wrc];
                            }
                        } else if (ctx.last_seq != 0u && ctx.slot) {
                            async_seq = ctx.last_seq;
                            async_slot = ctx.slot_idx;
                            async_ring_bo = ctx.slot->ring_bo;
                            async_ib_bo = ctx.slot->ib_bo;
                        }
                        dccClearKeep = ctx.dcc_clear_keep;
                        ctx.dcc_clear_keep = nil;
                        /* ~NinpiaExecCtx() runs strictly inside _gpuSubmitLock. */
                    }
                    pthread_mutex_unlock(&self->_device->_gpuSubmitLock);
                    if (self->_queue && async_seq != 0u) {
                        self->_queue->_lastSubmittedIp =
                            (segUseComp0 && !self->_device->_compQueueDisabled.load(std::memory_order_acquire))
                                ? NINPIA_AMDGPU_HW_IP_COMPUTE
                                : NINPIA_AMDGPU_HW_IP_GFX;
                    }

                    /* v65: Evaluate async _waitQueue handoff via pure policy header.
                     * Chrome (Skia Graphite / Dawn Metal) routinely ends GPU CBs with trailing
                     * encodeSignalEvent: / MTLFence signals and/or odd-pitch GPU shadow writebacks
                     * (whose t2b compute dispatch already ran in async_seq) or multi-plane direct
                     * IOSurface seed bumps. All of these can safely execute in strict FIFO order
                     * on the per-queue serial _waitQueue right after ninpia_wait_seq_blackbox returns,
                     * eliminating ~84% synchronous _execQueue stalls without breaking ordering. */
                    const NSUInteger remCount = (bi < nBatches) ? (nBatches - bi) : 0u;
                    phx::NinpiaBatchKind remStack[16];
                    std::vector<phx::NinpiaBatchKind> remHeap;
                    phx::NinpiaBatchKind *remKinds = nullptr;
                    if (remCount > 0u) {
                        if (remCount <= 16u) {
                            remKinds = remStack;
                        } else {
                            remHeap.resize(remCount);
                            remKinds = remHeap.data();
                        }
                        for (NSUInteger ri = 0u; ri < remCount; ++ri) {
                            id rbObj = batchesToRun[bi + ri];
                            if ([rbObj isKindOfClass:[NinpiaEventBatch class]]) {
                                NinpiaEventBatch *eb = static_cast<NinpiaEventBatch *>(rbObj);
                                remKinds[ri] = eb->_isSignal ? phx::NINPIA_BATCH_SIGNAL_EVENT
                                                             : phx::NINPIA_BATCH_WAIT_EVENT;
                            } else if ([rbObj isKindOfClass:[NinpiaFenceBatch class]]) {
                                NinpiaFenceBatch *fb = static_cast<NinpiaFenceBatch *>(rbObj);
                                remKinds[ri] = fb->_isSignal ? phx::NINPIA_BATCH_SIGNAL_FENCE
                                                             : phx::NINPIA_BATCH_WAIT_FENCE;
                            } else {
                                remKinds[ri] = phx::NINPIA_BATCH_GPU;
                            }
                        }
                    }

                    phx::NinpiaWaitqHandoffInput handoffIn{};
                    handoffIn.rc = rc;
                    handoffIn.async_seq = async_seq;
                    handoffIn.remaining_kinds = remKinds;
                    handoffIn.remaining_count = static_cast<size_t>(remCount);
                    handoffIn.gpu_shadow_done_count = static_cast<size_t>(gpuShadowDone.count);
                    handoffIn.cpu_shadow_out_count = static_cast<size_t>(cpuShadowOuts.count);
                    handoffIn.direct_multiplane_out_count = static_cast<size_t>(directMultiPlaneOuts.count);
                    handoffIn.has_wait_queue = (self->_queue != nil && self->_queue->_waitQueue != nil);
                    handoffIn.async_waitq_enabled = ninpia_async_waitq_enabled();
                    const phx::NinpiaWaitqHandoffDecision handoff = phx::ninpia_eval_waitq_handoff(handoffIn);

                    /* WindowServer off-thread flip optimization: only allow early Scheduled when
                     * EVERY written IOSurface was confirmed by NinpiaDisplayPipe as a live display
                     * swapchain surface. Non-display IOSurfaces (CGDisplayCreateImage / QQ / SCStream /
                     * ToDesk / OBS captures) bypass NinpiaDisplay and MUST wait for GPU retirement. */
                    if (phx::ninpia_ws_can_early_schedule(rc,
                                                          async_seq,
                                                          handoff.all_gpu_submitted,
                                                          static_cast<size_t>(gpuShadowDone.count),
                                                          static_cast<size_t>(directMultiPlaneOuts.count),
                                                          !heldSids.empty(),
                                                          allowEarlySched)) {
                        [self ninpiaMarkScheduledWithKStart:kStart
                                             didSchedule:&didSchedule
                                              schedGroup:&schedGroup];
                    }

                    if (handoff.can_pipeline) {
                        NinpiaMTLCommandQueue *qRef = self->_queue;
                        NinpiaMTLCommandBuffer *cbRef = self;
                        __block NSArray *pipelinedBatches = batchesToRun;
                        batchesToRun = nil;
                        __block NSMutableArray<NinpiaMTLTexture *> *pipelinedGpuShadowDone = gpuShadowDone;
                        gpuShadowDone = nil;
                        __block NSMutableArray<NinpiaMTLTexture *> *pipelinedDccClearKeep = dccClearKeep;
                        dccClearKeep = nil;
                        __block NSMutableSet<NinpiaMTLTexture *> *pipelinedDirectMp = directMultiPlaneOuts;
                        directMultiPlaneOuts = nil;
                        const NSUInteger trailingStart = bi;
                        const NSUInteger trailingEnd = nBatches;
                        std::shared_ptr<std::vector<uint32_t>> pipelinedSids;
                        if (!heldSids.empty()) {
                            pipelinedSids = std::make_shared<std::vector<uint32_t>>(std::move(heldSids));
                            heldSids.clear();
                        }
                        const bool schedAlready = didSchedule;
                        dispatch_group_t sGroup = schedGroup;
                        schedGroup = nil;

                        qRef->_lastGpuSubmitNs.store(ninpia_uptime_ns(), std::memory_order_release);
                        qRef->_pendingWaitCount.fetch_add(1u, std::memory_order_acq_rel);
                        dispatch_async(qRef->_waitQueue, ^{
                            int wrc = 0;
                            NSString *wErr = nil;
                            uint64_t retired = 0u;
                            wrc = ninpia_wait_seq_blackbox(cbRef->_device, cbRef->_device->_dev,
                                                        async_seq, 10000000000ull,
                                                        &retired, "async_wait");
                            if (wrc == 0) {
                                cbRef->_device->_submitSlots[async_slot].last_used_ns.store(
                                    ninpia_uptime_ns(), std::memory_order_relaxed);
                                uint64_t expected = async_seq;
                                cbRef->_device->_submitSlots[async_slot].pending_seq.compare_exchange_strong(
                                    expected, 0u, std::memory_order_acq_rel);
                            } else {
                                pthread_mutex_lock(&cbRef->_device->_gpuSubmitLock);
                                ninpia_submit_slot_t *s = &cbRef->_device->_submitSlots[async_slot];
                                if (s->pending_seq.load(std::memory_order_acquire) == async_seq) {
                                    if (s->ring_bo && s->ring_bo == async_ring_bo) {
                                        [cbRef->_device ninpiaQuarantineBo:s->ring_bo];
                                        s->ring_bo = nullptr;
                                    }
                                    if (s->ib_bo && s->ib_bo == async_ib_bo) {
                                        [cbRef->_device ninpiaQuarantineBo:s->ib_bo];
                                        s->ib_bo = nullptr;
                                        s->ib_next_slot = 0u;
                                    }
                                    s->pending_seq.store(0u, std::memory_order_release);
                                }
                                pthread_mutex_unlock(&cbRef->_device->_gpuSubmitLock);
                                wErr = [NSString stringWithFormat:@"GPU wait failed (%d)", wrc];
                            }
                            @autoreleasepool {
                                if (wrc == 0) {
                                    for (NinpiaMTLTexture *st in pipelinedGpuShadowDone) {
                                        [st ninpiaBumpIOSurfaceSeedAfterGpuSync];
                                    }
                                    for (NinpiaMTLTexture *mt in pipelinedDirectMp) {
                                        if (mt->_iosurface &&
                                            IOSurfaceLock(mt->_iosurface, 0, nullptr) == kIOReturnSuccess) {
                                            uint32_t seed = 0u;
                                            IOSurfaceUnlock(mt->_iosurface, 0, &seed);
                                        }
                                    }
                                }
                                pipelinedGpuShadowDone = nil;
                                pipelinedDccClearKeep = nil;
                                for (NSUInteger ti = trailingStart; ti < trailingEnd; ++ti) {
                                    id rem = pipelinedBatches[ti];
                                    if ([rem isKindOfClass:[NinpiaEventBatch class]]) {
                                        NinpiaEventBatch *eb = static_cast<NinpiaEventBatch *>(rem);
                                        const phx::NinpiaBatchKind kind =
                                            eb->_isSignal ? phx::NINPIA_BATCH_SIGNAL_EVENT
                                                          : phx::NINPIA_BATCH_WAIT_EVENT;
                                        if (phx::ninpia_trailing_signal_action(kind, wrc) ==
                                            phx::NINPIA_TRAILING_SIGNAL_EVENT) {
                                            (void)[cbRef ninpiaExecEventBatch:eb errMsg:nil];
                                        }
                                    } else if ([rem isKindOfClass:[NinpiaFenceBatch class]]) {
                                        NinpiaFenceBatch *fb = static_cast<NinpiaFenceBatch *>(rem);
                                        const phx::NinpiaBatchKind kind =
                                            fb->_isSignal ? phx::NINPIA_BATCH_SIGNAL_FENCE
                                                          : phx::NINPIA_BATCH_WAIT_FENCE;
                                        const phx::NinpiaTrailingSignalAction act =
                                            phx::ninpia_trailing_signal_action(kind, wrc);
                                        if (fb->_fence && !fb->_dispatched) {
                                            if (act == phx::NINPIA_TRAILING_SIGNAL_FENCE) {
                                                fb->_dispatched = YES;
                                                [fb->_fence ninpiaSignalNext];
                                            } else if (act == phx::NINPIA_TRAILING_ABORT_FENCE) {
                                                fb->_dispatched = YES;
                                                [fb->_fence ninpiaAbortSignal];
                                            }
                                        }
                                    }
                                }
                            }
                            const double wGEnd = ninpia_monotonic_sec();
                            [cbRef ninpiaFinalizeAfterExecWithRc:wrc
                                                       errMsg:wErr
                                                       kStart:kStart
                                                       gStart:gStart
                                                         gEnd:wGEnd
                                                  didSchedule:schedAlready
                                                   schedGroup:sGroup
                                                     heldSids:pipelinedSids.get()
                                                      batches:&pipelinedBatches
                                         directMultiPlaneOuts:&pipelinedDirectMp];
                            if (qRef->_pendingWaitCount.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
                                [qRef ninpiaWakeCoalesceWait];
                            }
                        });
                        return;
                    }

                    if (async_seq != 0u) {
                        uint64_t retired = 0u;
                        int wrc = ninpia_wait_seq_blackbox(self->_device, self->_device->_dev,
                                                        async_seq, 10000000000ull,
                                                        &retired, "async_wait");
                        if (wrc == 0) {
                            self->_device->_submitSlots[async_slot].last_used_ns.store(
                                ninpia_uptime_ns(), std::memory_order_relaxed);
                            uint64_t expected = async_seq;
                            self->_device->_submitSlots[async_slot].pending_seq.compare_exchange_strong(
                                expected, 0u, std::memory_order_acq_rel);
                        } else {
                            pthread_mutex_lock(&self->_device->_gpuSubmitLock);
                            ninpia_submit_slot_t *s = &self->_device->_submitSlots[async_slot];
                            if (s->pending_seq.load(std::memory_order_acquire) == async_seq) {
                                if (s->ring_bo && s->ring_bo == async_ring_bo) {
                                    [self->_device ninpiaQuarantineBo:s->ring_bo];
                                    s->ring_bo = nullptr;
                                }
                                if (s->ib_bo && s->ib_bo == async_ib_bo) {
                                    [self->_device ninpiaQuarantineBo:s->ib_bo];
                                    s->ib_bo = nullptr;
                                    s->ib_next_slot = 0u;
                                }
                                s->pending_seq.store(0u, std::memory_order_release);
                            }
                            pthread_mutex_unlock(&self->_device->_gpuSubmitLock);
                            if (rc == 0) {
                                rc = wrc;
                                errMsg = [NSString stringWithFormat:@"GPU wait failed (%d)", wrc];
                            }
                        }
                    }
                    if (rc == 0) {
                        for (NinpiaMTLTexture *st in gpuShadowDone) {
                            [st ninpiaBumpIOSurfaceSeedAfterGpuSync];
                        }
                        for (NinpiaMTLTexture *st in cpuShadowOuts) {
                            if (st->_iosurfaceShadow) [st ninpiaSyncToIOSurface];
                            if (st->_bufferShadow) [st ninpiaSyncToParentBuffer];
                        }
                    }
                }
            }
            if (rc == 0 && directMultiPlaneOuts.count > 0u) {
                /* Multi-plane direct IOSurfaces (e.g. NV12/P010) written by GPU must still
                 * bump IOSurfaceGetSeed so cross-process CoreVideo/VideoToolbox consumers
                 * never observe stale cached frames on reused pool surfaces. */
                for (NinpiaMTLTexture *mt in directMultiPlaneOuts) {
                    if (mt->_iosurface &&
                        IOSurfaceLock(mt->_iosurface, 0, nullptr) == kIOReturnSuccess) {
                        uint32_t seed = 0u;
                        IOSurfaceUnlock(mt->_iosurface, 0, &seed);
                    }
                }
            }
            if (rc != 0) {
                for (id rem in batchesToRun) {
                    if ([rem isKindOfClass:[NinpiaFenceBatch class]]) {
                        NinpiaFenceBatch *fb = static_cast<NinpiaFenceBatch *>(rem);
                        if (fb->_isSignal && !fb->_dispatched && fb->_fence) {
                            fb->_dispatched = YES;
                            [fb->_fence ninpiaAbortSignal];
                        }
                    }
                }
                for (NSUInteger ri = bi; ri < nBatches; ++ri) {
                    id rem = batchesToRun[ri];
                    if ([rem isKindOfClass:[NinpiaEventBatch class]]) {
                        NinpiaEventBatch *eb = static_cast<NinpiaEventBatch *>(rem);
                        if (eb->_isSignal) {
                            (void)[self ninpiaExecEventBatch:eb errMsg:nil];
                        }
                    }
                }
            }
            gEnd = ninpia_monotonic_sec();
        }
        } /* @autoreleasepool */

        /* Preserve strict per-queue FIFO completion when a non-pipelined CB follows
         * one or more pipelined CBs currently finishing on _waitQueue. */
        if (self->_queue) {
            [self->_queue ninpiaDrainWaitQueue];
        }

    [self ninpiaFinalizeAfterExecWithRc:rc
                              errMsg:errMsg
                              kStart:kStart
                              gStart:gStart
                                gEnd:gEnd
                         didSchedule:didSchedule
                          schedGroup:schedGroup
                            heldSids:&heldSids
                             batches:&batchesToRun
                directMultiPlaneOuts:&directMultiPlaneOuts];
}

- (void)presentDrawable:(id<MTLDrawable>)drawable options:(NSDictionary *)options {
    if (!drawable) return;
    SEL optSel = sel_registerName("presentWithOptions:");
    if (options && [drawable respondsToSelector:optSel]) {
        NSDictionary *optsCopy = [options copy];
        [self ninpiaRecordPresentation:^{
            typedef void (*PresentOptsFn)(id, SEL, NSDictionary *);
            reinterpret_cast<PresentOptsFn>(objc_msgSend)(drawable, optSel, optsCopy);
        }];
    } else {
        [self presentDrawable:drawable];
    }
}
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value agentMask:(uint64_t)agentMask {
    (void)agentMask;
    [self encodeSignalEvent:event value:value];
}
- (void)commitWithDeadline:(uint64_t)deadline {
    (void)deadline;
    [self commit];
}
- (BOOL)commitAndWaitUntilSubmittedWithDeadline:(uint64_t)deadline {
    (void)deadline;
    return [self commitAndWaitUntilSubmitted];
}
- (id)deadlineProfile { return nil; }
- (NSDictionary *)profilingResults { return @{}; }
- (void)addPurgedResource:(id<MTLResource>)resource { (void)resource; }
- (void)addPurgedHeap:(id<MTLHeap>)heap { (void)heap; }
- (void)setLogs:(id)logs { (void)logs; }
- (void)setResponsibleTaskIDs:(const uint32_t *)ids count:(uint32_t)count { (void)ids; (void)count; }
- (BOOL)sharedIndirectionTable { return NO; }
- (void)setSharedIndirectionTable:(BOOL)v { (void)v; }
- (void)encodeConditionalAbortEvent:(id<MTLEvent>)event { (void)event; }

@end

struct NinpiaCoalescedRunState {
    std::vector<NinpiaPendingCbItem> items;
    std::vector<bool> didSched;
    std::vector<dispatch_group_t> schedGroups;
};

@implementation NinpiaMTLCommandQueue (NinpiaCoalescedExec)

- (void)ninpiaDrainPendingCbs {
    static const bool sCbCoalesceOn = []() {
        const char *e = getenv("NINPIA_NO_CB_COALESCE");
        return !(e && e[0] == '1' && e[1] == '\0');
    }();
    static const bool sBurstWaitOn = []() {
        const char *e = getenv("NINPIA_NO_BURST_COALESCE");
        return !(e && e[0] == '1' && e[1] == '\0');
    }();

    for (;;) {
        bool hasSingle = false;
        NinpiaPendingCbItem singleItem{};
        std::vector<NinpiaPendingCbItem> runItems;

        pthread_mutex_lock(&_pendingLock);
        auto *dq = static_cast<std::deque<NinpiaPendingCbItem> *>(_pendingCbs);
        if (!dq || dq->empty()) {
            _drainScheduled = false;
            _coalesceFlushReq = false;
            _pendingCount.store(0u, std::memory_order_release);
            pthread_mutex_unlock(&_pendingLock);
            return;
        }

        /* v80: Adaptive zero-bubble in-flight burst coalescing.
         * Strictly 0 ns when GPU is idle (_pendingWaitCount == 0), on presentDrawable:,
         * on sync barriers, or when caller calls waitUntilScheduled/waitUntilCompleted.
         * When GPU is already busy executing a prior CB on this queue, accumulate tiny
         * spaced CBs (e.g. Chrome Dawn) up to min(150 us gap, 250 us cap) or 8 CBs. */
        if (sCbCoalesceOn && sBurstWaitOn && _pendingCondInit) {
            uint64_t firstObsNs = 0ull;
            for (;;) {
                const size_t pendingNow = dq->size();
                if (pendingNow == 0u || pendingNow >= phx::kNinpiaCbCoalesceMaxRun) {
                    break;
                }
                phx::NinpiaCbCoalesceDesc wDescs[phx::kNinpiaCbCoalesceMaxRun];
                for (size_t i = 0u; i < pendingNow; ++i) {
                    wDescs[i] = (*dq)[i].desc;
                }
                const uint64_t nowNs = ninpia_uptime_ns();
                if (firstObsNs == 0ull) {
                    firstObsNs = (_lastEnqNs != 0ull && _lastEnqNs <= nowNs) ? _lastEnqNs : nowNs;
                }
                phx::NinpiaCbBurstWaitQuery bq{};
                bq.coalesce_enabled = sCbCoalesceOn;
                bq.burst_wait_enabled = sBurstWaitOn;
                bq.explicit_flush_req = _coalesceFlushReq;
                bq.pending_wait_count = _pendingWaitCount.load(std::memory_order_acquire);
                bq.now_ns = nowNs;
                bq.last_submit_ns = _lastGpuSubmitNs.load(std::memory_order_acquire);
                bq.first_enq_ns = firstObsNs;
                bq.last_enq_ns = _lastEnqNs;
                bq.max_run = phx::kNinpiaCbCoalesceMaxRun;
                bq.max_gpu_batches = phx::kNinpiaCbCoalesceMaxGpuBatches;
                const uint64_t waitNs = phx::ninpia_cb_burst_wait_ns(wDescs, pendingNow, bq);
                if (waitNs == 0ull) {
                    break;
                }
                struct timespec rel{};
                rel.tv_sec = 0;
                rel.tv_nsec = static_cast<long>(waitNs);
                _coalesceWaiting = true;
                (void)pthread_cond_timedwait_relative_np(&_pendingCond, &_pendingLock, &rel);
                _coalesceWaiting = false;
                if (!_pendingCbs) {
                    dq = nullptr;
                    break;
                }
                dq = static_cast<std::deque<NinpiaPendingCbItem> *>(_pendingCbs);
            }
        }

        if (!dq || dq->empty()) {
            _drainScheduled = false;
            _coalesceFlushReq = false;
            _pendingCount.store(0u, std::memory_order_release);
            pthread_mutex_unlock(&_pendingLock);
            return;
        }
        _coalesceFlushReq = false;

        const size_t pending = dq->size();
        const size_t inspect = (pending < phx::kNinpiaCbCoalesceMaxRun)
                                   ? pending
                                   : phx::kNinpiaCbCoalesceMaxRun;
        phx::NinpiaCbCoalesceDesc descs[phx::kNinpiaCbCoalesceMaxRun];
        for (size_t i = 0u; i < inspect; ++i) {
            descs[i] = (*dq)[i].desc;
        }
        const phx::NinpiaCbCoalesceRun run =
            phx::ninpia_select_cb_coalesce_run(descs, inspect, sCbCoalesceOn);
        if (run.count <= 1u) {
            singleItem = std::move(dq->front());
            dq->pop_front();
            hasSingle = true;
        } else {
            runItems.reserve(run.count);
            for (size_t i = 0u; i < run.count; ++i) {
                runItems.emplace_back(std::move(dq->front()));
                dq->pop_front();
            }
        }
        _pendingCount.store(static_cast<uint32_t>(dq->size()), std::memory_order_release);
        pthread_mutex_unlock(&_pendingLock);

        @autoreleasepool {
            if (hasSingle) {
                NinpiaMTLCommandBuffer *cb = singleItem.cb;
                [cb ninpiaExecutePendingItem:std::move(singleItem)];
            } else if (!runItems.empty()) {
                [self ninpiaExecuteCoalescedRun:std::move(runItems)];
            }
        }
    }
}

- (void)ninpiaExecuteCoalescedRun:(std::vector<NinpiaPendingCbItem> &&)itemsIn {
    const size_t runCount = itemsIn.size();
    if (runCount == 0u) return;
    if (runCount == 1u) {
        NinpiaPendingCbItem only = std::move(itemsIn[0]);
        NinpiaMTLCommandBuffer *cb = only.cb;
        [cb ninpiaExecutePendingItem:std::move(only)];
        return;
    }

    auto state = std::make_shared<NinpiaCoalescedRunState>();
    state->items = std::move(itemsIn);
    state->didSched.assign(runCount, false);
    state->schedGroups.assign(runCount, nil);

    const double kStart = ninpia_monotonic_sec();
    const double gStart = kStart;
    int rc = 0;
    NSString *errMsg = nil;
    uint64_t async_seq = 0u;
    uint32_t async_slot = 0u;
    ninpia_bo_t *async_ring_bo = nullptr;
    ninpia_bo_t *async_ib_bo = nullptr;
    NSMutableArray<NinpiaMTLTexture *> *gpuShadowDone = nil;
    NSMutableArray<NinpiaMTLTexture *> *cpuShadowOuts = nil;
    NSMutableArray<NinpiaMTLTexture *> *dccClearKeep = nil;

    @autoreleasepool {
        size_t totalGpuBatches = 0u;
        for (size_t i = 0u; i < runCount; ++i) {
            totalGpuBatches += state->items[i].desc.gpu_batch_count;
        }
        NSMutableArray *flatGpu = [NSMutableArray arrayWithCapacity:totalGpuBatches];
        for (size_t i = 0u; i < runCount; ++i) {
            NinpiaPendingCbItem &it = state->items[i];
            const NSUInteger gcnt = it.desc.gpu_batch_count;
            for (NSUInteger j = 0u; j < gcnt; ++j) {
                [flatGpu addObject:it.batches[j]];
            }
        }

        NinpiaMTLCommandBuffer *execCb = state->items[0].cb;
        NSMutableSet<NinpiaMTLTexture *> *dirtyShadowOuts = nil;

        /* Pre-compile lazy shader variants OUTSIDE _gpuSubmitLock for coalesced runs as well */
        for (id pb in flatGpu) {
            if ([pb isKindOfClass:[NinpiaComputeBatch class]]) {
                NinpiaComputeBatch *cb = static_cast<NinpiaComputeBatch *>(pb);
                for (const NinpiaComputeDispatchRec &d : cb->_dispatches) {
                    NinpiaMTLComputePipelineState *pso = d.pso;
                    if (!pso) continue;
                    const uint32_t tx = static_cast<uint32_t>(d.threadsPerTG.width ? d.threadsPerTG.width : 1u);
                    const uint32_t ty = static_cast<uint32_t>(d.threadsPerTG.height ? d.threadsPerTG.height : 1u);
                    const uint32_t tz = static_cast<uint32_t>(d.threadsPerTG.depth ? d.threadsPerTG.depth : 1u);
                    const bool partial = (!d.isIndirect && d.isDispatchThreads) &&
                        ((d.gridDim.width % tx) != 0u || (d.gridDim.height % ty) != 0u || (d.gridDim.depth % tz) != 0u);
                    if (partial || tx != pso->_primaryWG[0] || ty != pso->_primaryWG[1] || tz != pso->_primaryWG[2]) {
                        const ninpia_compiled_shader_t *tmpSh = nullptr;
                        uint64_t tmpVa = 0ull;
                        [pso ninpiaVariantForWGX:tx y:ty z:tz partialTg:partial ? YES : NO
                                    outShader:&tmpSh outIsaVa:&tmpVa error:nil];
                    }
                }
            } else if ([pb isKindOfClass:[NinpiaRenderBatch class]]) {
                NinpiaRenderBatch *rb = static_cast<NinpiaRenderBatch *>(pb);
                for (const NinpiaRenderDrawRec &dr : rb->_draws) {
                    NinpiaMTLRenderPipelineState *pso = dr.pso;
                    if (!pso) continue;
                    if (dr.isMeshDraw && pso->_isMeshPipeline) {
                        const ninpia_compiled_vs_t *tmpMs = nullptr;
                        uint64_t tmpVa = 0ull;
                        [pso ninpiaMeshVariantForWGX:static_cast<uint32_t>(dr.threadsPerMeshTG.width)
                                                y:static_cast<uint32_t>(dr.threadsPerMeshTG.height)
                                                z:static_cast<uint32_t>(dr.threadsPerMeshTG.depth)
                                            outMs:&tmpMs outVa:&tmpVa error:nil];
                    } else if (!dr.isMeshDraw && !dr.isCounterSample) {
                        uint32_t pt = 0u, nvp = 3u;
                        if (map_primitive_type(dr.primType, &pt, &nvp)) {
                            const uint32_t primN = pso->_vs.num_verts_per_prim ? pso->_vs.num_verts_per_prim : 3u;
                            if (nvp != primN) {
                                const ninpia_compiled_vs_t *tmpVs = nullptr;
                                uint64_t tmpVa = 0ull;
                                [pso ninpiaVsVariantForNumVerts:nvp outVs:&tmpVs outVa:&tmpVa error:nil];
                            }
                        }
                    }
                }
            }
        }

        const bool runUseComp0 = ninpia_batches_can_use_comp0(
            _device, flatGpu, NSMakeRange(0u, flatGpu.count), dirtyShadowOuts);
        const uint32_t runTargetIp =
            runUseComp0 ? NINPIA_AMDGPU_HW_IP_COMPUTE : NINPIA_AMDGPU_HW_IP_GFX;
        if (_lastSubmittedIp != runTargetIp &&
            _pendingWaitCount.load(std::memory_order_acquire) > 0u) {
            [self ninpiaDrainWaitQueue];
        }

        pthread_mutex_lock(&_device->_gpuSubmitLock);
        {
            NinpiaExecCtx ctx(_device);
            rc = ctx.init();
            if (rc != 0) {
                errMsg = [NSString stringWithFormat:@"persistent ring/IB init failed (%d)", rc];
            }
            const NSUInteger nGpu = flatGpu.count;
            NSUInteger bi = 0u;
            while (bi < nGpu && rc == 0) {
                id gb = flatGpu[bi];
                if ([gb isKindOfClass:[NinpiaComputeBatch class]]) {
                    NSUInteger endBi = bi + 1u;
                    while (endBi < nGpu &&
                           [flatGpu[endBi] isKindOfClass:[NinpiaComputeBatch class]]) {
                        ++endBi;
                    }
                    rc = [execCb ninpiaExecComputeBatches:flatGpu
                                                 range:NSMakeRange(bi, endBi - bi)
                                                   ctx:ctx
                                       dirtyShadowOuts:dirtyShadowOuts
                                       useAsyncCompute:runUseComp0 ? YES : NO
                                                errMsg:&errMsg];
                    bi = endBi;
                    continue;
                } else if ([gb isKindOfClass:[NinpiaRenderBatch class]]) {
                    NSUInteger endBi = bi + 1u;
                    while (endBi < nGpu &&
                           [flatGpu[endBi] isKindOfClass:[NinpiaRenderBatch class]]) {
                        ++endBi;
                    }
                    rc = [execCb ninpiaExecRenderBatches:flatGpu
                                                range:NSMakeRange(bi, endBi - bi)
                                                  ctx:ctx
                                      dirtyShadowOuts:dirtyShadowOuts
                                               errMsg:&errMsg];
                    bi = endBi;
                    continue;
                } else if ([gb isKindOfClass:[NinpiaBlitBatch class]]) {
                    NSUInteger endBi = bi + 1u;
                    while (endBi < nGpu &&
                           [flatGpu[endBi] isKindOfClass:[NinpiaBlitBatch class]]) {
                        ++endBi;
                    }
                    rc = [execCb ninpiaExecBlitBatches:flatGpu
                                              range:NSMakeRange(bi, endBi - bi)
                                                ctx:ctx
                                    dirtyShadowOuts:dirtyShadowOuts
                                             errMsg:&errMsg];
                    bi = endBi;
                    continue;
                } else if ([gb isKindOfClass:[NinpiaResourceStateBatch class]]) {
                    rc = [execCb ninpiaExecResourceStateBatch:gb ctx:ctx errMsg:&errMsg];
                } else if ([gb isKindOfClass:[NinpiaAccelStructBatch class]]) {
                    rc = [execCb ninpiaExecAccelStructBatch:gb ctx:ctx errMsg:&errMsg];
                }
                ++bi;
            }

            if (rc == 0 && dirtyShadowOuts.count > 0u) {
                NSMutableSet<NSValue *> *seenOut = [NSMutableSet set];
                NSMutableArray<NinpiaMTLTexture *> *gpuShadowPending = [NSMutableArray array];
                for (NinpiaMTLTexture *st in dirtyShadowOuts) {
                    NinpiaIOSurfaceBacking *bk = [st ninpiaSyncBacking];
                    NSValue *key = [NSValue valueWithPointer:bk ? (__bridge const void *)bk
                                                                : (__bridge const void *)[st ninpiaSyncRoot]];
                    if ([seenOut containsObject:key]) continue;
                    [seenOut addObject:key];
                    if (bk && bk->_hostBo) {
                        [gpuShadowPending addObject:st];
                    } else {
                        if (!cpuShadowOuts) cpuShadowOuts = [NSMutableArray array];
                        [cpuShadowOuts addObject:st];
                    }
                }
                if (gpuShadowPending.count > 0u) {
                    pm4_cmdbuf_t scb{};
                    uint64_t sib_va = 0u;
                    bool sib_open = false;
                    uint32_t sib_cnt = 0u;
                    NinpiaBlitIbState shadowBst{};
                    for (NinpiaMTLTexture *st in gpuShadowPending) {
                        if (!sib_open || (scb.cap_dw - scb.len_dw) < 168u || sib_cnt >= 64u) {
                            if (sib_open && sib_cnt > 0u) {
                                if (shadowBst.compute_dirty_l2) {
                                    int aerc = pm4_emit_acquire_mem_gfx11(&scb, GFX11_GCR_CNTL_COMPUTE_ALL);
                                    if (aerc != 0) {
                                        ctx.abandon_ib_slot(sib_va);
                                        rc = -aerc;
                                        errMsg = [NSString stringWithFormat:@"shadow t2b GL2 WB failed (%d)", rc];
                                        sib_open = false;
                                        break;
                                    }
                                    shadowBst.compute_dirty_l2 = false;
                                }
                                snprintf(ctx.cur_ib_tag, sizeof(ctx.cur_ib_tag), "shadow_rb cnt=%u", sib_cnt);
                                int src = ctx.submit_async(NINPIA_AMDGPU_HW_IP_GFX, sib_va, &scb, nullptr);
                                if (src != 0) {
                                    rc = src;
                                    errMsg = [NSString stringWithFormat:@"shadow t2b submit failed (%d)", src];
                                    sib_open = false;
                                    break;
                                }
                                sib_open = false;
                                sib_cnt = 0u;
                                shadowBst.reset();
                            }
                            if (!sib_open) {
                                int brc = ctx.begin_ib_slot(&scb, &sib_va);
                                if (brc != 0) {
                                    if (!cpuShadowOuts) cpuShadowOuts = [NSMutableArray array];
                                    [cpuShadowOuts addObject:st];
                                    continue;
                                }
                                int lerc = ctx.emit_leading_acquire_if_needed(&scb, GFX11_GCR_CNTL_COMPUTE_ALL);
                                if (lerc != 0) {
                                    if (!cpuShadowOuts) cpuShadowOuts = [NSMutableArray array];
                                    [cpuShadowOuts addObject:st];
                                    continue;
                                }
                                sib_open = true;
                                shadowBst.reset();
                            }
                        }
                        int xrc = ninpia_emit_shadow_iosurface_xfer(
                            ctx, &scb, st, /*isUpload=*/false,
                            ninpia_hot_gl2_enabled() ? GFX11_GCR_CNTL_COMPUTE_L1_ONLY : GFX11_GCR_CNTL_COMPUTE_ALL,
                            &shadowBst);
                        if (xrc == 0) {
                            if (!gpuShadowDone) gpuShadowDone = [NSMutableArray array];
                            [gpuShadowDone addObject:st];
                            sib_cnt++;
                        } else {
                            if (!cpuShadowOuts) cpuShadowOuts = [NSMutableArray array];
                            [cpuShadowOuts addObject:st];
                        }
                    }
                    if (rc == 0 && sib_open && sib_cnt > 0u) {
                        if (shadowBst.compute_dirty_l2) {
                            int aerc = pm4_emit_acquire_mem_gfx11(&scb, GFX11_GCR_CNTL_COMPUTE_ALL);
                            if (aerc != 0) {
                                ctx.abandon_ib_slot(sib_va);
                                rc = -aerc;
                                errMsg = [NSString stringWithFormat:@"shadow t2b GL2 WB failed (%d)", rc];
                                sib_open = false;
                            } else {
                                shadowBst.compute_dirty_l2 = false;
                            }
                        }
                    }
                    if (rc == 0 && sib_open && sib_cnt > 0u) {
                        snprintf(ctx.cur_ib_tag, sizeof(ctx.cur_ib_tag), "shadow_rb cnt=%u", sib_cnt);
                        int src = ctx.submit_async(NINPIA_AMDGPU_HW_IP_GFX, sib_va, &scb, nullptr);
                        if (src != 0) {
                            rc = src;
                            errMsg = [NSString stringWithFormat:@"shadow t2b submit failed (%d)", src];
                        }
                    }
                }
            }

            if (ctx.queued_ib_count > 0u) {
                int frc = ctx.flush_queued(nullptr);
                if (frc != 0 && rc == 0) {
                    rc = frc;
                    errMsg = [NSString stringWithFormat:@"GPU batch submit failed (%d)", frc];
                }
            }
            if (ctx.has_transient_bos() && ctx.last_seq != 0u) {
                int wrc = ctx.wait_pending_slot();
                if (wrc != 0 && rc == 0) {
                    rc = wrc;
                    errMsg = [NSString stringWithFormat:@"GPU wait failed (%d)", wrc];
                }
            } else if (ctx.last_seq != 0u && ctx.slot) {
                async_seq = ctx.last_seq;
                async_slot = ctx.slot_idx;
                async_ring_bo = ctx.slot->ring_bo;
                async_ib_bo = ctx.slot->ib_bo;
            }
            dccClearKeep = ctx.dcc_clear_keep;
            ctx.dcc_clear_keep = nil;
        }
        pthread_mutex_unlock(&_device->_gpuSubmitLock);
        if (async_seq != 0u) {
            _lastSubmittedIp =
                (runUseComp0 && !_device->_compQueueDisabled.load(std::memory_order_acquire))
                    ? NINPIA_AMDGPU_HW_IP_COMPUTE
                    : NINPIA_AMDGPU_HW_IP_GFX;
        }
        /* Drop flatGpu immediately so per-CB batch reclamation stays 100% deterministic. */
        [flatGpu removeAllObjects];
        flatGpu = nil;
        dirtyShadowOuts = nil;
    } /* @autoreleasepool */

    if (rc == 0 && async_seq != 0u && gpuShadowDone.count == 0u) {
        for (size_t i = 0u; i < runCount; ++i) {
            NinpiaPendingCbItem &it = state->items[i];
            if (phx::ninpia_ws_can_early_schedule(rc,
                                                  async_seq,
                                                  true,
                                                  static_cast<size_t>(gpuShadowDone.count),
                                                  static_cast<size_t>(it.directMultiPlaneOuts.count),
                                                  !it.heldSids.empty(),
                                                  it.allowEarlySchedule)) {
                bool ds = false;
                dispatch_group_t sg = nil;
                [it.cb ninpiaMarkScheduledWithKStart:kStart didSchedule:&ds schedGroup:&sg];
                state->didSched[i] = ds;
                state->schedGroups[i] = sg;
            }
        }
    }

    const bool canPipeline =
        (rc == 0 &&
         async_seq != 0u &&
         cpuShadowOuts.count == 0u &&
         _waitQueue != nil &&
         ninpia_async_waitq_enabled());

    if (canPipeline) {
        NinpiaMTLCommandQueue *qRef = self;
        __block NSMutableArray<NinpiaMTLTexture *> *pipelinedGpuShadowDone = gpuShadowDone;
        gpuShadowDone = nil;
        __block NSMutableArray<NinpiaMTLTexture *> *pipelinedDccClearKeep = dccClearKeep;
        dccClearKeep = nil;

        qRef->_lastGpuSubmitNs.store(ninpia_uptime_ns(), std::memory_order_release);
        qRef->_pendingWaitCount.fetch_add(1u, std::memory_order_acq_rel);
        dispatch_async(qRef->_waitQueue, ^{
            int wrc = 0;
            NSString *wErr = nil;
            uint64_t retired = 0u;
            wrc = ninpia_wait_seq_blackbox(qRef->_device, qRef->_device->_dev,
                                        async_seq, 10000000000ull,
                                        &retired, "async_wait_coal");
            if (wrc == 0) {
                qRef->_device->_submitSlots[async_slot].last_used_ns.store(
                    ninpia_uptime_ns(), std::memory_order_relaxed);
                uint64_t expected = async_seq;
                qRef->_device->_submitSlots[async_slot].pending_seq.compare_exchange_strong(
                    expected, 0u, std::memory_order_acq_rel);
            } else {
                pthread_mutex_lock(&qRef->_device->_gpuSubmitLock);
                ninpia_submit_slot_t *s = &qRef->_device->_submitSlots[async_slot];
                if (s->pending_seq.load(std::memory_order_acquire) == async_seq) {
                    if (s->ring_bo && s->ring_bo == async_ring_bo) {
                        [qRef->_device ninpiaQuarantineBo:s->ring_bo];
                        s->ring_bo = nullptr;
                    }
                    if (s->ib_bo && s->ib_bo == async_ib_bo) {
                        [qRef->_device ninpiaQuarantineBo:s->ib_bo];
                        s->ib_bo = nullptr;
                        s->ib_next_slot = 0u;
                    }
                    s->pending_seq.store(0u, std::memory_order_release);
                }
                pthread_mutex_unlock(&qRef->_device->_gpuSubmitLock);
                wErr = [NSString stringWithFormat:@"GPU wait failed (%d)", wrc];
            }

            @autoreleasepool {
                if (wrc == 0) {
                    for (NinpiaMTLTexture *st in pipelinedGpuShadowDone) {
                        [st ninpiaBumpIOSurfaceSeedAfterGpuSync];
                    }
                }
                pipelinedGpuShadowDone = nil;
                pipelinedDccClearKeep = nil;
            }

            const double wGEnd = ninpia_monotonic_sec();
            for (size_t i = 0u; i < state->items.size(); ++i) {
                NinpiaPendingCbItem it = std::move(state->items[i]);
                dispatch_group_t sg = state->schedGroups[i];
                state->schedGroups[i] = nil;
                const bool ds = state->didSched[i];
                if (!it.cb) continue;

                NinpiaMTLCommandBuffer *cbRef = it.cb;
                it.cb = nil;
                NSArray *cbBatches = it.batches;
                it.batches = nil;
                NSMutableSet<NinpiaMTLTexture *> *cbDirectMp = it.directMultiPlaneOuts;
                it.directMultiPlaneOuts = nil;
                std::vector<uint32_t> cbSids = std::move(it.heldSids);
                it.heldSids.clear();
                const NSUInteger trailStart = it.desc.gpu_batch_count;
                const NSUInteger trailEnd = cbBatches.count;

                @autoreleasepool {
                    if (wrc == 0 && cbDirectMp.count > 0u) {
                        for (NinpiaMTLTexture *mt in cbDirectMp) {
                            if (mt->_iosurface &&
                                IOSurfaceLock(mt->_iosurface, 0, nullptr) == kIOReturnSuccess) {
                                uint32_t seed = 0u;
                                IOSurfaceUnlock(mt->_iosurface, 0, &seed);
                            }
                        }
                    }
                    for (NSUInteger ti = trailStart; ti < trailEnd; ++ti) {
                        id rem = cbBatches[ti];
                        if ([rem isKindOfClass:[NinpiaEventBatch class]]) {
                            NinpiaEventBatch *eb = static_cast<NinpiaEventBatch *>(rem);
                            const phx::NinpiaBatchKind kind =
                                eb->_isSignal ? phx::NINPIA_BATCH_SIGNAL_EVENT
                                              : phx::NINPIA_BATCH_WAIT_EVENT;
                            if (phx::ninpia_trailing_signal_action(kind, wrc) ==
                                phx::NINPIA_TRAILING_SIGNAL_EVENT) {
                                (void)[cbRef ninpiaExecEventBatch:eb errMsg:nil];
                            }
                        } else if ([rem isKindOfClass:[NinpiaFenceBatch class]]) {
                            NinpiaFenceBatch *fb = static_cast<NinpiaFenceBatch *>(rem);
                            const phx::NinpiaBatchKind kind =
                                fb->_isSignal ? phx::NINPIA_BATCH_SIGNAL_FENCE
                                              : phx::NINPIA_BATCH_WAIT_FENCE;
                            const phx::NinpiaTrailingSignalAction act =
                                phx::ninpia_trailing_signal_action(kind, wrc);
                            if (fb->_fence && !fb->_dispatched) {
                                if (act == phx::NINPIA_TRAILING_SIGNAL_FENCE) {
                                    fb->_dispatched = YES;
                                    [fb->_fence ninpiaSignalNext];
                                } else if (act == phx::NINPIA_TRAILING_ABORT_FENCE) {
                                    fb->_dispatched = YES;
                                    [fb->_fence ninpiaAbortSignal];
                                }
                            }
                        }
                    }
                }

                [cbRef ninpiaFinalizeAfterExecWithRc:wrc
                                           errMsg:wErr
                                           kStart:kStart
                                           gStart:gStart
                                             gEnd:wGEnd
                                      didSchedule:ds
                                       schedGroup:sg
                                         heldSids:&cbSids
                                          batches:&cbBatches
                             directMultiPlaneOuts:&cbDirectMp];
            }
            if (qRef->_pendingWaitCount.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
                [qRef ninpiaWakeCoalesceWait];
            }
        });
        return;
    }

    if (async_seq != 0u) {
        uint64_t retired = 0u;
        int wrc = ninpia_wait_seq_blackbox(_device, _device->_dev,
                                        async_seq, 10000000000ull,
                                        &retired, "sync_wait_coal");
        if (wrc == 0) {
            _device->_submitSlots[async_slot].last_used_ns.store(
                ninpia_uptime_ns(), std::memory_order_relaxed);
            uint64_t expected = async_seq;
            _device->_submitSlots[async_slot].pending_seq.compare_exchange_strong(
                expected, 0u, std::memory_order_acq_rel);
        } else {
            pthread_mutex_lock(&_device->_gpuSubmitLock);
            ninpia_submit_slot_t *s = &_device->_submitSlots[async_slot];
            if (s->pending_seq.load(std::memory_order_acquire) == async_seq) {
                if (s->ring_bo && s->ring_bo == async_ring_bo) {
                    [_device ninpiaQuarantineBo:s->ring_bo];
                    s->ring_bo = nullptr;
                }
                if (s->ib_bo && s->ib_bo == async_ib_bo) {
                    [_device ninpiaQuarantineBo:s->ib_bo];
                    s->ib_bo = nullptr;
                    s->ib_next_slot = 0u;
                }
                s->pending_seq.store(0u, std::memory_order_release);
            }
            pthread_mutex_unlock(&_device->_gpuSubmitLock);
            if (rc == 0) {
                rc = wrc;
                errMsg = [NSString stringWithFormat:@"GPU wait failed (%d)", wrc];
            }
        }
    }

    @autoreleasepool {
        if (rc == 0) {
            for (NinpiaMTLTexture *st in gpuShadowDone) {
                [st ninpiaBumpIOSurfaceSeedAfterGpuSync];
            }
            for (NinpiaMTLTexture *st in cpuShadowOuts) {
                if (st->_iosurfaceShadow) [st ninpiaSyncToIOSurface];
                if (st->_bufferShadow) [st ninpiaSyncToParentBuffer];
            }
        }
        gpuShadowDone = nil;
        cpuShadowOuts = nil;
        dccClearKeep = nil;
    }

    [self ninpiaDrainWaitQueue];
    const double gEnd = ninpia_monotonic_sec();

    for (size_t i = 0u; i < state->items.size(); ++i) {
        NinpiaPendingCbItem it = std::move(state->items[i]);
        dispatch_group_t sg = state->schedGroups[i];
        state->schedGroups[i] = nil;
        const bool ds = state->didSched[i];
        if (!it.cb) continue;

        NinpiaMTLCommandBuffer *cbRef = it.cb;
        it.cb = nil;
        NSArray *cbBatches = it.batches;
        it.batches = nil;
        NSMutableSet<NinpiaMTLTexture *> *cbDirectMp = it.directMultiPlaneOuts;
        it.directMultiPlaneOuts = nil;
        std::vector<uint32_t> cbSids = std::move(it.heldSids);
        it.heldSids.clear();
        const NSUInteger trailStart = it.desc.gpu_batch_count;
        const NSUInteger trailEnd = cbBatches.count;

        @autoreleasepool {
            if (rc == 0 && cbDirectMp.count > 0u) {
                for (NinpiaMTLTexture *mt in cbDirectMp) {
                    if (mt->_iosurface &&
                        IOSurfaceLock(mt->_iosurface, 0, nullptr) == kIOReturnSuccess) {
                        uint32_t seed = 0u;
                        IOSurfaceUnlock(mt->_iosurface, 0, &seed);
                    }
                }
            }
            for (NSUInteger ti = trailStart; ti < trailEnd; ++ti) {
                id rem = cbBatches[ti];
                if ([rem isKindOfClass:[NinpiaEventBatch class]]) {
                    NinpiaEventBatch *eb = static_cast<NinpiaEventBatch *>(rem);
                    const phx::NinpiaBatchKind kind =
                        eb->_isSignal ? phx::NINPIA_BATCH_SIGNAL_EVENT
                                      : phx::NINPIA_BATCH_WAIT_EVENT;
                    if (phx::ninpia_trailing_signal_action(kind, rc) ==
                        phx::NINPIA_TRAILING_SIGNAL_EVENT) {
                        (void)[cbRef ninpiaExecEventBatch:eb errMsg:nil];
                    }
                } else if ([rem isKindOfClass:[NinpiaFenceBatch class]]) {
                    NinpiaFenceBatch *fb = static_cast<NinpiaFenceBatch *>(rem);
                    const phx::NinpiaBatchKind kind =
                        fb->_isSignal ? phx::NINPIA_BATCH_SIGNAL_FENCE
                                      : phx::NINPIA_BATCH_WAIT_FENCE;
                    const phx::NinpiaTrailingSignalAction act =
                        phx::ninpia_trailing_signal_action(kind, rc);
                    if (fb->_fence && !fb->_dispatched) {
                        if (act == phx::NINPIA_TRAILING_SIGNAL_FENCE) {
                            fb->_dispatched = YES;
                            [fb->_fence ninpiaSignalNext];
                        } else if (act == phx::NINPIA_TRAILING_ABORT_FENCE) {
                            fb->_dispatched = YES;
                            [fb->_fence ninpiaAbortSignal];
                        }
                    }
                }
            }
        }

        [cbRef ninpiaFinalizeAfterExecWithRc:rc
                                   errMsg:errMsg
                                   kStart:kStart
                                   gStart:gStart
                                     gEnd:gEnd
                              didSchedule:ds
                               schedGroup:sg
                                 heldSids:&cbSids
                                  batches:&cbBatches
                     directMultiPlaneOuts:&cbDirectMp];
    }
}

@end

static inline void ninpia_bind_as_to_builder(NinpiaStageBuilder &b,
                                          id<MTLAccelerationStructure> asObj,
                                          NSUInteger bufferIndex) {
    if (bufferIndex >= NINPIA_GFX_MAX_BUF_SLOTS) return;
    if (asObj && [asObj isKindOfClass:[NinpiaMTLAccelerationStructure class]]) {
        NinpiaMTLAccelerationStructure *as = static_cast<NinpiaMTLAccelerationStructure *>(asObj);
        b.setRawVa([as ninpiaGpuVA], static_cast<uint64_t>(as->_size), 0u, as,
                   static_cast<uint32_t>(bufferIndex));
    } else {
        b.clearBuf(static_cast<uint32_t>(bufferIndex));
    }
}

static inline void ninpia_bind_ift_to_builder(NinpiaStageBuilder &b,
                                           id<MTLIntersectionFunctionTable> iftObj,
                                           NSUInteger bufferIndex) {
    if (bufferIndex >= NINPIA_GFX_MAX_BUF_SLOTS) return;
    if (iftObj && [iftObj isKindOfClass:[NinpiaMTLIntersectionFunctionTable class]]) {
        NinpiaMTLIntersectionFunctionTable *ift = static_cast<NinpiaMTLIntersectionFunctionTable *>(iftObj);
        b.setRawVa([ift ninpiaGpuVA], ift->_bo ? ift->_bo->size : 4096ull, 0u, ift,
                   static_cast<uint32_t>(bufferIndex));
    } else {
        b.clearBuf(static_cast<uint32_t>(bufferIndex));
    }
}

static inline void ninpia_bind_vft_to_builder(NinpiaStageBuilder &b,
                                           id<MTLVisibleFunctionTable> vftObj,
                                           NSUInteger bufferIndex) {
    if (bufferIndex >= NINPIA_GFX_MAX_BUF_SLOTS) return;
    if (vftObj && [vftObj isKindOfClass:[NinpiaMTLVisibleFunctionTable class]]) {
        NinpiaMTLVisibleFunctionTable *vft = static_cast<NinpiaMTLVisibleFunctionTable *>(vftObj);
        b.setRawVa([vft ninpiaGpuVA], vft->_bo ? vft->_bo->size : 4096ull, 0u, vft,
                   static_cast<uint32_t>(bufferIndex));
    } else {
        b.clearBuf(static_cast<uint32_t>(bufferIndex));
    }
}

struct NinpiaPendingEndCounterSample {
    NinpiaMTLCounterSampleBuffer *buf = nil;
    NSUInteger index = 0u;
};

/* --------------------------------------------------------------------------
 * NinpiaMTLComputeCommandEncoder
 * -------------------------------------------------------------------------- */
@implementation NinpiaMTLComputeCommandEncoder {
    NinpiaMTLCommandBuffer *_cb;
    NinpiaComputeBatch *_batch;
    NinpiaMTLComputePipelineState *_pso;
    NinpiaStageBuilder *_builder;
    NSUInteger _imageblockWidth;
    NSUInteger _imageblockHeight;
    MTLRegion _stageInRegion;
    BOOL _hasStageInRegion;
    NinpiaMTLBuffer *_stageInIndirectBuf;
    NSUInteger _stageInIndirectOff;
    NSString *_label;
    std::vector<NinpiaPendingEndCounterSample> _endCounterSamples;
    BOOL _pendingBarrier;
    BOOL _ended;
}

- (void)ninpiaReleaseBuilder {
    if (_builder) {
        if (_cb && _cb->_queue) {
            [_cb->_queue ninpiaRecycleStageBuilder:_builder];
        } else {
            delete _builder;
        }
        _builder = nullptr;
    }
}

- (void)dealloc {
    [self ninpiaReleaseBuilder];
}

- (instancetype)initWithCommandBuffer:(NinpiaMTLCommandBuffer *)cb {
    return [self initWithCommandBuffer:cb dispatchType:MTLDispatchTypeSerial];
}

- (instancetype)initWithCommandBuffer:(NinpiaMTLCommandBuffer *)cb
                         dispatchType:(MTLDispatchType)dispatchType {
    self = [super init];
    if (self) {
        _cb = cb;
        _batch = (cb && cb->_queue)
                     ? static_cast<NinpiaComputeBatch *>([cb->_queue ninpiaBorrowComputeBatch])
                     : [[NinpiaComputeBatch alloc] init];
        _batch->_dispatchType = dispatchType;
        _builder = (cb && cb->_queue)
                       ? static_cast<NinpiaStageBuilder *>([cb->_queue ninpiaBorrowStageBuilder])
                       : new NinpiaStageBuilder();
    }
    return self;
}

- (instancetype)initWithCommandBuffer:(NinpiaMTLCommandBuffer *)cb
                           descriptor:(MTLComputePassDescriptor *)desc {
    MTLDispatchType dt = MTLDispatchTypeSerial;
    if (desc && [desc respondsToSelector:@selector(dispatchType)]) {
        dt = desc.dispatchType;
    }
    self = [self initWithCommandBuffer:cb dispatchType:dt];
    if (self && desc && cb && cb->_device &&
        cb->_device->_liveCounterSampleBuffers.load(std::memory_order_acquire) > 0u &&
        [desc respondsToSelector:@selector(sampleBufferAttachments)]) {
        MTLComputePassSampleBufferAttachmentDescriptorArray *arr = desc.sampleBufferAttachments;
        for (NSUInteger si = 0u; si < 4u; ++si) {
            MTLComputePassSampleBufferAttachmentDescriptor *att = arr[si];
            if (!att || !att.sampleBuffer || ![att.sampleBuffer isKindOfClass:[NinpiaMTLCounterSampleBuffer class]]) {
                continue;
            }
            NinpiaMTLCounterSampleBuffer *csb = static_cast<NinpiaMTLCounterSampleBuffer *>(att.sampleBuffer);
            if (att.startOfEncoderSampleIndex != MTLCounterDontSample &&
                att.startOfEncoderSampleIndex < csb->_sampleCount) {
                NinpiaComputeDispatchRec srec{};
                srec.isCounterSample = YES;
                srec.counterBuf = csb;
                srec.counterIndex = att.startOfEncoderSampleIndex;
                srec.counterBarrier = NO;
                _batch->_dispatches.push_back(std::move(srec));
            }
            if (att.endOfEncoderSampleIndex != MTLCounterDontSample &&
                att.endOfEncoderSampleIndex < csb->_sampleCount) {
                NinpiaPendingEndCounterSample pe{};
                pe.buf = csb;
                pe.index = att.endOfEncoderSampleIndex;
                _endCounterSamples.push_back(std::move(pe));
            }
        }
    }
    return self;
}

- (id<MTLDevice>)device { return _cb ? _cb->_device : nil; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (MTLDispatchType)dispatchType { return _batch ? _batch->_dispatchType : MTLDispatchTypeSerial; }

- (void)setComputePipelineState:(id<MTLComputePipelineState>)state {
    if ([state isKindOfClass:[NinpiaMTLComputePipelineState class]]) {
        _pso = static_cast<NinpiaMTLComputePipelineState *>(state);
    } else {
        _pso = nil;
    }
}

- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_builder || index >= NINPIA_MAX_BUF_SLOTS) return;
    _builder->setBuffer(buffer, offset, 0u, static_cast<uint32_t>(index));
}

- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_builder || index >= NINPIA_MAX_BUF_SLOTS) return;
    _builder->setBufferOffset(offset, static_cast<uint32_t>(index));
}

- (void)setAccelerationStructure:(nullable id<MTLAccelerationStructure>)accelerationStructure
                   atBufferIndex:(NSUInteger)bufferIndex {
    if (!_builder || bufferIndex >= NINPIA_MAX_BUF_SLOTS) return;
    ninpia_bind_as_to_builder(*_builder, accelerationStructure, bufferIndex);
}

- (void)setIntersectionFunctionTable:(nullable id<MTLIntersectionFunctionTable>)intersectionFunctionTable
                       atBufferIndex:(NSUInteger)bufferIndex {
    if (!_builder || bufferIndex >= NINPIA_MAX_BUF_SLOTS) return;
    ninpia_bind_ift_to_builder(*_builder, intersectionFunctionTable, bufferIndex);
}

- (void)setIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __nullable [__nonnull])intersectionFunctionTables
                      withBufferRange:(NSRange)range {
    if (range.location >= NINPIA_MAX_BUF_SLOTS) return;
    const NSUInteger maxN = NINPIA_MAX_BUF_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setIntersectionFunctionTable:(intersectionFunctionTables ? intersectionFunctionTables[i] : nil)
                             atBufferIndex:(range.location + i)];
    }
}

- (void)setVisibleFunctionTable:(nullable id<MTLVisibleFunctionTable>)visibleFunctionTable
                  atBufferIndex:(NSUInteger)bufferIndex {
    if (!_builder || bufferIndex >= NINPIA_MAX_BUF_SLOTS) return;
    ninpia_bind_vft_to_builder(*_builder, visibleFunctionTable, bufferIndex);
}

- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __nullable [__nonnull])visibleFunctionTables
                 withBufferRange:(NSRange)range {
    if (range.location >= NINPIA_MAX_BUF_SLOTS) return;
    const NSUInteger maxN = NINPIA_MAX_BUF_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setVisibleFunctionTable:(visibleFunctionTables ? visibleFunctionTables[i] : nil)
                        atBufferIndex:(range.location + i)];
    }
}

- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained *)buffers
           offsets:(const NSUInteger *)offsets
         withRange:(NSRange)range {
    if (!_builder || range.location >= NINPIA_MAX_BUF_SLOTS) return;
    const NSUInteger maxN = NINPIA_MAX_BUF_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        _builder->setBuffer(buffers ? buffers[i] : nil,
                            offsets ? offsets[i] : 0u,
                            0u,
                            static_cast<uint32_t>(range.location + i));
    }
}

- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (!_builder || index >= NINPIA_MAX_BUF_SLOTS) return;
    _builder->setBytes(bytes, length, 0u, static_cast<uint32_t>(index));
}

- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    if (!_builder || index >= NINPIA_MAX_BUF_SLOTS) return;
    _builder->setBuffer(buffer, offset, stride, static_cast<uint32_t>(index));
}

- (void)setBufferOffset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    if (!_builder || index >= NINPIA_MAX_BUF_SLOTS) return;
    _builder->setBufferOffsetStride(offset, stride, static_cast<uint32_t>(index));
}

- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained *)buffers
           offsets:(const NSUInteger *)offsets
  attributeStrides:(const NSUInteger *)strides
         withRange:(NSRange)range {
    if (!_builder || range.location >= NINPIA_MAX_BUF_SLOTS) return;
    const NSUInteger maxN = NINPIA_MAX_BUF_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        _builder->setBuffer(buffers ? buffers[i] : nil,
                            offsets ? offsets[i] : 0u,
                            strides ? strides[i] : 0u,
                            static_cast<uint32_t>(range.location + i));
    }
}

- (void)setBytes:(const void *)bytes length:(NSUInteger)length attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    if (!_builder || index >= NINPIA_MAX_BUF_SLOTS) return;
    _builder->setBytes(bytes, length, stride, static_cast<uint32_t>(index));
}

- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (!_builder || index >= NINPIA_GFX_MAX_TEX_SLOTS) return;
    if (texture && ![texture isKindOfClass:[NinpiaMTLTexture class]] && ninpia_diag_level() >= 1) {
        ninpia_diag_log("compute.setTexture(%lu): unexpected class %s",
                     (unsigned long)index, object_getClassName(texture));
    }
    NinpiaMTLTexture *tex = [texture isKindOfClass:[NinpiaMTLTexture class]]
                             ? static_cast<NinpiaMTLTexture *>(texture)
                             : nil;
    _builder->setTexture(tex, static_cast<uint32_t>(index));
}

- (void)setTextures:(const id<MTLTexture> __unsafe_unretained *)textures withRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_TEX_SLOTS) return;
    const NSUInteger maxN = NINPIA_GFX_MAX_TEX_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setTexture:(textures ? textures[i] : nil) atIndex:(range.location + i)];
    }
}

- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    if (!_builder || index >= NINPIA_GFX_MAX_SAMP_SLOTS) return;
    NinpiaMTLSamplerState *s = [sampler isKindOfClass:[NinpiaMTLSamplerState class]]
                                ? static_cast<NinpiaMTLSamplerState *>(sampler)
                                : nil;
    _builder->setSampler(s, static_cast<uint32_t>(index));
}

- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)samplers
               withRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_SAMP_SLOTS) return;
    const NSUInteger maxN = NINPIA_GFX_MAX_SAMP_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setSamplerState:(samplers ? samplers[i] : nil) atIndex:(range.location + i)];
    }
}

- (void)setSamplerState:(id<MTLSamplerState>)sampler
            lodMinClamp:(float)lodMinClamp
            lodMaxClamp:(float)lodMaxClamp
                atIndex:(NSUInteger)index {
    if (!_builder || index >= NINPIA_GFX_MAX_SAMP_SLOTS) return;
    NinpiaMTLSamplerState *s = [sampler isKindOfClass:[NinpiaMTLSamplerState class]]
                                ? static_cast<NinpiaMTLSamplerState *>(sampler)
                                : nil;
    _builder->setSamplerLod(s, lodMinClamp, lodMaxClamp, static_cast<uint32_t>(index));
}

- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)samplers
            lodMinClamps:(const float *)lodMinClamps
            lodMaxClamps:(const float *)lodMaxClamps
               withRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_SAMP_SLOTS) return;
    const NSUInteger maxN = NINPIA_GFX_MAX_SAMP_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setSamplerState:(samplers ? samplers[i] : nil)
                  lodMinClamp:(lodMinClamps ? lodMinClamps[i] : 0.0f)
                  lodMaxClamp:(lodMaxClamps ? lodMaxClamps[i] : 15.0f)
                      atIndex:(range.location + i)];
    }
}

- (void)updateFence:(id<MTLFence>)fence {
    if (_ended || ![fence isKindOfClass:[NinpiaMTLFence class]]) return;
    if (!_batch->_dispatches.empty()) {
        const MTLDispatchType dt = _batch->_dispatchType;
        [_cb ninpiaAppendBatch:_batch];
        _batch = (_cb && _cb->_queue)
                     ? static_cast<NinpiaComputeBatch *>([_cb->_queue ninpiaBorrowComputeBatch])
                     : [[NinpiaComputeBatch alloc] init];
        _batch->_dispatchType = dt;
    }
    NinpiaFenceBatch *fb = [[NinpiaFenceBatch alloc] init];
    fb->_fence = static_cast<NinpiaMTLFence *>(fence);
    [fb->_fence ninpiaEncodeUpdate];
    fb->_isSignal = YES;
    [_cb ninpiaAppendBatch:fb];
}

- (void)waitForFence:(id<MTLFence>)fence {
    if (_ended || ![fence isKindOfClass:[NinpiaMTLFence class]]) return;
    if (!_batch->_dispatches.empty()) {
        const MTLDispatchType dt = _batch->_dispatchType;
        [_cb ninpiaAppendBatch:_batch];
        _batch = (_cb && _cb->_queue)
                     ? static_cast<NinpiaComputeBatch *>([_cb->_queue ninpiaBorrowComputeBatch])
                     : [[NinpiaComputeBatch alloc] init];
        _batch->_dispatchType = dt;
    }
    NinpiaMTLFence *f = static_cast<NinpiaMTLFence *>(fence);
    NinpiaFenceBatch *fb = [[NinpiaFenceBatch alloc] init];
    fb->_fence = f;
    fb->_waitGen = [f ninpiaReserveWaitTarget];
    fb->_isSignal = NO;
    [_cb ninpiaAppendBatch:fb];
}

- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    if (!_builder || index >= NINPIA_MAX_BUF_SLOTS) return;
    _builder->setTgMem(length, static_cast<uint32_t>(index));
}

- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height {
    if (_ended) return;
    _imageblockWidth = width;
    _imageblockHeight = height;
}

- (void)setStageInRegion:(MTLRegion)region {
    if (_ended) return;
    _stageInRegion = region;
    _hasStageInRegion = YES;
    _stageInIndirectBuf = nil;
    _stageInIndirectOff = 0u;
}

- (void)setStageInRegionWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer
                      indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (_ended) return;
    _hasStageInRegion = YES;
    _stageInIndirectBuf = [indirectBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                              ? static_cast<NinpiaMTLBuffer *>(indirectBuffer)
                              : nil;
    _stageInIndirectOff = indirectBufferOffset;
}

- (void)ninpiaRecordDispatch:(MTLSize)grid
     threadsPerThreadgroup:(MTLSize)tg
         isDispatchThreads:(BOOL)isThreads {
    if (_ended) return;
    if (!_pso) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("compute dispatch dropped: nil PSO (grid=%lux%lux%lu tg=%lux%lux%lu isThreads=%d)",
                         (unsigned long)grid.width, (unsigned long)grid.height, (unsigned long)grid.depth,
                         (unsigned long)tg.width, (unsigned long)tg.height, (unsigned long)tg.depth,
                         (int)isThreads);
        }
        return;
    }
    NinpiaStageSnapPtr snap = _builder ? _builder->snapshot() : ninpia_empty_stage_snapshot();
    if (ninpia_diag_level() >= 2 &&
        !__atomic_exchange_n(&_pso->_diagLogged, YES, __ATOMIC_RELAXED)) {
        const uint64_t bufMask = snap->bufMask;
        const uint64_t texMask = snap->texMask[0];
        const uint64_t sampMask = snap->sampMask;
        NSString *fn = (_pso->_function && _pso->_function->_name)
                           ? _pso->_function->_name
                           : @"?";
        NinpiaMTLTexture *t0 = snap->findTex(0u);
        if (t0) {
            ninpia_diag_log("dispatch fn=%s grid=%lux%lux%lu tg=%lux%lux%lu isThreads=%d lds=%u dynLds0=%lu scratch=%u bufMask=0x%llx texMask=0x%llx sampMask=0x%llx inlineSmp=%u tex0=%lux%lu(fmt=%lu,mode=%lu,bpr=%lu)",
                         [fn UTF8String],
                         (unsigned long)grid.width, (unsigned long)grid.height, (unsigned long)grid.depth,
                         (unsigned long)tg.width, (unsigned long)tg.height, (unsigned long)tg.depth,
                         (int)isThreads,
                         _pso->_compiled.lds_bytes,
                         static_cast<unsigned long>(snap->findTgLen(0u)),
                         _pso->_compiled.scratch_bytes_per_wave,
                         (unsigned long long)bufMask,
                         (unsigned long long)texMask,
                         (unsigned long long)sampMask,
                         _pso->_compiled.num_inline_samplers,
                         (unsigned long)t0->_width,
                         (unsigned long)t0->_height,
                         (unsigned long)t0->_pixelFormat,
                         (unsigned long)t0->_storageMode,
                         (unsigned long)t0->_bytesPerRow);
        } else {
            ninpia_diag_log("dispatch fn=%s grid=%lux%lux%lu tg=%lux%lux%lu isThreads=%d lds=%u dynLds0=%lu scratch=%u bufMask=0x%llx texMask=0x%llx sampMask=0x%llx inlineSmp=%u",
                         [fn UTF8String],
                         (unsigned long)grid.width, (unsigned long)grid.height, (unsigned long)grid.depth,
                         (unsigned long)tg.width, (unsigned long)tg.height, (unsigned long)tg.depth,
                         (int)isThreads,
                         _pso->_compiled.lds_bytes,
                         static_cast<unsigned long>(snap->findTgLen(0u)),
                         _pso->_compiled.scratch_bytes_per_wave,
                         (unsigned long long)bufMask,
                         (unsigned long long)texMask,
                         (unsigned long long)sampMask,
                         _pso->_compiled.num_inline_samplers);
        }
    }
    if (snap->hasIOSurfTex) {
        _batch->_hasIOSurfTex = YES;
    }
    NinpiaComputeDispatchRec &cmd = _batch->_dispatches.emplace_back();
    cmd.pso = _pso;
    cmd.state = std::move(snap);
    cmd.gridDim = grid;
    cmd.threadsPerTG = tg;
    cmd.imageblockWidth = _imageblockWidth;
    cmd.imageblockHeight = _imageblockHeight;
    cmd.isDispatchThreads = isThreads;
    cmd.hasStageInRegion = _hasStageInRegion;
    if (_hasStageInRegion) {
        cmd.stageInOrigin[0] = static_cast<uint32_t>(_stageInRegion.origin.x);
        cmd.stageInOrigin[1] = static_cast<uint32_t>(_stageInRegion.origin.y);
        cmd.stageInOrigin[2] = static_cast<uint32_t>(_stageInRegion.origin.z);
        cmd.stageInSize[0] = static_cast<uint32_t>(_stageInRegion.size.width);
        cmd.stageInSize[1] = static_cast<uint32_t>(_stageInRegion.size.height);
        cmd.stageInSize[2] = static_cast<uint32_t>(_stageInRegion.size.depth);
    }
    cmd.barrierBeforeDispatch = _pendingBarrier;
    _pendingBarrier = NO;
}

- (void)dispatchThreadgroups:(MTLSize)threadgroupsPerGrid
       threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    [self ninpiaRecordDispatch:threadgroupsPerGrid
      threadsPerThreadgroup:threadsPerThreadgroup
          isDispatchThreads:NO];
}

- (void)dispatchThreads:(MTLSize)threadsPerGrid
  threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    [self ninpiaRecordDispatch:threadsPerGrid
      threadsPerThreadgroup:threadsPerThreadgroup
          isDispatchThreads:YES];
}

- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer
                          indirectBufferOffset:(NSUInteger)indirectBufferOffset
                         threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    if (_ended) return;
    if (!_pso) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("compute indirect dispatch dropped: nil PSO (off=%lu tg=%lux%lux%lu)",
                         (unsigned long)indirectBufferOffset,
                         (unsigned long)threadsPerThreadgroup.width,
                         (unsigned long)threadsPerThreadgroup.height,
                         (unsigned long)threadsPerThreadgroup.depth);
        }
        return;
    }
    NinpiaStageSnapPtr snap = _builder ? _builder->snapshot() : ninpia_empty_stage_snapshot();
    if (snap->hasIOSurfTex) {
        _batch->_hasIOSurfTex = YES;
    }
    NinpiaComputeDispatchRec cmd{};
    cmd.pso = _pso;
    cmd.state = std::move(snap);
    cmd.gridDim = MTLSizeMake(1u, 1u, 1u);
    cmd.threadsPerTG = threadsPerThreadgroup;
    cmd.imageblockWidth = _imageblockWidth;
    cmd.imageblockHeight = _imageblockHeight;
    cmd.isDispatchThreads = NO;
    cmd.isIndirect = YES;
    cmd.indirectBuffer = [indirectBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                             ? static_cast<NinpiaMTLBuffer *>(indirectBuffer)
                             : nil;
    cmd.indirectOffset = indirectBufferOffset;
    cmd.hasStageInRegion = _hasStageInRegion;
    if (_hasStageInRegion) {
        cmd.stageInOrigin[0] = static_cast<uint32_t>(_stageInRegion.origin.x);
        cmd.stageInOrigin[1] = static_cast<uint32_t>(_stageInRegion.origin.y);
        cmd.stageInOrigin[2] = static_cast<uint32_t>(_stageInRegion.origin.z);
        cmd.stageInSize[0] = static_cast<uint32_t>(_stageInRegion.size.width);
        cmd.stageInSize[1] = static_cast<uint32_t>(_stageInRegion.size.height);
        cmd.stageInSize[2] = static_cast<uint32_t>(_stageInRegion.size.depth);
    }
    cmd.barrierBeforeDispatch = _pendingBarrier;
    _pendingBarrier = NO;
    _batch->_dispatches.push_back(std::move(cmd));
}

- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer
                      withRange:(NSRange)executionRange {
    if (_ended || ![indirectCommandBuffer isKindOfClass:[NinpiaMTLIndirectCommandBuffer class]]) return;
    NinpiaStageSnapPtr snap = _builder ? _builder->snapshot() : ninpia_empty_stage_snapshot();
    if (snap->hasIOSurfTex) {
        _batch->_hasIOSurfTex = YES;
    }
    NinpiaComputeDispatchRec cmd{};
    cmd.isIcbExec = YES;
    cmd.icb = static_cast<NinpiaMTLIndirectCommandBuffer *>(indirectCommandBuffer);
    cmd.icbRange = executionRange;
    cmd.pso = _pso;
    cmd.state = std::move(snap);
    cmd.imageblockWidth = _imageblockWidth;
    cmd.imageblockHeight = _imageblockHeight;
    cmd.hasStageInRegion = _hasStageInRegion;
    if (_hasStageInRegion) {
        cmd.stageInOrigin[0] = static_cast<uint32_t>(_stageInRegion.origin.x);
        cmd.stageInOrigin[1] = static_cast<uint32_t>(_stageInRegion.origin.y);
        cmd.stageInOrigin[2] = static_cast<uint32_t>(_stageInRegion.origin.z);
        cmd.stageInSize[0] = static_cast<uint32_t>(_stageInRegion.size.width);
        cmd.stageInSize[1] = static_cast<uint32_t>(_stageInRegion.size.height);
        cmd.stageInSize[2] = static_cast<uint32_t>(_stageInRegion.size.depth);
    }
    cmd.barrierBeforeDispatch = _pendingBarrier;
    _pendingBarrier = NO;
    _batch->_hasIcbExec = YES;
    _batch->_dispatches.push_back(std::move(cmd));
}

- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer
                 indirectBuffer:(id<MTLBuffer>)indirectRangeBuffer
           indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (_ended || ![indirectCommandBuffer isKindOfClass:[NinpiaMTLIndirectCommandBuffer class]]) return;
    NinpiaStageSnapPtr snap = _builder ? _builder->snapshot() : ninpia_empty_stage_snapshot();
    if (snap->hasIOSurfTex) {
        _batch->_hasIOSurfTex = YES;
    }
    NinpiaComputeDispatchRec cmd{};
    cmd.isIcbExec = YES;
    cmd.icb = static_cast<NinpiaMTLIndirectCommandBuffer *>(indirectCommandBuffer);
    cmd.icbRangeBuf = [indirectRangeBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                          ? static_cast<NinpiaMTLBuffer *>(indirectRangeBuffer)
                          : nil;
    cmd.icbRangeOff = indirectBufferOffset;
    cmd.pso = _pso;
    cmd.state = std::move(snap);
    cmd.imageblockWidth = _imageblockWidth;
    cmd.imageblockHeight = _imageblockHeight;
    cmd.hasStageInRegion = _hasStageInRegion;
    if (_hasStageInRegion) {
        cmd.stageInOrigin[0] = static_cast<uint32_t>(_stageInRegion.origin.x);
        cmd.stageInOrigin[1] = static_cast<uint32_t>(_stageInRegion.origin.y);
        cmd.stageInOrigin[2] = static_cast<uint32_t>(_stageInRegion.origin.z);
        cmd.stageInSize[0] = static_cast<uint32_t>(_stageInRegion.size.width);
        cmd.stageInSize[1] = static_cast<uint32_t>(_stageInRegion.size.height);
        cmd.stageInSize[2] = static_cast<uint32_t>(_stageInRegion.size.depth);
    }
    cmd.barrierBeforeDispatch = _pendingBarrier;
    _pendingBarrier = NO;
    _batch->_hasIcbExec = YES;
    _batch->_dispatches.push_back(std::move(cmd));
}

- (void)memoryBarrierWithScope:(MTLBarrierScope)scope {
    (void)scope;
    if (!_ended) _pendingBarrier = YES;
}

- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained *)resources
                             count:(NSUInteger)count {
    (void)resources;
    (void)count;
    if (!_ended) _pendingBarrier = YES;
}

- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage {
    if (!resource || !_batch) return;
    if (!_batch->_usedResources) {
        _batch->_usedResources = [NSMutableArray array];
    }
    [_batch->_usedResources addObject:resource];
    if ((usage & MTLResourceUsageWrite) != 0u && [resource isKindOfClass:[NinpiaMTLTexture class]]) {
        NinpiaMTLTexture *t = static_cast<NinpiaMTLTexture *>(resource);
        if (t->_iosurfaceShadow || t->_bufferShadow) {
            if (!_batch->_usedWriteShadowTextures) {
                _batch->_usedWriteShadowTextures = [NSMutableArray array];
            }
            [_batch->_usedWriteShadowTextures addObject:t];
        }
    }
}

- (void)useResources:(const id<MTLResource> __unsafe_unretained *)resources
               count:(NSUInteger)count
               usage:(MTLResourceUsage)usage {
    if (!resources) return;
    for (NSUInteger i = 0u; i < count; ++i) {
        [self useResource:resources[i] usage:usage];
    }
}

- (void)useHeap:(id<MTLHeap>)heap {
    if (heap && _batch) {
        if (!_batch->_usedResources) {
            _batch->_usedResources = [NSMutableArray array];
        }
        [_batch->_usedResources addObject:heap];
    }
}
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained *)heaps count:(NSUInteger)count {
    if (!heaps) return;
    for (NSUInteger i = 0u; i < count; ++i) {
        [self useHeap:heaps[i]];
    }
}
- (void)useResidencySet:(id<MTLResidencySet>)residencySet {
    if (!_ended && _cb && residencySet) [_cb useResidencySet:residencySet];
}
- (void)useResidencySets:(const id<MTLResidencySet> __unsafe_unretained *)residencySets count:(NSUInteger)count {
    if (!_ended && _cb && residencySets && count > 0u) [_cb useResidencySets:residencySets count:count];
}
- (void)setThreadgroupDistributionMode:(NSInteger)mode { (void)mode; }
- (void)setThreadgroupDistributionModeWithClusterGroupIndex:(uint32_t)idx { (void)idx; }
- (void)setThreadgroupPackingDisabled:(BOOL)disabled { (void)disabled; }
- (unsigned long long)globalTraceObjectID {
    return static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(self));
}

- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier {
    if (_ended || ![sampleBuffer isKindOfClass:[NinpiaMTLCounterSampleBuffer class]]) return;
    NinpiaMTLCounterSampleBuffer *csb = static_cast<NinpiaMTLCounterSampleBuffer *>(sampleBuffer);
    if (sampleIndex >= csb->_sampleCount) return;
    NinpiaComputeDispatchRec cmd{};
    cmd.isCounterSample = YES;
    cmd.counterBuf = csb;
    cmd.counterIndex = sampleIndex;
    cmd.counterBarrier = barrier;
    _batch->_dispatches.push_back(std::move(cmd));
}

- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }

- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    for (const NinpiaPendingEndCounterSample &pe : _endCounterSamples) {
        NinpiaComputeDispatchRec cmd{};
        cmd.isCounterSample = YES;
        cmd.counterBuf = pe.buf;
        cmd.counterIndex = pe.index;
        cmd.counterBarrier = YES;
        _batch->_dispatches.push_back(std::move(cmd));
    }
    _endCounterSamples.clear();
    [_cb ninpiaAppendBatch:_batch];
    _batch = nil;
    [self ninpiaReleaseBuilder];
}

@end

/* --------------------------------------------------------------------------
 * NinpiaMTLRenderCommandEncoder
 * -------------------------------------------------------------------------- */
@implementation NinpiaMTLRenderCommandEncoder {
    NinpiaMTLCommandBuffer *_cb;
    NinpiaRenderBatch *_batch;
    BOOL _isParallelSubEncoder;
    NinpiaMTLRenderPipelineState *_pso;
    NinpiaRenderEncoderState *_encState;
    BOOL _hasBlendColor;
    float _blendColor[4];
    NinpiaMTLDepthStencilState *_depthStencilState;
    uint32_t _stencilRefFront;
    uint32_t _stencilRefBack;
    BOOL _hasViewport;
    MTLViewport _viewport;
    BOOL _hasScissor;
    MTLScissorRect _scissor;
    MTLCullMode _cullMode;
    MTLWinding _frontFacingWinding;
    MTLTriangleFillMode _triangleFillMode;
    MTLDepthClipMode _depthClipMode;
    float _depthBias;
    float _depthBiasSlopeScale;
    float _depthBiasClamp;
    NinpiaMTLBuffer *_tessFactorBuffer;
    NSUInteger _tessFactorOffset;
    NSUInteger _tessFactorInstanceStride;
    float _tessFactorScale;
    std::vector<NinpiaPendingEndCounterSample> _endCounterSamples;
    BOOL _pendingBarrier;
    NSString *_label;
    BOOL _ended;
}

- (void)ninpiaReleaseEncoderState {
    if (!_encState) return;
    NinpiaRenderEncoderState *st = _encState;
    _encState = nullptr;
    if (_cb && _cb->_queue) {
        [_cb->_queue ninpiaRecycleEncoderState:st];
    } else {
        delete st;
    }
}

- (void)dealloc {
    [self ninpiaReleaseEncoderState];
}

- (NinpiaStageBuilder &)ninpiaEnsureObjBuilder {
    if (!_encState) {
        _encState = (_cb && _cb->_queue) ? [_cb->_queue ninpiaBorrowEncoderState]
                                         : new NinpiaRenderEncoderState();
    }
    if (!_encState->objBuilder) {
        _encState->objBuilder = std::make_unique<NinpiaStageBuilder>();
    }
    return *_encState->objBuilder;
}

- (NinpiaStageBuilder &)ninpiaEnsureMeshBuilder {
    if (!_encState) {
        _encState = (_cb && _cb->_queue) ? [_cb->_queue ninpiaBorrowEncoderState]
                                         : new NinpiaRenderEncoderState();
    }
    if (!_encState->meshBuilder) {
        _encState->meshBuilder = std::make_unique<NinpiaStageBuilder>();
    }
    return *_encState->meshBuilder;
}

- (instancetype)initWithCommandBuffer:(NinpiaMTLCommandBuffer *)cb
                           descriptor:(MTLRenderPassDescriptor *)desc
                  isParallelSubEncoder:(BOOL)isParallelSub {
    self = [self initWithCommandBuffer:cb descriptor:desc];
    if (self) {
        _isParallelSubEncoder = isParallelSub;
        if (isParallelSub) {
            /* Only the master batch executes pass-level start/end counter samples. */
            _batch->_draws.clear();
            _endCounterSamples.clear();
        }
    }
    return self;
}

- (void)ninpiaMergeIntoMasterBatch:(NinpiaRenderBatch *)master {
    if (!_batch || !master) return;
    if (!_batch->_draws.empty()) {
        master->_draws.reserve(master->_draws.size() + _batch->_draws.size());
        for (NinpiaRenderDrawRec &d : _batch->_draws) {
            master->_draws.push_back(std::move(d));
        }
        _batch->_draws.clear();
    }
    if (_batch->_hasIcbExec) master->_hasIcbExec = YES;
    if (_batch->_hasPatchDraw) master->_hasPatchDraw = YES;
    if (_batch->_hasMeshDraw) master->_hasMeshDraw = YES;
    if (_batch->_hasShadowTex) master->_hasShadowTex = YES;
    if (_batch->_hasIOSurfTex) master->_hasIOSurfTex = YES;
    if (_batch->_usedResources.count > 0u) {
        if (!master->_usedResources) master->_usedResources = [NSMutableArray array];
        [master->_usedResources addObjectsFromArray:_batch->_usedResources];
        [_batch->_usedResources removeAllObjects];
    }
    if (_batch->_usedWriteShadowTextures.count > 0u) {
        if (!master->_usedWriteShadowTextures) master->_usedWriteShadowTextures = [NSMutableArray array];
        [master->_usedWriteShadowTextures addObjectsFromArray:_batch->_usedWriteShadowTextures];
        [_batch->_usedWriteShadowTextures removeAllObjects];
    }
}

- (NinpiaRenderBatch *)ninpiaRenderBatch {
    return _batch;
}

- (NinpiaRenderBatch *)ninpiaTakeRenderBatch {
    NinpiaRenderBatch *b = _batch;
    _batch = nil;
    _isParallelSubEncoder = YES;
    _ended = YES;
    [self ninpiaReleaseEncoderState];
    return b;
}

- (instancetype)initWithCommandBuffer:(NinpiaMTLCommandBuffer *)cb
                           descriptor:(MTLRenderPassDescriptor *)desc {
    self = [super init];
    if (self) {
        _cb = cb;
        _batch = cb && cb->_queue
            ? static_cast<NinpiaRenderBatch *>([cb->_queue ninpiaBorrowRenderBatch])
            : [[NinpiaRenderBatch alloc] init];
        _encState = (cb && cb->_queue)
            ? [cb->_queue ninpiaBorrowEncoderState]
            : new NinpiaRenderEncoderState();
        _cullMode = MTLCullModeNone;
        _frontFacingWinding = MTLWindingClockwise;
        _triangleFillMode = MTLTriangleFillModeFill;
        _depthClipMode = MTLDepthClipModeClip;
        _tessFactorScale = 1.0f;
        if (desc) {
            _batch->_renderTargetArrayLength = desc.renderTargetArrayLength;
            _batch->_renderTargetWidth = desc.renderTargetWidth;
            _batch->_renderTargetHeight = desc.renderTargetHeight;
            _batch->_defaultRasterSampleCount = desc.defaultRasterSampleCount;
            _batch->_customSamplePosCount = 0u;
            if ([desc respondsToSelector:@selector(getSamplePositions:count:)]) {
                const NSUInteger npos = [desc getSamplePositions:nullptr count:0u];
                if (npos > 0u && npos <= NINPIA_MSAA_MAX_SAMPLES) {
                    (void)[desc getSamplePositions:_batch->_customSamplePos count:npos];
                    _batch->_customSamplePosCount = npos;
                }
            }
            /* v75: Non-allocating attachment probe via Metal.framework's _descriptorAtIndex:
             * (returns nil without heap-allocating unused colorAttachments[1..7] or untouched
             * depth/stencil descriptors on MTLRenderPassDescriptorInternal, eliminating 8-9
             * ObjC alloc+dealloc pairs per render pass in Chromium/Electron/WindowServer). */
            static SEL kDescAtIdxSel = sel_registerName("_descriptorAtIndex:");
            static Class kInternalRpdCls = NSClassFromString(@"MTLRenderPassDescriptorInternal");
            MTLRenderPassColorAttachmentDescriptorArray *colorArr = desc.colorAttachments;
            const bool hasFastIdx = (colorArr != nil && [colorArr respondsToSelector:kDescAtIdxSel]);
            const bool isInternalRpd = (hasFastIdx && kInternalRpdCls != Nil &&
                                        [desc isKindOfClass:kInternalRpdCls]);
            using DescAtIdxFn = id (*)(id, SEL, NSUInteger);
            const DescAtIdxFn descAtIdx = reinterpret_cast<DescAtIdxFn>(objc_msgSend);
            for (uint32_t i = 0u; i < 8u; ++i) {
                id rawAtt = hasFastIdx ? descAtIdx(colorArr, kDescAtIdxSel, i)
                                       : colorArr[i];
                if (!rawAtt) continue;
                MTLRenderPassColorAttachmentDescriptor *att =
                    static_cast<MTLRenderPassColorAttachmentDescriptor *>(rawAtt);
                id<MTLTexture> ctex = att.texture;
                if ([ctex isKindOfClass:[NinpiaMTLTexture class]]) {
                    _batch->_colorTextures[i] = static_cast<NinpiaMTLTexture *>(ctex);
                }
                _batch->_colorLevels[i] = att.level;
                _batch->_colorSlices[i] = att.slice;
                _batch->_loadActions[i] = att.loadAction;
                _batch->_storeActions[i] = att.storeAction;
                _batch->_clearColors[i] = att.clearColor;
                id<MTLTexture> rtex = att.resolveTexture;
                if ([rtex isKindOfClass:[NinpiaMTLTexture class]]) {
                    _batch->_resolveTextures[i] = static_cast<NinpiaMTLTexture *>(rtex);
                }
                _batch->_resolveLevels[i] = att.resolveLevel;
                _batch->_resolveSlices[i] = att.resolveSlice;
            }
            id rawDepth = isInternalRpd ? descAtIdx(colorArr, kDescAtIdxSel, 8u) : desc.depthAttachment;
            if (rawDepth && (!isInternalRpd || [rawDepth isKindOfClass:[MTLRenderPassDepthAttachmentDescriptor class]])) {
                MTLRenderPassDepthAttachmentDescriptor *da =
                    static_cast<MTLRenderPassDepthAttachmentDescriptor *>(rawDepth);
                id<MTLTexture> dtex = da.texture;
                if (dtex) {
                    if ([dtex isKindOfClass:[NinpiaMTLTexture class]]) {
                        _batch->_depthTexture = static_cast<NinpiaMTLTexture *>(dtex);
                    }
                    _batch->_depthLevel = da.level;
                    _batch->_depthSlice = da.slice;
                    _batch->_depthLoadAction = da.loadAction;
                    _batch->_depthStoreAction = da.storeAction;
                    _batch->_clearDepth = da.clearDepth;
                }
            }
            id rawStencil = isInternalRpd ? descAtIdx(colorArr, kDescAtIdxSel, 9u) : desc.stencilAttachment;
            if (rawStencil && (!isInternalRpd || [rawStencil isKindOfClass:[MTLRenderPassStencilAttachmentDescriptor class]])) {
                MTLRenderPassStencilAttachmentDescriptor *sa =
                    static_cast<MTLRenderPassStencilAttachmentDescriptor *>(rawStencil);
                id<MTLTexture> stex = sa.texture;
                if (stex) {
                    if ([stex isKindOfClass:[NinpiaMTLTexture class]]) {
                        _batch->_stencilTexture = static_cast<NinpiaMTLTexture *>(stex);
                    }
                    _batch->_stencilLevel = sa.level;
                    _batch->_stencilSlice = sa.slice;
                    _batch->_stencilLoadAction = sa.loadAction;
                    _batch->_stencilStoreAction = sa.storeAction;
                    _batch->_clearStencil = sa.clearStencil;
                }
            }
        }
        if (desc && cb && cb->_device &&
            cb->_device->_liveCounterSampleBuffers.load(std::memory_order_acquire) > 0u &&
            [desc respondsToSelector:@selector(sampleBufferAttachments)]) {
            MTLRenderPassSampleBufferAttachmentDescriptorArray *arr = desc.sampleBufferAttachments;
            for (NSUInteger si = 0u; si < 4u; ++si) {
                MTLRenderPassSampleBufferAttachmentDescriptor *att = arr[si];
                if (!att || !att.sampleBuffer ||
                    ![att.sampleBuffer isKindOfClass:[NinpiaMTLCounterSampleBuffer class]]) {
                    continue;
                }
                NinpiaMTLCounterSampleBuffer *csb = static_cast<NinpiaMTLCounterSampleBuffer *>(att.sampleBuffer);
                auto enqueueStart = [&](NSUInteger idx) {
                    if (idx != MTLCounterDontSample && idx < csb->_sampleCount) {
                        NinpiaRenderDrawRec srec{};
                        srec.isCounterSample = YES;
                        srec.counterBuf = csb;
                        srec.counterIndex = idx;
                        srec.counterBarrier = NO;
                        _batch->_draws.push_back(std::move(srec));
                    }
                };
                auto enqueueEnd = [&](NSUInteger idx) {
                    if (idx != MTLCounterDontSample && idx < csb->_sampleCount) {
                        NinpiaPendingEndCounterSample pe{};
                        pe.buf = csb;
                        pe.index = idx;
                        _endCounterSamples.push_back(std::move(pe));
                    }
                };
                enqueueStart(att.startOfVertexSampleIndex);
                if (att.startOfFragmentSampleIndex != att.startOfVertexSampleIndex) {
                    enqueueStart(att.startOfFragmentSampleIndex);
                }
                enqueueEnd(att.endOfVertexSampleIndex);
                if (att.endOfFragmentSampleIndex != att.endOfVertexSampleIndex) {
                    enqueueEnd(att.endOfFragmentSampleIndex);
                }
            }
        }
    }
    return self;
}

- (id<MTLDevice>)device { return _cb ? _cb->_device : nil; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (NSUInteger)tileWidth { return 0u; }
- (NSUInteger)tileHeight { return 0u; }

- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipelineState {
    if ([pipelineState isKindOfClass:[NinpiaMTLRenderPipelineState class]]) {
        _pso = static_cast<NinpiaMTLRenderPipelineState *>(pipelineState);
    } else {
        _pso = nil;
    }
}

- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_BUF_SLOTS || !_encState) return;
    _encState->vsBuilder.setBuffer(buffer, offset, 0u, static_cast<uint32_t>(index));
}

- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_BUF_SLOTS || !_encState) return;
    _encState->vsBuilder.setBufferOffset(offset, static_cast<uint32_t>(index));
}

- (void)setVertexBuffers:(const id<MTLBuffer> __unsafe_unretained *)buffers
                 offsets:(const NSUInteger *)offsets
               withRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_BUF_SLOTS || !_encState) return;
    const NSUInteger maxN = NINPIA_GFX_MAX_BUF_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        _encState->vsBuilder.setBuffer(buffers ? buffers[i] : nil,
                                       offsets ? offsets[i] : 0u,
                                       0u,
                                       static_cast<uint32_t>(range.location + i));
    }
}

- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_BUF_SLOTS || !_encState) return;
    _encState->vsBuilder.setBytes(bytes, length, 0u, static_cast<uint32_t>(index));
}

- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_BUF_SLOTS || !_encState) return;
    _encState->vsBuilder.setBuffer(buffer, offset, stride, static_cast<uint32_t>(index));
}

- (void)setVertexBufferOffset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_BUF_SLOTS || !_encState) return;
    _encState->vsBuilder.setBufferOffsetStride(offset, stride, static_cast<uint32_t>(index));
}

- (void)setVertexBuffers:(const id<MTLBuffer> __unsafe_unretained *)buffers
                 offsets:(const NSUInteger *)offsets
        attributeStrides:(const NSUInteger *)strides
               withRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_BUF_SLOTS || !_encState) return;
    const NSUInteger maxN = NINPIA_GFX_MAX_BUF_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        _encState->vsBuilder.setBuffer(buffers ? buffers[i] : nil,
                                       offsets ? offsets[i] : 0u,
                                       strides ? strides[i] : 0u,
                                       static_cast<uint32_t>(range.location + i));
    }
}

- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_BUF_SLOTS || !_encState) return;
    _encState->vsBuilder.setBytes(bytes, length, stride, static_cast<uint32_t>(index));
}

- (void)setFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_BUF_SLOTS || !_encState) return;
    _encState->fsBuilder.setBuffer(buffer, offset, 0u, static_cast<uint32_t>(index));
}

- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_BUF_SLOTS || !_encState) return;
    _encState->fsBuilder.setBufferOffset(offset, static_cast<uint32_t>(index));
}

- (void)setVertexAccelerationStructure:(nullable id<MTLAccelerationStructure>)accelerationStructure
                         atBufferIndex:(NSUInteger)bufferIndex {
    if (bufferIndex < NINPIA_GFX_MAX_BUF_SLOTS && _encState) {
        ninpia_bind_as_to_builder(_encState->vsBuilder, accelerationStructure, bufferIndex);
    }
}

- (void)setFragmentAccelerationStructure:(nullable id<MTLAccelerationStructure>)accelerationStructure
                           atBufferIndex:(NSUInteger)bufferIndex {
    if (bufferIndex < NINPIA_GFX_MAX_BUF_SLOTS && _encState) {
        ninpia_bind_as_to_builder(_encState->fsBuilder, accelerationStructure, bufferIndex);
    }
}

- (void)setObjectAccelerationStructure:(nullable id<MTLAccelerationStructure>)accelerationStructure
                         atBufferIndex:(NSUInteger)bufferIndex {
    if (bufferIndex < NINPIA_GFX_MAX_BUF_SLOTS && _encState) {
        if (!accelerationStructure && !_encState->objBuilder) return;
        ninpia_bind_as_to_builder([self ninpiaEnsureObjBuilder], accelerationStructure, bufferIndex);
    }
}

- (void)setMeshAccelerationStructure:(nullable id<MTLAccelerationStructure>)accelerationStructure
                       atBufferIndex:(NSUInteger)bufferIndex {
    if (bufferIndex < NINPIA_GFX_MAX_BUF_SLOTS && _encState) {
        if (!accelerationStructure && !_encState->meshBuilder) return;
        ninpia_bind_as_to_builder([self ninpiaEnsureMeshBuilder], accelerationStructure, bufferIndex);
    }
}

- (void)setVertexIntersectionFunctionTable:(nullable id<MTLIntersectionFunctionTable>)intersectionFunctionTable
                             atBufferIndex:(NSUInteger)bufferIndex {
    if (bufferIndex < NINPIA_GFX_MAX_BUF_SLOTS && _encState) {
        ninpia_bind_ift_to_builder(_encState->vsBuilder, intersectionFunctionTable, bufferIndex);
    }
}

- (void)setVertexIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __nullable [__nonnull])intersectionFunctionTables
                            withBufferRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_BUF_SLOTS) return;
    const NSUInteger n = std::min<NSUInteger>(range.length, NINPIA_GFX_MAX_BUF_SLOTS - range.location);
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setVertexIntersectionFunctionTable:(intersectionFunctionTables ? intersectionFunctionTables[i] : nil)
                                   atBufferIndex:(range.location + i)];
    }
}

- (void)setFragmentIntersectionFunctionTable:(nullable id<MTLIntersectionFunctionTable>)intersectionFunctionTable
                               atBufferIndex:(NSUInteger)bufferIndex {
    if (bufferIndex < NINPIA_GFX_MAX_BUF_SLOTS && _encState) {
        ninpia_bind_ift_to_builder(_encState->fsBuilder, intersectionFunctionTable, bufferIndex);
    }
}

- (void)setFragmentIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __nullable [__nonnull])intersectionFunctionTables
                              withBufferRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_BUF_SLOTS) return;
    const NSUInteger n = std::min<NSUInteger>(range.length, NINPIA_GFX_MAX_BUF_SLOTS - range.location);
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setFragmentIntersectionFunctionTable:(intersectionFunctionTables ? intersectionFunctionTables[i] : nil)
                                     atBufferIndex:(range.location + i)];
    }
}

- (void)setObjectIntersectionFunctionTable:(nullable id<MTLIntersectionFunctionTable>)intersectionFunctionTable
                             atBufferIndex:(NSUInteger)bufferIndex {
    if (bufferIndex < NINPIA_GFX_MAX_BUF_SLOTS && _encState) {
        if (!intersectionFunctionTable && !_encState->objBuilder) return;
        ninpia_bind_ift_to_builder([self ninpiaEnsureObjBuilder], intersectionFunctionTable, bufferIndex);
    }
}

- (void)setObjectIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __nullable [__nonnull])intersectionFunctionTables
                            withBufferRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_BUF_SLOTS) return;
    const NSUInteger n = std::min<NSUInteger>(range.length, NINPIA_GFX_MAX_BUF_SLOTS - range.location);
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setObjectIntersectionFunctionTable:(intersectionFunctionTables ? intersectionFunctionTables[i] : nil)
                                   atBufferIndex:(range.location + i)];
    }
}

- (void)setMeshIntersectionFunctionTable:(nullable id<MTLIntersectionFunctionTable>)intersectionFunctionTable
                           atBufferIndex:(NSUInteger)bufferIndex {
    if (bufferIndex < NINPIA_GFX_MAX_BUF_SLOTS && _encState) {
        if (!intersectionFunctionTable && !_encState->meshBuilder) return;
        ninpia_bind_ift_to_builder([self ninpiaEnsureMeshBuilder], intersectionFunctionTable, bufferIndex);
    }
}

- (void)setMeshIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __nullable [__nonnull])intersectionFunctionTables
                          withBufferRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_BUF_SLOTS) return;
    const NSUInteger n = std::min<NSUInteger>(range.length, NINPIA_GFX_MAX_BUF_SLOTS - range.location);
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setMeshIntersectionFunctionTable:(intersectionFunctionTables ? intersectionFunctionTables[i] : nil)
                                 atBufferIndex:(range.location + i)];
    }
}

- (void)setVertexVisibleFunctionTable:(nullable id<MTLVisibleFunctionTable>)functionTable
                        atBufferIndex:(NSUInteger)bufferIndex {
    if (bufferIndex < NINPIA_GFX_MAX_BUF_SLOTS && _encState) {
        ninpia_bind_vft_to_builder(_encState->vsBuilder, functionTable, bufferIndex);
    }
}

- (void)setVertexVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __nullable [__nonnull])functionTables
                       withBufferRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_BUF_SLOTS) return;
    const NSUInteger n = std::min<NSUInteger>(range.length, NINPIA_GFX_MAX_BUF_SLOTS - range.location);
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setVertexVisibleFunctionTable:(functionTables ? functionTables[i] : nil)
                              atBufferIndex:(range.location + i)];
    }
}

- (void)setFragmentVisibleFunctionTable:(nullable id<MTLVisibleFunctionTable>)functionTable
                          atBufferIndex:(NSUInteger)bufferIndex {
    if (bufferIndex < NINPIA_GFX_MAX_BUF_SLOTS && _encState) {
        ninpia_bind_vft_to_builder(_encState->fsBuilder, functionTable, bufferIndex);
    }
}

- (void)setFragmentVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __nullable [__nonnull])functionTables
                         withBufferRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_BUF_SLOTS) return;
    const NSUInteger n = std::min<NSUInteger>(range.length, NINPIA_GFX_MAX_BUF_SLOTS - range.location);
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setFragmentVisibleFunctionTable:(functionTables ? functionTables[i] : nil)
                                atBufferIndex:(range.location + i)];
    }
}

- (void)setObjectVisibleFunctionTable:(nullable id<MTLVisibleFunctionTable>)functionTable
                        atBufferIndex:(NSUInteger)bufferIndex {
    if (bufferIndex < NINPIA_GFX_MAX_BUF_SLOTS && _encState) {
        if (!functionTable && !_encState->objBuilder) return;
        ninpia_bind_vft_to_builder([self ninpiaEnsureObjBuilder], functionTable, bufferIndex);
    }
}

- (void)setObjectVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __nullable [__nonnull])functionTables
                       withBufferRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_BUF_SLOTS) return;
    const NSUInteger n = std::min<NSUInteger>(range.length, NINPIA_GFX_MAX_BUF_SLOTS - range.location);
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setObjectVisibleFunctionTable:(functionTables ? functionTables[i] : nil)
                              atBufferIndex:(range.location + i)];
    }
}

- (void)setMeshVisibleFunctionTable:(nullable id<MTLVisibleFunctionTable>)functionTable
                      atBufferIndex:(NSUInteger)bufferIndex {
    if (bufferIndex < NINPIA_GFX_MAX_BUF_SLOTS && _encState) {
        if (!functionTable && !_encState->meshBuilder) return;
        ninpia_bind_vft_to_builder([self ninpiaEnsureMeshBuilder], functionTable, bufferIndex);
    }
}

- (void)setMeshVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __nullable [__nonnull])functionTables
                     withBufferRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_BUF_SLOTS) return;
    const NSUInteger n = std::min<NSUInteger>(range.length, NINPIA_GFX_MAX_BUF_SLOTS - range.location);
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setMeshVisibleFunctionTable:(functionTables ? functionTables[i] : nil)
                            atBufferIndex:(range.location + i)];
    }
}

- (void)setFragmentBuffers:(const id<MTLBuffer> __unsafe_unretained *)buffers
                   offsets:(const NSUInteger *)offsets
                 withRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_BUF_SLOTS || !_encState) return;
    const NSUInteger maxN = NINPIA_GFX_MAX_BUF_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        _encState->fsBuilder.setBuffer(buffers ? buffers[i] : nil,
                                       offsets ? offsets[i] : 0u,
                                       0u,
                                       static_cast<uint32_t>(range.location + i));
    }
}

- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_BUF_SLOTS || !_encState) return;
    _encState->fsBuilder.setBytes(bytes, length, 0u, static_cast<uint32_t>(index));
}

- (void)setVertexTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_TEX_SLOTS || !_encState) return;
    if (texture && ![texture isKindOfClass:[NinpiaMTLTexture class]] && ninpia_diag_level() >= 1) {
        ninpia_diag_log("render.setVertexTexture(%lu): unexpected class %s",
                     (unsigned long)index, object_getClassName(texture));
    }
    NinpiaMTLTexture *tex = [texture isKindOfClass:[NinpiaMTLTexture class]]
                             ? static_cast<NinpiaMTLTexture *>(texture)
                             : nil;
    _encState->vsBuilder.setTexture(tex, static_cast<uint32_t>(index));
}

- (void)setVertexTextures:(const id<MTLTexture> __unsafe_unretained *)textures
                withRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_TEX_SLOTS) return;
    const NSUInteger maxN = NINPIA_GFX_MAX_TEX_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setVertexTexture:(textures ? textures[i] : nil) atIndex:(range.location + i)];
    }
}

- (void)setFragmentTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_TEX_SLOTS || !_encState) return;
    if (texture && ![texture isKindOfClass:[NinpiaMTLTexture class]] && ninpia_diag_level() >= 1) {
        ninpia_diag_log("render.setFragmentTexture(%lu): unexpected class %s",
                     (unsigned long)index, object_getClassName(texture));
    }
    NinpiaMTLTexture *tex = [texture isKindOfClass:[NinpiaMTLTexture class]]
                             ? static_cast<NinpiaMTLTexture *>(texture)
                             : nil;
    _encState->fsBuilder.setTexture(tex, static_cast<uint32_t>(index));
}

- (void)setFragmentTextures:(const id<MTLTexture> __unsafe_unretained *)textures
                  withRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_TEX_SLOTS) return;
    const NSUInteger maxN = NINPIA_GFX_MAX_TEX_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setFragmentTexture:(textures ? textures[i] : nil) atIndex:(range.location + i)];
    }
}

- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_SAMP_SLOTS || !_encState) return;
    NinpiaMTLSamplerState *s = [sampler isKindOfClass:[NinpiaMTLSamplerState class]]
                                ? static_cast<NinpiaMTLSamplerState *>(sampler)
                                : nil;
    _encState->vsBuilder.setSampler(s, static_cast<uint32_t>(index));
}

- (void)setVertexSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)samplers
                     withRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_SAMP_SLOTS) return;
    const NSUInteger maxN = NINPIA_GFX_MAX_SAMP_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setVertexSamplerState:(samplers ? samplers[i] : nil) atIndex:(range.location + i)];
    }
}

- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_SAMP_SLOTS || !_encState) return;
    NinpiaMTLSamplerState *s = [sampler isKindOfClass:[NinpiaMTLSamplerState class]]
                                ? static_cast<NinpiaMTLSamplerState *>(sampler)
                                : nil;
    _encState->fsBuilder.setSampler(s, static_cast<uint32_t>(index));
}

- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)samplers
                       withRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_SAMP_SLOTS) return;
    const NSUInteger maxN = NINPIA_GFX_MAX_SAMP_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setFragmentSamplerState:(samplers ? samplers[i] : nil) atIndex:(range.location + i)];
    }
}

- (void)setViewport:(MTLViewport)viewport {
    _hasViewport = YES;
    _viewport = viewport;
}

- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count {
    if (viewports && count > 0u) {
        [self setViewport:viewports[0]];
    }
}

- (void)setVertexAmplificationCount:(NSUInteger)count
                       viewMappings:(nullable const MTLVertexAmplificationViewMapping *)viewMappings {
    /* Device reports supportsVertexAmplificationCount:(count == 1); count == 1 is identity. */
    (void)count;
    (void)viewMappings;
}

- (void)setScissorRect:(MTLScissorRect)rect {
    _hasScissor = YES;
    _scissor = rect;
}

- (void)setScissorRects:(const MTLScissorRect *)scissorRects count:(NSUInteger)count {
    if (scissorRects && count > 0u) {
        [self setScissorRect:scissorRects[0]];
    }
}

- (void)setCullMode:(MTLCullMode)cullMode {
    _cullMode = cullMode;
}

- (void)setFrontFacingWinding:(MTLWinding)frontFacingWinding {
    _frontFacingWinding = frontFacingWinding;
}

- (void)setTriangleFillMode:(MTLTriangleFillMode)fillMode {
    _triangleFillMode = fillMode;
}

- (void)setDepthStencilState:(id<MTLDepthStencilState>)depthStencilState {
    _depthStencilState = [depthStencilState isKindOfClass:[NinpiaMTLDepthStencilState class]]
                             ? static_cast<NinpiaMTLDepthStencilState *>(depthStencilState)
                             : nil;
}

- (void)setBlendColorRed:(float)red green:(float)green blue:(float)blue alpha:(float)alpha {
    _hasBlendColor = YES;
    _blendColor[0] = red;
    _blendColor[1] = green;
    _blendColor[2] = blue;
    _blendColor[3] = alpha;
}

- (void)setStencilReferenceValue:(uint32_t)referenceValue {
    _stencilRefFront = referenceValue;
    _stencilRefBack = referenceValue;
}

- (void)setStencilFrontReferenceValue:(uint32_t)frontReferenceValue
                   backReferenceValue:(uint32_t)backReferenceValue {
    _stencilRefFront = frontReferenceValue;
    _stencilRefBack = backReferenceValue;
}

- (void)setColorStoreAction:(MTLStoreAction)storeAction atIndex:(NSUInteger)colorAttachmentIndex {
    if (_ended || !_batch || colorAttachmentIndex >= 8u) return;
    _batch->_storeActions[colorAttachmentIndex] = storeAction;
}

- (void)setColorStoreActionOptions:(MTLStoreActionOptions)storeActionOptions atIndex:(NSUInteger)colorAttachmentIndex {
    (void)storeActionOptions;
    (void)colorAttachmentIndex;
}

- (void)setDepthStoreAction:(MTLStoreAction)storeAction {
    if (_ended || !_batch) return;
    _batch->_depthStoreAction = storeAction;
}

- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)storeActionOptions {
    (void)storeActionOptions;
}

- (void)setStencilStoreAction:(MTLStoreAction)storeAction {
    if (_ended || !_batch) return;
    _batch->_stencilStoreAction = storeAction;
}

- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)storeActionOptions {
    (void)storeActionOptions;
}

- (void)setDepthBias:(float)depthBias slopeScale:(float)slopeScale clamp:(float)clamp {
    _depthBias = depthBias;
    _depthBiasSlopeScale = slopeScale;
    _depthBiasClamp = clamp;
}

- (void)setDepthClipMode:(MTLDepthClipMode)depthClipMode {
    _depthClipMode = depthClipMode;
}

- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset {
    (void)mode;
    (void)offset;
}

- (void)setViewportTransformEnabled:(BOOL)enabled {
    (void)enabled;
}

- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler
                  lodMinClamp:(float)lodMinClamp
                  lodMaxClamp:(float)lodMaxClamp
                      atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_SAMP_SLOTS || !_encState) return;
    NinpiaMTLSamplerState *s = [sampler isKindOfClass:[NinpiaMTLSamplerState class]]
                                ? static_cast<NinpiaMTLSamplerState *>(sampler)
                                : nil;
    _encState->vsBuilder.setSamplerLod(s, lodMinClamp, lodMaxClamp, static_cast<uint32_t>(index));
}

- (void)setVertexSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)samplers
                  lodMinClamps:(const float *)lodMinClamps
                  lodMaxClamps:(const float *)lodMaxClamps
                     withRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_SAMP_SLOTS) return;
    const NSUInteger maxN = NINPIA_GFX_MAX_SAMP_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setVertexSamplerState:(samplers ? samplers[i] : nil)
                        lodMinClamp:(lodMinClamps ? lodMinClamps[i] : 0.0f)
                        lodMaxClamp:(lodMaxClamps ? lodMaxClamps[i] : 15.0f)
                            atIndex:(range.location + i)];
    }
}

- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler
                    lodMinClamp:(float)lodMinClamp
                    lodMaxClamp:(float)lodMaxClamp
                        atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_SAMP_SLOTS || !_encState) return;
    NinpiaMTLSamplerState *s = [sampler isKindOfClass:[NinpiaMTLSamplerState class]]
                                ? static_cast<NinpiaMTLSamplerState *>(sampler)
                                : nil;
    _encState->fsBuilder.setSamplerLod(s, lodMinClamp, lodMaxClamp, static_cast<uint32_t>(index));
}

- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)samplers
                    lodMinClamps:(const float *)lodMinClamps
                    lodMaxClamps:(const float *)lodMaxClamps
                       withRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_SAMP_SLOTS) return;
    const NSUInteger maxN = NINPIA_GFX_MAX_SAMP_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setFragmentSamplerState:(samplers ? samplers[i] : nil)
                          lodMinClamp:(lodMinClamps ? lodMinClamps[i] : 0.0f)
                          lodMaxClamp:(lodMaxClamps ? lodMaxClamps[i] : 15.0f)
                              atIndex:(range.location + i)];
    }
}

- (NinpiaRenderBatch *)ninpiaMakeFenceContinuationBatch {
    NinpiaRenderBatch *cont = [[NinpiaRenderBatch alloc] init];
    cont->_renderTargetArrayLength = _batch->_renderTargetArrayLength;
    cont->_renderTargetWidth = _batch->_renderTargetWidth;
    cont->_renderTargetHeight = _batch->_renderTargetHeight;
    cont->_defaultRasterSampleCount = _batch->_defaultRasterSampleCount;
    cont->_customSamplePosCount = _batch->_customSamplePosCount;
    memcpy(cont->_customSamplePos, _batch->_customSamplePos, sizeof(cont->_customSamplePos));
    for (uint32_t i = 0u; i < 8u; ++i) {
        cont->_colorTextures[i] = _batch->_colorTextures[i];
        cont->_colorLevels[i] = _batch->_colorLevels[i];
        cont->_colorSlices[i] = _batch->_colorSlices[i];
        cont->_loadActions[i] = MTLLoadActionLoad;
        cont->_storeActions[i] = _batch->_storeActions[i];
        cont->_resolveTextures[i] = _batch->_resolveTextures[i];
        cont->_resolveLevels[i] = _batch->_resolveLevels[i];
        cont->_resolveSlices[i] = _batch->_resolveSlices[i];
        /* Preserve stored contents and defer MSAA resolve to the continuation batch. */
        if (_batch->_storeActions[i] == MTLStoreActionUnknown ||
            _batch->_storeActions[i] == MTLStoreActionMultisampleResolve ||
            _batch->_storeActions[i] == MTLStoreActionStoreAndMultisampleResolve) {
            _batch->_storeActions[i] = MTLStoreActionStore;
            _batch->_resolveTextures[i] = nil;
        }
    }
    cont->_depthTexture = _batch->_depthTexture;
    cont->_depthLevel = _batch->_depthLevel;
    cont->_depthSlice = _batch->_depthSlice;
    cont->_depthLoadAction = MTLLoadActionLoad;
    cont->_depthStoreAction = _batch->_depthStoreAction;
    if (_batch->_depthStoreAction == MTLStoreActionUnknown) {
        _batch->_depthStoreAction = MTLStoreActionStore;
    }
    cont->_stencilTexture = _batch->_stencilTexture;
    cont->_stencilLevel = _batch->_stencilLevel;
    cont->_stencilSlice = _batch->_stencilSlice;
    cont->_stencilLoadAction = MTLLoadActionLoad;
    cont->_stencilStoreAction = _batch->_stencilStoreAction;
    if (_batch->_stencilStoreAction == MTLStoreActionUnknown) {
        _batch->_stencilStoreAction = MTLStoreActionStore;
    }
    return cont;
}

- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages {
    (void)stages;
    if (_ended || _isParallelSubEncoder || ![fence isKindOfClass:[NinpiaMTLFence class]]) return;
    /* Preserve current attachments across split batch so subsequent draws keep rendering correctly. */
    NinpiaRenderBatch *cont = [self ninpiaMakeFenceContinuationBatch];
    [_cb ninpiaAppendBatch:_batch];
    _batch = cont;

    NinpiaFenceBatch *fb = [[NinpiaFenceBatch alloc] init];
    fb->_fence = static_cast<NinpiaMTLFence *>(fence);
    [fb->_fence ninpiaEncodeUpdate];
    fb->_isSignal = YES;
    [_cb ninpiaAppendBatch:fb];
}

- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages {
    (void)stages;
    if (_ended || _isParallelSubEncoder || ![fence isKindOfClass:[NinpiaMTLFence class]]) return;
    NinpiaRenderBatch *cont = [self ninpiaMakeFenceContinuationBatch];
    [_cb ninpiaAppendBatch:_batch];
    _batch = cont;

    NinpiaMTLFence *f = static_cast<NinpiaMTLFence *>(fence);
    NinpiaFenceBatch *fb = [[NinpiaFenceBatch alloc] init];
    fb->_fence = f;
    fb->_waitGen = [f ninpiaReserveWaitTarget];
    fb->_isSignal = NO;
    [_cb ninpiaAppendBatch:fb];
}

- (void)ninpiaPopulateDrawCommon:(NinpiaRenderDrawRec &)cmd {
    cmd.pso = _pso;
    cmd.hasBlendColor = _hasBlendColor;
    memcpy(cmd.blendColor, _blendColor, sizeof(_blendColor));
    cmd.depthStencilState = _depthStencilState;
    cmd.stencilRefFront = _stencilRefFront;
    cmd.stencilRefBack = _stencilRefBack;
    cmd.hasViewport = _hasViewport;
    cmd.viewport = _viewport;
    cmd.hasScissor = _hasScissor;
    cmd.scissor = _scissor;
    cmd.cullMode = _cullMode;
    cmd.frontFacingWinding = _frontFacingWinding;
    cmd.triangleFillMode = _triangleFillMode;
    cmd.depthClipMode = _depthClipMode;
    cmd.depthBias = _depthBias;
    cmd.depthBiasSlopeScale = _depthBiasSlopeScale;
    cmd.depthBiasClamp = _depthBiasClamp;
    cmd.tessFactorBuffer = _tessFactorBuffer;
    cmd.tessFactorOffset = _tessFactorOffset;
    cmd.tessFactorInstanceStride = _tessFactorInstanceStride;
    cmd.tessFactorScale = _tessFactorScale;
    cmd.barrierBeforeDraw = _pendingBarrier;
    _pendingBarrier = NO;

    cmd.vsState = _encState ? _encState->vsBuilder.snapshot() : ninpia_empty_stage_snapshot();
    cmd.fsState = _encState ? _encState->fsBuilder.snapshot() : ninpia_empty_stage_snapshot();
    if (cmd.vsState->hasShadowTex || cmd.fsState->hasShadowTex) {
        _batch->_hasShadowTex = YES;
    }
    if (cmd.fsState->hasIOSurfTex) {
        _batch->_hasIOSurfTex = YES;
    }
    if (cmd.isMeshDraw) {
        cmd.objState = (_encState && _encState->objBuilder)
                           ? _encState->objBuilder->snapshot()
                           : ninpia_empty_stage_snapshot();
        cmd.meshState = (_encState && _encState->meshBuilder)
                            ? _encState->meshBuilder->snapshot()
                            : ninpia_empty_stage_snapshot();
        if (cmd.objState->hasShadowTex || cmd.meshState->hasShadowTex) {
            _batch->_hasShadowTex = YES;
        }
    }
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount {
    [self drawPrimitives:primitiveType
             vertexStart:vertexStart
             vertexCount:vertexCount
           instanceCount:1u
            baseInstance:0u];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount
         instanceCount:(NSUInteger)instanceCount {
    [self drawPrimitives:primitiveType
             vertexStart:vertexStart
             vertexCount:vertexCount
           instanceCount:instanceCount
            baseInstance:0u];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount
         instanceCount:(NSUInteger)instanceCount
          baseInstance:(NSUInteger)baseInstance {
    if (_ended) return;
    if (!_pso) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("render drawPrimitives dropped: nil PSO (prim=%lu vtx=%lu inst=%lu)",
                         (unsigned long)primitiveType, (unsigned long)vertexCount,
                         (unsigned long)instanceCount);
        }
        return;
    }
    NinpiaRenderDrawRec &cmd = _batch->_draws.emplace_back(NinpiaFastDrawTag{});
    cmd.primType = primitiveType;
    cmd.vertexStart = vertexStart;
    cmd.vertexCount = vertexCount;
    cmd.instanceCount = instanceCount;
    cmd.baseInstance = baseInstance;
    [self ninpiaPopulateDrawCommon:cmd];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset {
    [self drawIndexedPrimitives:primitiveType
                     indexCount:indexCount
                      indexType:indexType
                    indexBuffer:indexBuffer
              indexBufferOffset:indexBufferOffset
                  instanceCount:1u
                     baseVertex:0
                   baseInstance:0u];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
                instanceCount:(NSUInteger)instanceCount {
    [self drawIndexedPrimitives:primitiveType
                     indexCount:indexCount
                      indexType:indexType
                    indexBuffer:indexBuffer
              indexBufferOffset:indexBufferOffset
                  instanceCount:instanceCount
                     baseVertex:0
                   baseInstance:0u];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
                instanceCount:(NSUInteger)instanceCount
                   baseVertex:(NSInteger)baseVertex
                 baseInstance:(NSUInteger)baseInstance {
    if (_ended) return;
    if (!_pso) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("render drawIndexedPrimitives dropped: nil PSO (prim=%lu idx=%lu inst=%lu)",
                         (unsigned long)primitiveType, (unsigned long)indexCount,
                         (unsigned long)instanceCount);
        }
        return;
    }
    NinpiaRenderDrawRec &cmd = _batch->_draws.emplace_back(NinpiaFastDrawTag{});
    cmd.isIndexed = YES;
    cmd.primType = primitiveType;
    cmd.indexType = indexType;
    cmd.indexBuffer = [indexBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                          ? static_cast<NinpiaMTLBuffer *>(indexBuffer)
                          : nil;
    cmd.indexBufferOffset = indexBufferOffset;
    cmd.indexCount = indexCount;
    cmd.instanceCount = instanceCount;
    cmd.baseVertex = baseVertex;
    cmd.baseInstance = baseInstance;
    [self ninpiaPopulateDrawCommon:cmd];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
        indirectBuffer:(id<MTLBuffer>)indirectBuffer
  indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (_ended) return;
    if (!_pso) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("render drawPrimitives indirect dropped: nil PSO (prim=%lu off=%lu)",
                         (unsigned long)primitiveType, (unsigned long)indirectBufferOffset);
        }
        return;
    }
    NinpiaRenderDrawRec cmd{};
    cmd.isIndirect = YES;
    cmd.primType = primitiveType;
    cmd.indirectBuffer = [indirectBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                             ? static_cast<NinpiaMTLBuffer *>(indirectBuffer)
                             : nil;
    cmd.indirectOffset = indirectBufferOffset;
    [self ninpiaPopulateDrawCommon:cmd];
    _batch->_draws.push_back(std::move(cmd));
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
               indirectBuffer:(id<MTLBuffer>)indirectBuffer
         indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (_ended) return;
    if (!_pso) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("render drawIndexedPrimitives indirect dropped: nil PSO (prim=%lu off=%lu)",
                         (unsigned long)primitiveType, (unsigned long)indirectBufferOffset);
        }
        return;
    }
    NinpiaRenderDrawRec cmd{};
    cmd.isIndexed = YES;
    cmd.isIndirect = YES;
    cmd.primType = primitiveType;
    cmd.indexType = indexType;
    cmd.indexBuffer = [indexBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                          ? static_cast<NinpiaMTLBuffer *>(indexBuffer)
                          : nil;
    cmd.indexBufferOffset = indexBufferOffset;
    cmd.indirectBuffer = [indirectBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                             ? static_cast<NinpiaMTLBuffer *>(indirectBuffer)
                             : nil;
    cmd.indirectOffset = indirectBufferOffset;
    [self ninpiaPopulateDrawCommon:cmd];
    _batch->_draws.push_back(std::move(cmd));
}

- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages {
    (void)stages;
    if (!resource || !_batch) return;
    if (!_batch->_usedResources) {
        _batch->_usedResources = [NSMutableArray array];
    }
    [_batch->_usedResources addObject:resource];
    if ((usage & MTLResourceUsageWrite) != 0u && [resource isKindOfClass:[NinpiaMTLTexture class]]) {
        NinpiaMTLTexture *t = static_cast<NinpiaMTLTexture *>(resource);
        if (t->_iosurfaceShadow || t->_bufferShadow) {
            if (!_batch->_usedWriteShadowTextures) {
                _batch->_usedWriteShadowTextures = [NSMutableArray array];
            }
            [_batch->_usedWriteShadowTextures addObject:t];
        }
    }
}
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage {
    [self useResource:resource usage:usage stages:(MTLRenderStageVertex | MTLRenderStageFragment)];
}
- (void)useResources:(const id<MTLResource> __unsafe_unretained *)resources
               count:(NSUInteger)count
               usage:(MTLResourceUsage)usage
              stages:(MTLRenderStages)stages {
    if (!resources) return;
    for (NSUInteger i = 0u; i < count; ++i) {
        [self useResource:resources[i] usage:usage stages:stages];
    }
}
- (void)useResources:(const id<MTLResource> __unsafe_unretained *)resources
               count:(NSUInteger)count
               usage:(MTLResourceUsage)usage {
    [self useResources:resources count:count usage:usage stages:(MTLRenderStageVertex | MTLRenderStageFragment)];
}
- (void)useHeap:(id<MTLHeap>)heap stages:(MTLRenderStages)stages {
    (void)stages;
    if (heap && _batch) {
        if (!_batch->_usedResources) {
            _batch->_usedResources = [NSMutableArray array];
        }
        [_batch->_usedResources addObject:heap];
    }
}
- (void)useHeap:(id<MTLHeap>)heap {
    [self useHeap:heap stages:(MTLRenderStageVertex | MTLRenderStageFragment)];
}
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained *)heaps count:(NSUInteger)count stages:(MTLRenderStages)stages {
    if (!heaps) return;
    for (NSUInteger i = 0u; i < count; ++i) {
        [self useHeap:heaps[i] stages:stages];
    }
}
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained *)heaps count:(NSUInteger)count {
    [self useHeaps:heaps count:count stages:(MTLRenderStageVertex | MTLRenderStageFragment)];
}
- (void)useResidencySet:(id<MTLResidencySet>)residencySet {
    if (!_ended && _cb && residencySet) [_cb useResidencySet:residencySet];
}
- (void)useResidencySets:(const id<MTLResidencySet> __unsafe_unretained *)residencySets count:(NSUInteger)count {
    if (!_ended && _cb && residencySets && count > 0u) [_cb useResidencySets:residencySets count:count];
}
- (void)setFragmentTexture:(id<MTLTexture>)texture
            atTextureIndex:(NSUInteger)textureIndex
              samplerState:(id<MTLSamplerState>)sampler
            atSamplerIndex:(NSUInteger)samplerIndex {
    [self setFragmentTexture:texture atIndex:textureIndex];
    [self setFragmentSamplerState:sampler atIndex:samplerIndex];
}
- (void)setDepthClipModeSPI:(NSUInteger)mode {
    [self setDepthClipMode:static_cast<MTLDepthClipMode>(mode)];
}
- (BOOL)isMemorylessRender { return NO; }
- (void)setLineWidth:(float)width { (void)width; }
- (void)addSplitHandler:(void (^)(id<MTLRenderCommandEncoder>))handler { (void)handler; }
- (void)setTessellationFactorBuffer:(id<MTLBuffer>)buffer
                               offset:(NSUInteger)offset
                       instanceStride:(NSUInteger)instanceStride {
    if (_ended) return;
    _tessFactorBuffer = [buffer isKindOfClass:[NinpiaMTLBuffer class]]
                            ? static_cast<NinpiaMTLBuffer *>(buffer)
                            : nil;
    _tessFactorOffset = offset;
    _tessFactorInstanceStride = instanceStride;
}

- (void)setTessellationFactorScale:(float)scale {
    if (!_ended) _tessFactorScale = scale;
}

- (void)drawPatches:(NSUInteger)numberOfPatchControlPoints
         patchStart:(NSUInteger)patchStart
         patchCount:(NSUInteger)patchCount
   patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer
patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
      instanceCount:(NSUInteger)instanceCount
       baseInstance:(NSUInteger)baseInstance {
    if (_ended || !_pso) return;
    NinpiaRenderDrawRec cmd{};
    cmd.isPatchDraw = YES;
    cmd.primType = MTLPrimitiveTypeTriangle;
    cmd.patchControlPointCount = numberOfPatchControlPoints;
    cmd.patchStart = patchStart;
    cmd.patchCount = patchCount;
    cmd.patchIndexBuffer = [patchIndexBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                               ? static_cast<NinpiaMTLBuffer *>(patchIndexBuffer)
                               : nil;
    cmd.patchIndexBufferOffset = patchIndexBufferOffset;
    cmd.instanceCount = instanceCount;
    cmd.baseInstance = baseInstance;
    [self ninpiaPopulateDrawCommon:cmd];
    _batch->_hasPatchDraw = YES;
    _batch->_draws.push_back(std::move(cmd));
}

- (void)drawPatches:(NSUInteger)numberOfPatchControlPoints
   patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer
patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
     indirectBuffer:(id<MTLBuffer>)indirectBuffer
indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (_ended || !_pso) return;
    NinpiaRenderDrawRec cmd{};
    cmd.isPatchDraw = YES;
    cmd.isIndirect = YES;
    cmd.primType = MTLPrimitiveTypeTriangle;
    cmd.patchControlPointCount = numberOfPatchControlPoints;
    cmd.patchIndexBuffer = [patchIndexBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                               ? static_cast<NinpiaMTLBuffer *>(patchIndexBuffer)
                               : nil;
    cmd.patchIndexBufferOffset = patchIndexBufferOffset;
    cmd.indirectBuffer = [indirectBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                             ? static_cast<NinpiaMTLBuffer *>(indirectBuffer)
                             : nil;
    cmd.indirectOffset = indirectBufferOffset;
    [self ninpiaPopulateDrawCommon:cmd];
    _batch->_hasPatchDraw = YES;
    _batch->_draws.push_back(std::move(cmd));
}

- (void)drawIndexedPatches:(NSUInteger)numberOfPatchControlPoints
                patchStart:(NSUInteger)patchStart
                patchCount:(NSUInteger)patchCount
          patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer
    patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
   controlPointIndexBuffer:(id<MTLBuffer>)controlPointIndexBuffer
controlPointIndexBufferOffset:(NSUInteger)controlPointIndexBufferOffset
             instanceCount:(NSUInteger)instanceCount
              baseInstance:(NSUInteger)baseInstance {
    if (_ended || !_pso) return;
    NinpiaRenderDrawRec cmd{};
    cmd.isPatchDraw = YES;
    cmd.isIndexed = YES;
    cmd.primType = MTLPrimitiveTypeTriangle;
    cmd.patchControlPointCount = numberOfPatchControlPoints;
    cmd.patchStart = patchStart;
    cmd.patchCount = patchCount;
    cmd.patchIndexBuffer = [patchIndexBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                               ? static_cast<NinpiaMTLBuffer *>(patchIndexBuffer)
                               : nil;
    cmd.patchIndexBufferOffset = patchIndexBufferOffset;
    cmd.indexBuffer = [controlPointIndexBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                          ? static_cast<NinpiaMTLBuffer *>(controlPointIndexBuffer)
                          : nil;
    cmd.indexBufferOffset = controlPointIndexBufferOffset;
    cmd.instanceCount = instanceCount;
    cmd.baseInstance = baseInstance;
    [self ninpiaPopulateDrawCommon:cmd];
    _batch->_hasPatchDraw = YES;
    _batch->_draws.push_back(std::move(cmd));
}

- (void)drawIndexedPatches:(NSUInteger)numberOfPatchControlPoints
          patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer
    patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
   controlPointIndexBuffer:(id<MTLBuffer>)controlPointIndexBuffer
controlPointIndexBufferOffset:(NSUInteger)controlPointIndexBufferOffset
            indirectBuffer:(id<MTLBuffer>)indirectBuffer
      indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (_ended || !_pso) return;
    NinpiaRenderDrawRec cmd{};
    cmd.isPatchDraw = YES;
    cmd.isIndexed = YES;
    cmd.isIndirect = YES;
    cmd.primType = MTLPrimitiveTypeTriangle;
    cmd.patchControlPointCount = numberOfPatchControlPoints;
    cmd.patchIndexBuffer = [patchIndexBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                               ? static_cast<NinpiaMTLBuffer *>(patchIndexBuffer)
                               : nil;
    cmd.patchIndexBufferOffset = patchIndexBufferOffset;
    cmd.indexBuffer = [controlPointIndexBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                          ? static_cast<NinpiaMTLBuffer *>(controlPointIndexBuffer)
                          : nil;
    cmd.indexBufferOffset = controlPointIndexBufferOffset;
    cmd.indirectBuffer = [indirectBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                             ? static_cast<NinpiaMTLBuffer *>(indirectBuffer)
                             : nil;
    cmd.indirectOffset = indirectBufferOffset;
    [self ninpiaPopulateDrawCommon:cmd];
    _batch->_hasPatchDraw = YES;
    _batch->_draws.push_back(std::move(cmd));
}

- (void)setObjectBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_BUF_SLOTS || !_encState) return;
    if (!buffer && !_encState->objBuilder) return;
    [self ninpiaEnsureObjBuilder].setBuffer(buffer, offset, 0u, static_cast<uint32_t>(index));
}

- (void)setObjectBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_BUF_SLOTS || !_encState || !_encState->objBuilder) return;
    _encState->objBuilder->setBufferOffset(offset, static_cast<uint32_t>(index));
}

- (void)setObjectBuffers:(const id<MTLBuffer> __unsafe_unretained *)buffers
                 offsets:(const NSUInteger *)offsets
               withRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_BUF_SLOTS) return;
    const NSUInteger maxN = NINPIA_GFX_MAX_BUF_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setObjectBuffer:(buffers ? buffers[i] : nil)
                       offset:(offsets ? offsets[i] : 0u)
                      atIndex:(range.location + i)];
    }
}

- (void)setObjectBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_BUF_SLOTS || !_encState) return;
    if (!bytes && length > 0u) {
        if (_encState->objBuilder) _encState->objBuilder->clearBuf(static_cast<uint32_t>(index));
        return;
    }
    [self ninpiaEnsureObjBuilder].setBytes(bytes, length, 0u, static_cast<uint32_t>(index));
}

- (void)setObjectTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_TEX_SLOTS || !_encState) return;
    NinpiaMTLTexture *tex = [texture isKindOfClass:[NinpiaMTLTexture class]]
                             ? static_cast<NinpiaMTLTexture *>(texture)
                             : nil;
    if (!tex && !_encState->objBuilder) return;
    [self ninpiaEnsureObjBuilder].setTexture(tex, static_cast<uint32_t>(index));
}

- (void)setObjectTextures:(const id<MTLTexture> __unsafe_unretained *)textures
                withRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_TEX_SLOTS) return;
    const NSUInteger maxN = NINPIA_GFX_MAX_TEX_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setObjectTexture:(textures ? textures[i] : nil) atIndex:(range.location + i)];
    }
}

- (void)setObjectSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_SAMP_SLOTS || !_encState) return;
    NinpiaMTLSamplerState *s = [sampler isKindOfClass:[NinpiaMTLSamplerState class]]
                                ? static_cast<NinpiaMTLSamplerState *>(sampler)
                                : nil;
    if (!s && !_encState->objBuilder) return;
    [self ninpiaEnsureObjBuilder].setSampler(s, static_cast<uint32_t>(index));
}

- (void)setObjectSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)samplers
                     withRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_SAMP_SLOTS) return;
    const NSUInteger maxN = NINPIA_GFX_MAX_SAMP_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setObjectSamplerState:(samplers ? samplers[i] : nil) atIndex:(range.location + i)];
    }
}

- (void)setObjectSamplerState:(id<MTLSamplerState>)sampler
                  lodMinClamp:(float)lodMinClamp
                  lodMaxClamp:(float)lodMaxClamp
                      atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_SAMP_SLOTS || !_encState) return;
    NinpiaMTLSamplerState *s = [sampler isKindOfClass:[NinpiaMTLSamplerState class]]
                                ? static_cast<NinpiaMTLSamplerState *>(sampler)
                                : nil;
    [self ninpiaEnsureObjBuilder].setSamplerLod(s, lodMinClamp, lodMaxClamp, static_cast<uint32_t>(index));
}

- (void)setObjectSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)samplers
                  lodMinClamps:(const float *)lodMinClamps
                  lodMaxClamps:(const float *)lodMaxClamps
                     withRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_SAMP_SLOTS) return;
    const NSUInteger maxN = NINPIA_GFX_MAX_SAMP_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setObjectSamplerState:(samplers ? samplers[i] : nil)
                        lodMinClamp:(lodMinClamps ? lodMinClamps[i] : 0.0f)
                        lodMaxClamp:(lodMaxClamps ? lodMaxClamps[i] : 15.0f)
                            atIndex:(range.location + i)];
    }
}

- (void)setObjectThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_BUF_SLOTS || !_encState) return;
    if (length == 0u && !_encState->objBuilder) return;
    [self ninpiaEnsureObjBuilder].setTgMem(length, static_cast<uint32_t>(index));
}

- (void)setMeshBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_BUF_SLOTS || !_encState) return;
    if (!buffer && !_encState->meshBuilder) return;
    [self ninpiaEnsureMeshBuilder].setBuffer(buffer, offset, 0u, static_cast<uint32_t>(index));
}

- (void)setMeshBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_BUF_SLOTS || !_encState || !_encState->meshBuilder) return;
    _encState->meshBuilder->setBufferOffset(offset, static_cast<uint32_t>(index));
}

- (void)setMeshBuffers:(const id<MTLBuffer> __unsafe_unretained *)buffers
               offsets:(const NSUInteger *)offsets
             withRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_BUF_SLOTS) return;
    const NSUInteger maxN = NINPIA_GFX_MAX_BUF_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setMeshBuffer:(buffers ? buffers[i] : nil)
                     offset:(offsets ? offsets[i] : 0u)
                    atIndex:(range.location + i)];
    }
}

- (void)setMeshBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_BUF_SLOTS || !_encState) return;
    if (!bytes && length > 0u) {
        if (_encState->meshBuilder) _encState->meshBuilder->clearBuf(static_cast<uint32_t>(index));
        return;
    }
    [self ninpiaEnsureMeshBuilder].setBytes(bytes, length, 0u, static_cast<uint32_t>(index));
}

- (void)setMeshTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_TEX_SLOTS || !_encState) return;
    NinpiaMTLTexture *tex = [texture isKindOfClass:[NinpiaMTLTexture class]]
                             ? static_cast<NinpiaMTLTexture *>(texture)
                             : nil;
    if (!tex && !_encState->meshBuilder) return;
    [self ninpiaEnsureMeshBuilder].setTexture(tex, static_cast<uint32_t>(index));
}

- (void)setMeshTextures:(const id<MTLTexture> __unsafe_unretained *)textures
              withRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_TEX_SLOTS) return;
    const NSUInteger maxN = NINPIA_GFX_MAX_TEX_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setMeshTexture:(textures ? textures[i] : nil) atIndex:(range.location + i)];
    }
}

- (void)setMeshSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_SAMP_SLOTS || !_encState) return;
    NinpiaMTLSamplerState *s = [sampler isKindOfClass:[NinpiaMTLSamplerState class]]
                                ? static_cast<NinpiaMTLSamplerState *>(sampler)
                                : nil;
    if (!s && !_encState->meshBuilder) return;
    [self ninpiaEnsureMeshBuilder].setSampler(s, static_cast<uint32_t>(index));
}

- (void)setMeshSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)samplers
                   withRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_SAMP_SLOTS) return;
    const NSUInteger maxN = NINPIA_GFX_MAX_SAMP_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setMeshSamplerState:(samplers ? samplers[i] : nil) atIndex:(range.location + i)];
    }
}

- (void)setMeshSamplerState:(id<MTLSamplerState>)sampler
                lodMinClamp:(float)lodMinClamp
                lodMaxClamp:(float)lodMaxClamp
                    atIndex:(NSUInteger)index {
    if (index >= NINPIA_GFX_MAX_SAMP_SLOTS) return;
    NinpiaMTLSamplerState *s = [sampler isKindOfClass:[NinpiaMTLSamplerState class]]
                                ? static_cast<NinpiaMTLSamplerState *>(sampler)
                                : nil;
    [self ninpiaEnsureMeshBuilder].setSamplerLod(s, lodMinClamp, lodMaxClamp, static_cast<uint32_t>(index));
}

- (void)setMeshSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)samplers
                lodMinClamps:(const float *)lodMinClamps
                lodMaxClamps:(const float *)lodMaxClamps
                   withRange:(NSRange)range {
    if (range.location >= NINPIA_GFX_MAX_SAMP_SLOTS) return;
    const NSUInteger maxN = NINPIA_GFX_MAX_SAMP_SLOTS - range.location;
    const NSUInteger n = (range.length < maxN) ? range.length : maxN;
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setMeshSamplerState:(samplers ? samplers[i] : nil)
                      lodMinClamp:(lodMinClamps ? lodMinClamps[i] : 0.0f)
                      lodMaxClamp:(lodMaxClamps ? lodMaxClamps[i] : 15.0f)
                          atIndex:(range.location + i)];
    }
}

- (void)drawMeshThreadgroups:(MTLSize)threadgroupsPerGrid
 threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
   threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup {
    if (_ended || !_pso) return;
    NinpiaRenderDrawRec cmd{};
    cmd.isMeshDraw = YES;
    cmd.meshGridDim = threadgroupsPerGrid;
    cmd.threadsPerObjTG = threadsPerObjectThreadgroup;
    cmd.threadsPerMeshTG = threadsPerMeshThreadgroup;
    [self ninpiaPopulateDrawCommon:cmd];
    _batch->_hasMeshDraw = YES;
    _batch->_draws.push_back(std::move(cmd));
}

- (void)drawMeshThreads:(MTLSize)threadsPerGrid
threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup {
    if (_ended || !_pso) return;
    NinpiaRenderDrawRec cmd{};
    cmd.isMeshDraw = YES;
    cmd.isMeshThreads = YES;
    cmd.meshGridDim = threadsPerGrid;
    cmd.threadsPerObjTG = threadsPerObjectThreadgroup;
    cmd.threadsPerMeshTG = threadsPerMeshThreadgroup;
    [self ninpiaPopulateDrawCommon:cmd];
    _batch->_hasMeshDraw = YES;
    _batch->_draws.push_back(std::move(cmd));
}

- (void)drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer
                          indirectBufferOffset:(NSUInteger)indirectBufferOffset
                   threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
                     threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup {
    if (_ended || !_pso) return;
    NinpiaRenderDrawRec cmd{};
    cmd.isMeshDraw = YES;
    cmd.isIndirect = YES;
    cmd.indirectBuffer = [indirectBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                             ? static_cast<NinpiaMTLBuffer *>(indirectBuffer)
                             : nil;
    cmd.indirectOffset = indirectBufferOffset;
    cmd.threadsPerObjTG = threadsPerObjectThreadgroup;
    cmd.threadsPerMeshTG = threadsPerMeshThreadgroup;
    [self ninpiaPopulateDrawCommon:cmd];
    _batch->_hasMeshDraw = YES;
    _batch->_draws.push_back(std::move(cmd));
}

- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer
                      withRange:(NSRange)executionRange {
    if (_ended || ![indirectCommandBuffer isKindOfClass:[NinpiaMTLIndirectCommandBuffer class]]) return;
    NinpiaRenderDrawRec cmd{};
    cmd.isIcbExec = YES;
    cmd.icb = static_cast<NinpiaMTLIndirectCommandBuffer *>(indirectCommandBuffer);
    cmd.icbRange = executionRange;
    [self ninpiaPopulateDrawCommon:cmd];
    _batch->_hasIcbExec = YES;
    _batch->_draws.push_back(std::move(cmd));
}

- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer
                 indirectBuffer:(id<MTLBuffer>)indirectRangeBuffer
           indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (_ended || ![indirectCommandBuffer isKindOfClass:[NinpiaMTLIndirectCommandBuffer class]]) return;
    NinpiaRenderDrawRec cmd{};
    cmd.isIcbExec = YES;
    cmd.icb = static_cast<NinpiaMTLIndirectCommandBuffer *>(indirectCommandBuffer);
    cmd.icbRangeBuf = [indirectRangeBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                          ? static_cast<NinpiaMTLBuffer *>(indirectRangeBuffer)
                          : nil;
    cmd.icbRangeOff = indirectBufferOffset;
    [self ninpiaPopulateDrawCommon:cmd];
    _batch->_hasIcbExec = YES;
    _batch->_draws.push_back(std::move(cmd));
}

- (void)textureBarrier {
    if (!_ended) _pendingBarrier = YES;
}
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
    (void)scope; (void)after; (void)before;
    if (!_ended) _pendingBarrier = YES;
}
- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained *)resources count:(NSUInteger)count afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
    (void)resources; (void)count; (void)after; (void)before;
    if (!_ended) _pendingBarrier = YES;
}
- (unsigned long long)globalTraceObjectID {
    return static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(self));
}

- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier {
    if (_ended || ![sampleBuffer isKindOfClass:[NinpiaMTLCounterSampleBuffer class]]) return;
    NinpiaMTLCounterSampleBuffer *csb = static_cast<NinpiaMTLCounterSampleBuffer *>(sampleBuffer);
    if (sampleIndex >= csb->_sampleCount) return;
    NinpiaRenderDrawRec cmd{};
    cmd.isCounterSample = YES;
    cmd.counterBuf = csb;
    cmd.counterIndex = sampleIndex;
    cmd.counterBarrier = barrier;
    _batch->_draws.push_back(std::move(cmd));
}

- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }

- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    if (!_isParallelSubEncoder) {
        for (const NinpiaPendingEndCounterSample &pe : _endCounterSamples) {
            NinpiaRenderDrawRec cmd{};
            cmd.isCounterSample = YES;
            cmd.counterBuf = pe.buf;
            cmd.counterIndex = pe.index;
            cmd.counterBarrier = YES;
            _batch->_draws.push_back(std::move(cmd));
        }
        _endCounterSamples.clear();
        [_cb ninpiaAppendBatch:_batch];
        _batch = nil;
    }
    [self ninpiaReleaseEncoderState];
}

@end

/* --------------------------------------------------------------------------
 * NinpiaMTLParallelRenderCommandEncoder
 * -------------------------------------------------------------------------- */
@implementation NinpiaMTLParallelRenderCommandEncoder {
    NinpiaMTLCommandBuffer *_cb;
    MTLRenderPassDescriptor *_desc;
    NinpiaRenderBatch *_masterBatch;
    NSMutableArray<NinpiaMTLRenderCommandEncoder *> *_subEncoders;
    NSString *_label;
    os_unfair_lock _lock;
    BOOL _ended;
}

- (instancetype)initWithCommandBuffer:(NinpiaMTLCommandBuffer *)cb
                           descriptor:(MTLRenderPassDescriptor *)desc {
    self = [super init];
    if (self) {
        _lock = OS_UNFAIR_LOCK_INIT;
        _cb = cb;
        _desc = desc ? [desc copy] : nil;
        _subEncoders = [NSMutableArray array];
        /* Build master batch preserving pass-level load/store/clear/resolve AND counter samples. */
        NinpiaMTLRenderCommandEncoder *tmp =
            [[NinpiaMTLRenderCommandEncoder alloc] initWithCommandBuffer:cb
                                                           descriptor:_desc
                                                 isParallelSubEncoder:NO];
        _masterBatch = tmp ? [tmp ninpiaTakeRenderBatch] : [[NinpiaRenderBatch alloc] init];
    }
    return self;
}

- (id<MTLDevice>)device { return _cb ? _cb->_device : nil; }
- (NSString *)label {
    os_unfair_lock_lock(&_lock);
    NSString *lbl = _label;
    os_unfair_lock_unlock(&_lock);
    return lbl;
}
- (void)setLabel:(NSString *)label {
    NSString *cp = [label copy];
    os_unfair_lock_lock(&_lock);
    _label = cp;
    os_unfair_lock_unlock(&_lock);
}

- (id<MTLRenderCommandEncoder>)renderCommandEncoder {
    os_unfair_lock_lock(&_lock);
    if (_ended) {
        os_unfair_lock_unlock(&_lock);
        return nil;
    }
    NinpiaMTLCommandBuffer *cb = _cb;
    MTLRenderPassDescriptor *desc = _desc;
    os_unfair_lock_unlock(&_lock);

    NinpiaMTLRenderCommandEncoder *sub =
        [[NinpiaMTLRenderCommandEncoder alloc] initWithCommandBuffer:cb
                                                       descriptor:desc
                                             isParallelSubEncoder:YES];
    if (!sub) return nil;
    os_unfair_lock_lock(&_lock);
    if (_ended) {
        os_unfair_lock_unlock(&_lock);
        return nil;
    }
    [_subEncoders addObject:sub];
    os_unfair_lock_unlock(&_lock);
    return sub;
}

- (void)setColorStoreAction:(MTLStoreAction)storeAction atIndex:(NSUInteger)colorAttachmentIndex {
    os_unfair_lock_lock(&_lock);
    if (!_ended && _masterBatch && colorAttachmentIndex < 8u) {
        _masterBatch->_storeActions[colorAttachmentIndex] = storeAction;
    }
    os_unfair_lock_unlock(&_lock);
}

- (void)setColorStoreActionOptions:(MTLStoreActionOptions)storeActionOptions atIndex:(NSUInteger)colorAttachmentIndex {
    (void)storeActionOptions; (void)colorAttachmentIndex;
}

- (void)setDepthStoreAction:(MTLStoreAction)storeAction {
    os_unfair_lock_lock(&_lock);
    if (!_ended && _masterBatch) {
        _masterBatch->_depthStoreAction = storeAction;
    }
    os_unfair_lock_unlock(&_lock);
}

- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)storeActionOptions {
    (void)storeActionOptions;
}

- (void)setStencilStoreAction:(MTLStoreAction)storeAction {
    os_unfair_lock_lock(&_lock);
    if (!_ended && _masterBatch) {
        _masterBatch->_stencilStoreAction = storeAction;
    }
    os_unfair_lock_unlock(&_lock);
}

- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)storeActionOptions {
    (void)storeActionOptions;
}

- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }

- (void)endEncoding {
    NinpiaRenderBatch *batchToAppend = nil;
    NSMutableArray *recycledSubs = nil;
    os_unfair_lock_lock(&_lock);
    if (_ended) {
        os_unfair_lock_unlock(&_lock);
        return;
    }
    _ended = YES;
    recycledSubs = [NSMutableArray arrayWithCapacity:_subEncoders.count];
    for (NinpiaMTLRenderCommandEncoder *sub in _subEncoders) {
        [sub ninpiaMergeIntoMasterBatch:_masterBatch];
        NinpiaRenderBatch *sb = [sub ninpiaTakeRenderBatch];
        if (sb) {
            [recycledSubs addObject:sb];
        }
    }
    [_subEncoders removeAllObjects];
    batchToAppend = _masterBatch;
    _masterBatch = nil;
    os_unfair_lock_unlock(&_lock);
    if (recycledSubs.count > 0u && _cb && _cb->_queue) {
        [_cb->_queue ninpiaRecycleRenderBatches:recycledSubs];
    }
    if (batchToAppend) {
        [_cb ninpiaAppendBatch:batchToAppend];
    }
}

@end

/* --------------------------------------------------------------------------
 * NinpiaMTLBlitCommandEncoder
 * -------------------------------------------------------------------------- */
@implementation NinpiaMTLBlitCommandEncoder {
    NinpiaMTLCommandBuffer *_cb;
    NinpiaBlitBatch *_batch;
    NSString *_label;
    std::vector<NinpiaPendingEndCounterSample> _endCounterSamples;
    BOOL _ended;
}

- (instancetype)initWithCommandBuffer:(NinpiaMTLCommandBuffer *)cb {
    self = [super init];
    if (self) {
        _cb = cb;
        _batch = (cb && cb->_queue)
                     ? static_cast<NinpiaBlitBatch *>([cb->_queue ninpiaBorrowBlitBatch])
                     : [[NinpiaBlitBatch alloc] init];
    }
    return self;
}

- (instancetype)initWithCommandBuffer:(NinpiaMTLCommandBuffer *)cb
                           descriptor:(MTLBlitPassDescriptor *)desc {
    self = [self initWithCommandBuffer:cb];
    if (self && desc && cb && cb->_device &&
        cb->_device->_liveCounterSampleBuffers.load(std::memory_order_acquire) > 0u &&
        [desc respondsToSelector:@selector(sampleBufferAttachments)]) {
        MTLBlitPassSampleBufferAttachmentDescriptorArray *arr = desc.sampleBufferAttachments;
        for (NSUInteger si = 0u; si < 4u; ++si) {
            MTLBlitPassSampleBufferAttachmentDescriptor *att = arr[si];
            if (!att || !att.sampleBuffer ||
                ![att.sampleBuffer isKindOfClass:[NinpiaMTLCounterSampleBuffer class]]) {
                continue;
            }
            NinpiaMTLCounterSampleBuffer *csb = static_cast<NinpiaMTLCounterSampleBuffer *>(att.sampleBuffer);
            if (att.startOfEncoderSampleIndex != MTLCounterDontSample &&
                att.startOfEncoderSampleIndex < csb->_sampleCount) {
                NinpiaBlitOpRec *op = &_batch->_ops.emplace_back();
                op->_kind = NinpiaBlitOpSampleCounters;
                op->_counterBuf = csb;
                op->_counterIndex = att.startOfEncoderSampleIndex;
                op->_counterBarrier = NO;
            }
            if (att.endOfEncoderSampleIndex != MTLCounterDontSample &&
                att.endOfEncoderSampleIndex < csb->_sampleCount) {
                NinpiaPendingEndCounterSample pe{};
                pe.buf = csb;
                pe.index = att.endOfEncoderSampleIndex;
                _endCounterSamples.push_back(std::move(pe));
            }
        }
    }
    return self;
}

- (id<MTLDevice>)device { return _cb ? _cb->_device : nil; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }

- (void)copyFromBuffer:(id<MTLBuffer>)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
              toBuffer:(id<MTLBuffer>)destinationBuffer
     destinationOffset:(NSUInteger)destinationOffset
                  size:(NSUInteger)size {
    if (_ended) return;
    NinpiaBlitOpRec *op = &_batch->_ops.emplace_back();
    op->_kind = NinpiaBlitOpCopyBufToBuf;
    op->_srcBuf = [sourceBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                      ? static_cast<NinpiaMTLBuffer *>(sourceBuffer)
                      : nil;
    op->_dstBuf = [destinationBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                      ? static_cast<NinpiaMTLBuffer *>(destinationBuffer)
                      : nil;
    op->_srcOffset = sourceOffset;
    op->_dstOffset = destinationOffset;
    op->_size = size;
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
               toBuffer:(id<MTLBuffer>)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset
 destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
destinationBytesPerImage:(NSUInteger)destinationBytesPerImage {
    [self copyFromTexture:sourceTexture
              sourceSlice:sourceSlice
              sourceLevel:sourceLevel
             sourceOrigin:sourceOrigin
               sourceSize:sourceSize
                 toBuffer:destinationBuffer
        destinationOffset:destinationOffset
   destinationBytesPerRow:destinationBytesPerRow
 destinationBytesPerImage:destinationBytesPerImage
                  options:MTLBlitOptionNone];
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
               toBuffer:(id<MTLBuffer>)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset
 destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
destinationBytesPerImage:(NSUInteger)destinationBytesPerImage
                options:(MTLBlitOption)options {
    (void)options;
    if (_ended) return;
    NinpiaBlitOpRec *op = &_batch->_ops.emplace_back();
    op->_kind = NinpiaBlitOpCopyTexToBuf;
    op->_srcTex = [sourceTexture isKindOfClass:[NinpiaMTLTexture class]]
                      ? static_cast<NinpiaMTLTexture *>(sourceTexture)
                      : nil;
    op->_dstBuf = [destinationBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                      ? static_cast<NinpiaMTLBuffer *>(destinationBuffer)
                      : nil;
    op->_srcSlice = sourceSlice;
    op->_srcLevel = sourceLevel;
    op->_srcOrigin = sourceOrigin;
    op->_texSize = sourceSize;
    op->_dstOffset = destinationOffset;
    op->_dstBPR = destinationBytesPerRow;
    op->_dstBPI = destinationBytesPerImage;
    op->_options = options;
}

- (void)copyFromBuffer:(id<MTLBuffer>)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
     sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
   sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
            sourceSize:(MTLSize)sourceSize
             toTexture:(id<MTLTexture>)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice
      destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin {
    [self copyFromBuffer:sourceBuffer
            sourceOffset:sourceOffset
       sourceBytesPerRow:sourceBytesPerRow
     sourceBytesPerImage:sourceBytesPerImage
              sourceSize:sourceSize
               toTexture:destinationTexture
        destinationSlice:destinationSlice
        destinationLevel:destinationLevel
       destinationOrigin:destinationOrigin
                 options:MTLBlitOptionNone];
}

- (void)copyFromBuffer:(id<MTLBuffer>)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
     sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
   sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
            sourceSize:(MTLSize)sourceSize
             toTexture:(id<MTLTexture>)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice
      destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin
               options:(MTLBlitOption)options {
    (void)options;
    if (_ended) return;
    NinpiaBlitOpRec *op = &_batch->_ops.emplace_back();
    op->_kind = NinpiaBlitOpCopyBufToTex;
    op->_srcBuf = [sourceBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                      ? static_cast<NinpiaMTLBuffer *>(sourceBuffer)
                      : nil;
    op->_dstTex = [destinationTexture isKindOfClass:[NinpiaMTLTexture class]]
                      ? static_cast<NinpiaMTLTexture *>(destinationTexture)
                      : nil;
    op->_srcOffset = sourceOffset;
    op->_srcBPR = sourceBytesPerRow;
    op->_srcBPI = sourceBytesPerImage;
    op->_dstSlice = destinationSlice;
    op->_dstLevel = destinationLevel;
    op->_dstOrigin = destinationOrigin;
    op->_texSize = sourceSize;
    op->_options = options;
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
              toTexture:(id<MTLTexture>)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin {
    if (_ended) return;
    NinpiaBlitOpRec *op = &_batch->_ops.emplace_back();
    op->_kind = NinpiaBlitOpCopyTexToTex;
    op->_srcTex = [sourceTexture isKindOfClass:[NinpiaMTLTexture class]]
                      ? static_cast<NinpiaMTLTexture *>(sourceTexture)
                      : nil;
    op->_dstTex = [destinationTexture isKindOfClass:[NinpiaMTLTexture class]]
                      ? static_cast<NinpiaMTLTexture *>(destinationTexture)
                      : nil;
    op->_srcSlice = sourceSlice;
    op->_srcLevel = sourceLevel;
    op->_dstSlice = destinationSlice;
    op->_dstLevel = destinationLevel;
    op->_sliceCount = 1u;
    op->_levelCount = 1u;
    op->_srcOrigin = sourceOrigin;
    op->_dstOrigin = destinationOrigin;
    op->_texSize = sourceSize;
    op->_options = MTLBlitOptionNone;
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
              toTexture:(id<MTLTexture>)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin
                options:(NSUInteger)options {
    if (_ended) return;
    NinpiaBlitOpRec *op = &_batch->_ops.emplace_back();
    op->_kind = NinpiaBlitOpCopyTexToTex;
    op->_srcTex = [sourceTexture isKindOfClass:[NinpiaMTLTexture class]]
                      ? static_cast<NinpiaMTLTexture *>(sourceTexture)
                      : nil;
    op->_dstTex = [destinationTexture isKindOfClass:[NinpiaMTLTexture class]]
                      ? static_cast<NinpiaMTLTexture *>(destinationTexture)
                      : nil;
    op->_srcSlice = sourceSlice;
    op->_srcLevel = sourceLevel;
    op->_dstSlice = destinationSlice;
    op->_dstLevel = destinationLevel;
    op->_sliceCount = 1u;
    op->_levelCount = 1u;
    op->_srcOrigin = sourceOrigin;
    op->_dstOrigin = destinationOrigin;
    op->_texSize = sourceSize;
    op->_options = static_cast<MTLBlitOption>(options);
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
              toTexture:(id<MTLTexture>)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
             sliceCount:(NSUInteger)sliceCount
             levelCount:(NSUInteger)levelCount {
    if (_ended || !sourceTexture || !destinationTexture) return;
    NinpiaBlitOpRec *op = &_batch->_ops.emplace_back();
    op->_kind = NinpiaBlitOpCopyTexToTex;
    op->_srcTex = [sourceTexture isKindOfClass:[NinpiaMTLTexture class]]
                      ? static_cast<NinpiaMTLTexture *>(sourceTexture)
                      : nil;
    op->_dstTex = [destinationTexture isKindOfClass:[NinpiaMTLTexture class]]
                      ? static_cast<NinpiaMTLTexture *>(destinationTexture)
                      : nil;
    op->_srcSlice = sourceSlice;
    op->_srcLevel = sourceLevel;
    op->_dstSlice = destinationSlice;
    op->_dstLevel = destinationLevel;
    op->_sliceCount = sliceCount;
    op->_levelCount = levelCount;
    op->_isWholeMipCopy = YES;
    op->_srcOrigin = MTLOriginMake(0u, 0u, 0u);
    op->_dstOrigin = MTLOriginMake(0u, 0u, 0u);
    op->_texSize = MTLSizeMake(sourceTexture.width, sourceTexture.height, sourceTexture.depth ?: 1u);
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture toTexture:(id<MTLTexture>)destinationTexture {
    if (!sourceTexture || !destinationTexture) return;
    [self copyFromTexture:sourceTexture
              sourceSlice:0u
              sourceLevel:0u
                toTexture:destinationTexture
         destinationSlice:0u
         destinationLevel:0u
               sliceCount:([sourceTexture isKindOfClass:[NinpiaMTLTexture class]]
                               ? [static_cast<NinpiaMTLTexture *>(sourceTexture) ninpiaTotalSlices]
                               : (sourceTexture.arrayLength ?: 1u))
               levelCount:(sourceTexture.mipmapLevelCount ?: 1u)];
}

- (void)generateMipmapsForTexture:(id<MTLTexture>)texture {
    if (_ended || !texture) return;
    NinpiaBlitOpRec *op = &_batch->_ops.emplace_back();
    op->_kind = NinpiaBlitOpGenerateMipmaps;
    op->_dstTex = [texture isKindOfClass:[NinpiaMTLTexture class]]
                      ? static_cast<NinpiaMTLTexture *>(texture)
                      : nil;
}

- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value {
    if (_ended) return;
    NinpiaBlitOpRec *op = &_batch->_ops.emplace_back();
    op->_kind = NinpiaBlitOpFillBuf;
    op->_dstBuf = [buffer isKindOfClass:[NinpiaMTLBuffer class]]
                      ? static_cast<NinpiaMTLBuffer *>(buffer)
                      : nil;
    op->_dstOffset = range.location;
    op->_size = range.length;
    op->_fillPattern = static_cast<uint32_t>(value) * 0x01010101u;
    op->_fillIsPattern4 = NO;
}

- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range pattern4:(uint32_t)pattern {
    if (_ended) return;
    NinpiaBlitOpRec *op = &_batch->_ops.emplace_back();
    op->_kind = NinpiaBlitOpFillBuf;
    op->_dstBuf = [buffer isKindOfClass:[NinpiaMTLBuffer class]]
                      ? static_cast<NinpiaMTLBuffer *>(buffer)
                      : nil;
    op->_dstOffset = range.location;
    op->_size = range.length;
    op->_fillPattern = pattern;
    op->_fillIsPattern4 = YES;
}

- (void)invalidateCompressedTexture:(id<MTLTexture>)texture { (void)texture; }
- (void)invalidateCompressedTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)texture; (void)slice; (void)level;
}
- (void)optimizeContentsForTexture:(id<MTLTexture>)texture readAccessPattern:(NSInteger)pattern readAccessor:(NSInteger)accessor {
    (void)texture; (void)pattern; (void)accessor;
}
- (void)optimizeContentsForTexture:(id<MTLTexture>)texture readAccessPattern:(NSInteger)pattern readAccessor:(NSInteger)accessor slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)texture; (void)pattern; (void)accessor; (void)slice; (void)level;
}

- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range {
    if (_ended || ![buffer isKindOfClass:[NinpiaMTLIndirectCommandBuffer class]]) return;
    NinpiaBlitOpRec *op = &_batch->_ops.emplace_back();
    op->_kind = NinpiaBlitOpResetIcb;
    op->_dstIcb = static_cast<NinpiaMTLIndirectCommandBuffer *>(buffer);
    op->_icbRange = range;
}

- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)source
                      sourceRange:(NSRange)sourceRange
                      destination:(id<MTLIndirectCommandBuffer>)destination
                 destinationIndex:(NSUInteger)destinationIndex {
    if (_ended ||
        ![source isKindOfClass:[NinpiaMTLIndirectCommandBuffer class]] ||
        ![destination isKindOfClass:[NinpiaMTLIndirectCommandBuffer class]]) return;
    NinpiaBlitOpRec *op = &_batch->_ops.emplace_back();
    op->_kind = NinpiaBlitOpCopyIcb;
    op->_srcIcb = static_cast<NinpiaMTLIndirectCommandBuffer *>(source);
    op->_dstIcb = static_cast<NinpiaMTLIndirectCommandBuffer *>(destination);
    op->_icbRange = sourceRange;
    op->_icbDstIndex = destinationIndex;
}

- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer
                            withRange:(NSRange)range {
    (void)indirectCommandBuffer;
    (void)range;
}

- (void)synchronizeResource:(id<MTLResource>)resource {
    (void)resource;
    if (_ended) return;
    NinpiaBlitOpRec *op = &_batch->_ops.emplace_back();
    op->_kind = NinpiaBlitOpSyncResource;
}

- (void)synchronizeTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)slice;
    (void)level;
    [self synchronizeResource:texture];
}

- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture { (void)texture; }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)texture; (void)slice; (void)level;
}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture { (void)texture; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)texture; (void)slice; (void)level;
}
- (void)updateFence:(id<MTLFence>)fence {
    if (_ended || ![fence isKindOfClass:[NinpiaMTLFence class]]) return;
    if (!_batch->_ops.empty()) {
        [_cb ninpiaAppendBatch:_batch];
        _batch = (_cb && _cb->_queue)
                     ? static_cast<NinpiaBlitBatch *>([_cb->_queue ninpiaBorrowBlitBatch])
                     : [[NinpiaBlitBatch alloc] init];
    }
    NinpiaFenceBatch *fb = [[NinpiaFenceBatch alloc] init];
    fb->_fence = static_cast<NinpiaMTLFence *>(fence);
    [fb->_fence ninpiaEncodeUpdate];
    fb->_isSignal = YES;
    [_cb ninpiaAppendBatch:fb];
}

- (void)waitForFence:(id<MTLFence>)fence {
    if (_ended || ![fence isKindOfClass:[NinpiaMTLFence class]]) return;
    if (!_batch->_ops.empty()) {
        [_cb ninpiaAppendBatch:_batch];
        _batch = (_cb && _cb->_queue)
                     ? static_cast<NinpiaBlitBatch *>([_cb->_queue ninpiaBorrowBlitBatch])
                     : [[NinpiaBlitBatch alloc] init];
    }
    NinpiaMTLFence *f = static_cast<NinpiaMTLFence *>(fence);
    NinpiaFenceBatch *fb = [[NinpiaFenceBatch alloc] init];
    fb->_fence = f;
    fb->_waitGen = [f ninpiaReserveWaitTarget];
    fb->_isSignal = NO;
    [_cb ninpiaAppendBatch:fb];
}

- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier {
    if (_ended || ![sampleBuffer isKindOfClass:[NinpiaMTLCounterSampleBuffer class]]) return;
    NinpiaMTLCounterSampleBuffer *csb = static_cast<NinpiaMTLCounterSampleBuffer *>(sampleBuffer);
    if (sampleIndex >= csb->_sampleCount) return;
    NinpiaBlitOpRec *op = &_batch->_ops.emplace_back();
    op->_kind = NinpiaBlitOpSampleCounters;
    op->_counterBuf = csb;
    op->_counterIndex = sampleIndex;
    op->_counterBarrier = barrier;
}

- (void)resolveCounters:(id<MTLCounterSampleBuffer>)sampleBuffer
                inRange:(NSRange)range
      destinationBuffer:(id<MTLBuffer>)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset {
    if (_ended ||
        ![sampleBuffer isKindOfClass:[NinpiaMTLCounterSampleBuffer class]] ||
        ![destinationBuffer isKindOfClass:[NinpiaMTLBuffer class]]) return;
    NinpiaBlitOpRec *op = &_batch->_ops.emplace_back();
    op->_kind = NinpiaBlitOpResolveCounters;
    op->_counterBuf = static_cast<NinpiaMTLCounterSampleBuffer *>(sampleBuffer);
    op->_counterRange = range;
    op->_dstBuf = static_cast<NinpiaMTLBuffer *>(destinationBuffer);
    op->_dstOffset = destinationOffset;
}

- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }

- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    for (const NinpiaPendingEndCounterSample &pe : _endCounterSamples) {
        NinpiaBlitOpRec *op = &_batch->_ops.emplace_back();
        op->_kind = NinpiaBlitOpSampleCounters;
        op->_counterBuf = pe.buf;
        op->_counterIndex = pe.index;
        op->_counterBarrier = YES;
    }
    _endCounterSamples.clear();
    [_cb ninpiaAppendBatch:_batch];
    _batch = nil;
}

@end

/* --------------------------------------------------------------------------
 * NinpiaMTLResourceStateCommandEncoder (M9B — Sparse Texture Tile Mapping)
 * -------------------------------------------------------------------------- */
@implementation NinpiaMTLResourceStateCommandEncoder {
    NinpiaMTLCommandBuffer *_cb;
    NinpiaResourceStateBatch *_batch;
    NSString *_label;
    BOOL _ended;
}

- (instancetype)initWithCommandBuffer:(NinpiaMTLCommandBuffer *)cb {
    self = [super init];
    if (self) {
        _cb = cb;
        _batch = [[NinpiaResourceStateBatch alloc] init];
    }
    return self;
}

- (id<MTLDevice>)device { return _cb ? _cb->_device : nil; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }

- (void)updateTextureMapping:(id<MTLTexture>)texture
                        mode:(const MTLSparseTextureMappingMode)mode
                      region:(const MTLRegion)region
                    mipLevel:(const NSUInteger)mipLevel
                       slice:(const NSUInteger)slice {
    if (_ended || ![texture isKindOfClass:[NinpiaMTLTexture class]]) return;
    NinpiaResourceStateOp *op = [[NinpiaResourceStateOp alloc] init];
    op->_kind = NinpiaResourceStateOpUpdateDirect;
    op->_texture = static_cast<NinpiaMTLTexture *>(texture);
    op->_mode = mode;
    op->_region = region;
    op->_mipLevel = mipLevel;
    op->_slice = slice;
    [_batch->_ops addObject:op];
}

- (void)updateTextureMappings:(id<MTLTexture>)texture
                         mode:(const MTLSparseTextureMappingMode)mode
                      regions:(const MTLRegion *)regions
                    mipLevels:(const NSUInteger *)mipLevels
                       slices:(const NSUInteger *)slices
                   numRegions:(NSUInteger)numRegions {
    if (_ended || !regions || !mipLevels || !slices) return;
    for (NSUInteger i = 0u; i < numRegions; ++i) {
        [self updateTextureMapping:texture
                              mode:mode
                            region:regions[i]
                          mipLevel:mipLevels[i]
                             slice:slices[i]];
    }
}

- (void)updateTextureMapping:(id<MTLTexture>)texture
                        mode:(const MTLSparseTextureMappingMode)mode
              indirectBuffer:(id<MTLBuffer>)indirectBuffer
        indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (_ended || ![texture isKindOfClass:[NinpiaMTLTexture class]] ||
        ![indirectBuffer isKindOfClass:[NinpiaMTLBuffer class]]) return;
    NinpiaResourceStateOp *op = [[NinpiaResourceStateOp alloc] init];
    op->_kind = NinpiaResourceStateOpUpdateIndirect;
    op->_texture = static_cast<NinpiaMTLTexture *>(texture);
    op->_mode = mode;
    op->_indirectBuffer = static_cast<NinpiaMTLBuffer *>(indirectBuffer);
    op->_indirectOffset = indirectBufferOffset;
    [_batch->_ops addObject:op];
}

- (void)moveTextureMappingsFromTexture:(id<MTLTexture>)sourceTexture
                           sourceSlice:(NSUInteger)sourceSlice
                           sourceLevel:(NSUInteger)sourceLevel
                          sourceOrigin:(MTLOrigin)sourceOrigin
                            sourceSize:(MTLSize)sourceSize
                             toTexture:(id<MTLTexture>)destinationTexture
                      destinationSlice:(NSUInteger)destinationSlice
                      destinationLevel:(NSUInteger)destinationLevel
                     destinationOrigin:(MTLOrigin)destinationOrigin {
    if (_ended ||
        ![sourceTexture isKindOfClass:[NinpiaMTLTexture class]] ||
        ![destinationTexture isKindOfClass:[NinpiaMTLTexture class]]) return;
    NinpiaResourceStateOp *op = [[NinpiaResourceStateOp alloc] init];
    op->_kind = NinpiaResourceStateOpMove;
    op->_texture = static_cast<NinpiaMTLTexture *>(sourceTexture);
    op->_dstTexture = static_cast<NinpiaMTLTexture *>(destinationTexture);
    op->_region = MTLRegionMake3D(sourceOrigin.x, sourceOrigin.y, sourceOrigin.z,
                                  sourceSize.width, sourceSize.height, sourceSize.depth);
    op->_mipLevel = sourceLevel;
    op->_slice = sourceSlice;
    op->_dstOrigin = destinationOrigin;
    op->_dstLevel = destinationLevel;
    op->_dstSlice = destinationSlice;
    [_batch->_ops addObject:op];
}

- (void)updateFence:(id<MTLFence>)fence {
    if (_ended || ![fence isKindOfClass:[NinpiaMTLFence class]]) return;
    if (_batch->_ops.count > 0u) {
        [_cb ninpiaAppendBatch:_batch];
        _batch = [[NinpiaResourceStateBatch alloc] init];
    }
    NinpiaFenceBatch *fb = [[NinpiaFenceBatch alloc] init];
    fb->_fence = static_cast<NinpiaMTLFence *>(fence);
    [fb->_fence ninpiaEncodeUpdate];
    fb->_isSignal = YES;
    [_cb ninpiaAppendBatch:fb];
}

- (void)waitForFence:(id<MTLFence>)fence {
    if (_ended || ![fence isKindOfClass:[NinpiaMTLFence class]]) return;
    if (_batch->_ops.count > 0u) {
        [_cb ninpiaAppendBatch:_batch];
        _batch = [[NinpiaResourceStateBatch alloc] init];
    }
    NinpiaMTLFence *f = static_cast<NinpiaMTLFence *>(fence);
    NinpiaFenceBatch *fb = [[NinpiaFenceBatch alloc] init];
    fb->_fence = f;
    fb->_waitGen = [f ninpiaReserveWaitTarget];
    fb->_isSignal = NO;
    [_cb ninpiaAppendBatch:fb];
}

- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }

- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    [_cb ninpiaAppendBatch:_batch];
    _batch = nil;
}

@end

/* --------------------------------------------------------------------------
 * NinpiaMTLAccelerationStructureCommandEncoder (M9E — Hardware Ray Tracing)
 * -------------------------------------------------------------------------- */
@implementation NinpiaMTLAccelerationStructureCommandEncoder {
    NinpiaMTLCommandBuffer *_cb;
    NinpiaAccelStructBatch *_batch;
    NSString *_label;
    BOOL _ended;
}

- (instancetype)initWithCommandBuffer:(NinpiaMTLCommandBuffer *)cb {
    self = [super init];
    if (self) {
        _cb = cb;
        _batch = [[NinpiaAccelStructBatch alloc] init];
    }
    return self;
}

- (id<MTLDevice>)device { return _cb ? _cb->_device : nil; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }

- (void)buildAccelerationStructure:(id<MTLAccelerationStructure>)accelerationStructure
                        descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                     scratchBuffer:(id<MTLBuffer>)scratchBuffer
               scratchBufferOffset:(NSUInteger)scratchBufferOffset {
    if (_ended || ![accelerationStructure isKindOfClass:[NinpiaMTLAccelerationStructure class]] || !descriptor) return;
    NinpiaAccelStructOp *op = [[NinpiaAccelStructOp alloc] init];
    op->_kind = NinpiaDisplayOpBuild;
    op->_dstAS = static_cast<NinpiaMTLAccelerationStructure *>(accelerationStructure);
    op->_descriptor = [descriptor copy];
    if ([scratchBuffer isKindOfClass:[NinpiaMTLBuffer class]]) {
        op->_scratchBuffer = static_cast<NinpiaMTLBuffer *>(scratchBuffer);
        op->_scratchOffset = scratchBufferOffset;
    }
    [_batch->_ops addObject:op];
}

- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)sourceAccelerationStructure
                        descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                       destination:(nullable id<MTLAccelerationStructure>)destinationAccelerationStructure
                     scratchBuffer:(nullable id<MTLBuffer>)scratchBuffer
               scratchBufferOffset:(NSUInteger)scratchBufferOffset {
    if (_ended || ![sourceAccelerationStructure isKindOfClass:[NinpiaMTLAccelerationStructure class]] || !descriptor) return;
    NinpiaAccelStructOp *op = [[NinpiaAccelStructOp alloc] init];
    op->_kind = NinpiaDisplayOpRefit;
    op->_srcAS = static_cast<NinpiaMTLAccelerationStructure *>(sourceAccelerationStructure);
    op->_dstAS = (destinationAccelerationStructure &&
                  [destinationAccelerationStructure isKindOfClass:[NinpiaMTLAccelerationStructure class]])
                     ? static_cast<NinpiaMTLAccelerationStructure *>(destinationAccelerationStructure)
                     : op->_srcAS;
    op->_descriptor = [descriptor copy];
    if ([scratchBuffer isKindOfClass:[NinpiaMTLBuffer class]]) {
        op->_scratchBuffer = static_cast<NinpiaMTLBuffer *>(scratchBuffer);
        op->_scratchOffset = scratchBufferOffset;
    }
    [_batch->_ops addObject:op];
}

- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)sourceAccelerationStructure
                        descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                       destination:(nullable id<MTLAccelerationStructure>)destinationAccelerationStructure
                     scratchBuffer:(nullable id<MTLBuffer>)scratchBuffer
               scratchBufferOffset:(NSUInteger)scratchBufferOffset
                           options:(MTLAccelerationStructureRefitOptions)options {
    (void)options;
    [self refitAccelerationStructure:sourceAccelerationStructure
                          descriptor:descriptor
                         destination:destinationAccelerationStructure
                       scratchBuffer:scratchBuffer
                 scratchBufferOffset:scratchBufferOffset];
}

- (void)copyAccelerationStructure:(id<MTLAccelerationStructure>)sourceAccelerationStructure
          toAccelerationStructure:(id<MTLAccelerationStructure>)destinationAccelerationStructure {
    if (_ended ||
        ![sourceAccelerationStructure isKindOfClass:[NinpiaMTLAccelerationStructure class]] ||
        ![destinationAccelerationStructure isKindOfClass:[NinpiaMTLAccelerationStructure class]]) return;
    NinpiaAccelStructOp *op = [[NinpiaAccelStructOp alloc] init];
    op->_kind = NinpiaDisplayOpCopy;
    op->_srcAS = static_cast<NinpiaMTLAccelerationStructure *>(sourceAccelerationStructure);
    op->_dstAS = static_cast<NinpiaMTLAccelerationStructure *>(destinationAccelerationStructure);
    [_batch->_ops addObject:op];
}

- (void)writeCompactedAccelerationStructureSize:(id<MTLAccelerationStructure>)accelerationStructure
                                       toBuffer:(id<MTLBuffer>)buffer
                                         offset:(NSUInteger)offset {
    [self writeCompactedAccelerationStructureSize:accelerationStructure
                                         toBuffer:buffer
                                           offset:offset
                                     sizeDataType:MTLDataTypeUInt];
}

- (void)writeCompactedAccelerationStructureSize:(id<MTLAccelerationStructure>)accelerationStructure
                                       toBuffer:(id<MTLBuffer>)buffer
                                         offset:(NSUInteger)offset
                                   sizeDataType:(MTLDataType)sizeDataType {
    if (_ended ||
        ![accelerationStructure isKindOfClass:[NinpiaMTLAccelerationStructure class]] ||
        ![buffer isKindOfClass:[NinpiaMTLBuffer class]]) return;
    NinpiaAccelStructOp *op = [[NinpiaAccelStructOp alloc] init];
    op->_kind = NinpiaDisplayOpWriteCompactedSize;
    op->_srcAS = static_cast<NinpiaMTLAccelerationStructure *>(accelerationStructure);
    op->_sizeBuffer = static_cast<NinpiaMTLBuffer *>(buffer);
    op->_sizeOffset = offset;
    op->_sizeDataType = sizeDataType;
    [_batch->_ops addObject:op];
}

- (void)copyAndCompactAccelerationStructure:(id<MTLAccelerationStructure>)sourceAccelerationStructure
                    toAccelerationStructure:(id<MTLAccelerationStructure>)destinationAccelerationStructure {
    if (_ended ||
        ![sourceAccelerationStructure isKindOfClass:[NinpiaMTLAccelerationStructure class]] ||
        ![destinationAccelerationStructure isKindOfClass:[NinpiaMTLAccelerationStructure class]]) return;
    NinpiaAccelStructOp *op = [[NinpiaAccelStructOp alloc] init];
    op->_kind = NinpiaDisplayOpCopyAndCompact;
    op->_srcAS = static_cast<NinpiaMTLAccelerationStructure *>(sourceAccelerationStructure);
    op->_dstAS = static_cast<NinpiaMTLAccelerationStructure *>(destinationAccelerationStructure);
    [_batch->_ops addObject:op];
}

- (void)updateFence:(id<MTLFence>)fence {
    if (_ended || ![fence isKindOfClass:[NinpiaMTLFence class]]) return;
    if (_batch->_ops.count > 0u) {
        [_cb ninpiaAppendBatch:_batch];
        _batch = [[NinpiaAccelStructBatch alloc] init];
    }
    NinpiaFenceBatch *fb = [[NinpiaFenceBatch alloc] init];
    fb->_fence = static_cast<NinpiaMTLFence *>(fence);
    [fb->_fence ninpiaEncodeUpdate];
    fb->_isSignal = YES;
    [_cb ninpiaAppendBatch:fb];
}

- (void)waitForFence:(id<MTLFence>)fence {
    if (_ended || ![fence isKindOfClass:[NinpiaMTLFence class]]) return;
    if (_batch->_ops.count > 0u) {
        [_cb ninpiaAppendBatch:_batch];
        _batch = [[NinpiaAccelStructBatch alloc] init];
    }
    NinpiaMTLFence *f = static_cast<NinpiaMTLFence *>(fence);
    NinpiaFenceBatch *fb = [[NinpiaFenceBatch alloc] init];
    fb->_fence = f;
    fb->_waitGen = [f ninpiaReserveWaitTarget];
    fb->_isSignal = NO;
    [_cb ninpiaAppendBatch:fb];
}

- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage {
    (void)usage;
    if (!_ended && resource) [_batch->_usedResources addObject:resource];
}

- (void)useResources:(const id<MTLResource> __nonnull [__nonnull])resources
               count:(NSUInteger)count
               usage:(MTLResourceUsage)usage {
    (void)usage;
    if (_ended || !resources) return;
    for (NSUInteger i = 0u; i < count; ++i) {
        if (resources[i]) [_batch->_usedResources addObject:resources[i]];
    }
}

- (void)useHeap:(id<MTLHeap>)heap {
    if (!_ended && heap) [_batch->_usedResources addObject:heap];
}

- (void)useHeaps:(const id<MTLHeap> __nonnull [__nonnull])heaps count:(NSUInteger)count {
    if (_ended || !heaps) return;
    for (NSUInteger i = 0u; i < count; ++i) {
        if (heaps[i]) [_batch->_usedResources addObject:heaps[i]];
    }
}

- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier {
    (void)sampleBuffer; (void)sampleIndex; (void)barrier;
}

- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }

- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    [_cb ninpiaAppendBatch:_batch];
    _batch = nil;
}

@end

#pragma clang diagnostic pop
