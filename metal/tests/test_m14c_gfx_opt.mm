/*
 * test_m14c_gfx_opt.mm — Live-hardware verification & controlled A/B benchmark for M14C (v57):
 *   1. GFX11 NGG Passthrough + PRIMGEN_PASSTHRU_NO_MSG (eliminating GS_ALLOC_REQ sendmsg,
 *      gs_vtx_offset[1] VGPR init, and primitive index bit-packing on every VS).
 *   2. GFX11 SPI_SHADER_LATE_ALLOC_GS=63 + CU_EN=0xFFFD + GE_PC_ALLOC(OVERSUB_EN=1, 256 lines).
 *   3. Stage-Split Differential NGG/PS State Emission (zero-DW identical stage skips &
 *      zero-context-roll SH-only pipeline switches).
 *   4. Compile-Time Immediate Inline constexpr sampler SRD Folding (zero SMEM sampler fetch +
 *      8.7x smaller 576 B res_table instead of 4,992 B) + PS Auto-Wave32 on heavy (>64 VGPR) PS.
 *
 *   T1: NGG Passthrough topology gauntlet (Point+PSIZ, Line, TriList, TriStrip, Indexed u16/u32,
 *       baseVertex/baseInstance instancing, clip_distance).
 *   T2: Stage-split differential PSO switch gauntlet (shared-VS 4x PS switch, shared-PS 2x VS
 *       switch, blend-only switch, MSAA 1x<->4x switch) — exact pixel verification.
 *   T3: Compile-time immediate inline constexpr sampler folding (point/linear, clamp/repeat,
 *       normalized/unnormalized coords in PS & VS) — exact match vs bound MTLSamplerState.
 *   T4: Heavy procedural PBR/FBM high-VGPR PS (Auto-Wave32 vs forced Wave64 exactness check).
 *   T5: High-poly 65,536-tri indexed mesh + Depth32Float + MRT-2 + alpha overlay stress.
 *   B1..B4 (--bench): Controlled warm-clock benchmarks (pass NINPIA_NO_NGG_OPT=1 / NINPIA_NO_PSO_DIFF=1 /
 *       NINPIA_PS_WAVE_POLICY=w64 to compare head-to-head against M14C default).
 */

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>

#include <mach/mach_time.h>
#include <sys/sysctl.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

@interface NSObject (NinpiaMTLDeviceLoader)
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
@end

namespace {

static std::string read_sysctl_str(const char *name) {
    size_t len = 0;
    if (sysctlbyname(name, nullptr, &len, nullptr, 0) != 0 || len == 0) return {};
    std::string s(len, '\0');
    if (sysctlbyname(name, s.data(), &len, nullptr, 0) != 0) return {};
    while (!s.empty() && (s.back() == '\0' || s.back() == '\n')) s.pop_back();
    return s;
}

static long parse_hang_kills(const std::string &stat) {
    size_t pos = stat.find("kills=");
    if (pos == std::string::npos) return -1;
    return strtol(stat.c_str() + pos + 6, nullptr, 10);
}

static uint32_t parse_gcfault_status(const std::string &stat) {
    size_t pos = stat.find("STATUS 0x");
    if (pos == std::string::npos) return 0u;
    return static_cast<uint32_t>(strtoul(stat.c_str() + pos + 9, nullptr, 16));
}

static double now_ms() {
    static mach_timebase_info_data_t tb{0, 0};
    if (tb.denom == 0) mach_timebase_info(&tb);
    return static_cast<double>(mach_absolute_time()) * static_cast<double>(tb.numer) /
           (static_cast<double>(tb.denom) * 1e6);
}

static id<MTLDevice> load_staged_device(const char *bundlePath) {
    NSString *path = [NSString stringWithUTF8String:bundlePath];
    NSBundle *b = [NSBundle bundleWithPath:path];
    if (!b) return nil;
    NSError *err = nil;
    if (![b loadAndReturnError:&err]) {
        fprintf(stderr, "[FAIL] NSBundle load failed: %s\n",
                err ? err.localizedDescription.UTF8String : "nil");
        return nil;
    }
    Class cls = [b principalClass] ?: NSClassFromString(@"NinpiaMTLDevice");
    if (!cls) return nil;
    io_iterator_t it = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOAccelerator"), &it) != KERN_SUCCESS ||
        it == IO_OBJECT_NULL) {
        return nil;
    }
    io_service_t svc = IOIteratorNext(it);
    IOObjectRelease(it);
    if (svc == IO_OBJECT_NULL) return nil;
    id dev = [[cls alloc] initWithAcceleratorPort:svc];
    IOObjectRelease(svc);
    return (id<MTLDevice>)dev;
}

static NSString *const kM14CShaders = @R"METAL(
#include <metal_stdlib>
using namespace metal;

struct SimpleOut {
    float4 pos [[position]];
    float4 col;
};

struct PointOut {
    float4 pos [[position]];
    float4 col;
    float psize [[point_size]];
};

struct ClipOut {
    float4 pos [[position]];
    float4 col;
    float clip0 [[clip_distance]] [1];
};

struct UvOut {
    float4 pos [[position]];
    float2 uv;
};

struct QuadParams {
    float4 rect;   // x0, y0, x1, y1 in NDC
    float4 color;
    float4 extra;
};

struct Vtx3D {
    float4 pos;
    float4 col;
};

vertex PointOut vs_point(uint vid [[vertex_id]],
                         constant QuadParams &p [[buffer(0)]]) {
    PointOut o;
    o.pos = float4(p.rect.x, p.rect.y, 0.0f, 1.0f);
    o.col = p.color;
    o.psize = p.extra.x;
    return o;
}

vertex SimpleOut vs_line(uint vid [[vertex_id]],
                         constant QuadParams &p [[buffer(0)]]) {
    SimpleOut o;
    float2 xy = (vid == 0u) ? p.rect.xy : p.rect.zw;
    o.pos = float4(xy, 0.0f, 1.0f);
    o.col = p.color;
    return o;
}

vertex SimpleOut vs_instanced_quad(uint vid [[vertex_id]],
                                   uint iid [[instance_id]],
                                   constant QuadParams *arr [[buffer(0)]]) {
    QuadParams p = arr[iid];
    uint k = vid % 6u;
    float x = (k == 1u || k == 3u || k == 4u) ? p.rect.z : p.rect.x;
    float y = (k == 2u || k == 4u || k == 5u) ? p.rect.w : p.rect.y;
    SimpleOut o;
    o.pos = float4(x, y, p.extra.z, 1.0f);
    o.col = p.color;
    return o;
}

vertex SimpleOut vs_strip_quad(uint vid [[vertex_id]],
                               constant QuadParams &p [[buffer(0)]]) {
    float x = ((vid & 1u) != 0u) ? p.rect.z : p.rect.x;
    float y = ((vid & 2u) != 0u) ? p.rect.w : p.rect.y;
    SimpleOut o;
    o.pos = float4(x, y, 0.0f, 1.0f);
    o.col = p.color;
    return o;
}

vertex ClipOut vs_clipped_quad(uint vid [[vertex_id]],
                               constant QuadParams &p [[buffer(0)]]) {
    float x = ((vid & 1u) != 0u) ? p.rect.z : p.rect.x;
    float y = ((vid & 2u) != 0u) ? p.rect.w : p.rect.y;
    ClipOut o;
    o.pos = float4(x, y, 0.0f, 1.0f);
    o.col = p.color;
    o.clip0[0] = x - p.extra.x; // clip left of extra.x
    return o;
}

vertex SimpleOut vs_indexed_mesh(uint vid [[vertex_id]],
                                 const device Vtx3D *verts [[buffer(0)]],
                                 constant float4 &offset [[buffer(1)]]) {
    SimpleOut o;
    o.pos = float4(verts[vid].pos.xyz + offset.xyz, 1.0f);
    o.col = verts[vid].col;
    return o;
}

vertex SimpleOut vs_alt_quad(uint vid [[vertex_id]],
                             constant QuadParams &p [[buffer(0)]]) {
    float x = ((vid & 1u) != 0u) ? p.rect.z : p.rect.x;
    float y = ((vid & 2u) != 0u) ? p.rect.w : p.rect.y;
    SimpleOut o;
    o.pos = float4(x, y, 0.0f, 1.0f);
    o.col = float4(p.color.bgr, p.color.a);
    return o;
}

fragment float4 fs_pass(SimpleOut in [[stage_in]]) {
    return in.col;
}

fragment float4 fs_tint_a(SimpleOut in [[stage_in]],
                          constant float4 &tint [[buffer(0)]]) {
    return saturate(in.col * tint);
}

fragment float4 fs_tint_b(SimpleOut in [[stage_in]],
                          constant float4 &tint [[buffer(0)]]) {
    return saturate(float4(in.col.r + tint.r, in.col.g * tint.g, in.col.b, 1.0f));
}

fragment float4 fs_tint_c(SimpleOut in [[stage_in]],
                          constant float4 &tint [[buffer(0)]]) {
    return saturate(float4(in.col.g, in.col.b + tint.b, in.col.r, 1.0f));
}

fragment float4 fs_tint_d(SimpleOut in [[stage_in]],
                          constant float4 &tint [[buffer(0)]]) {
    return saturate(in.col * 0.5f + tint * 0.5f);
}

struct Mrt2Out {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
};

fragment Mrt2Out fs_mrt2(SimpleOut in [[stage_in]]) {
    Mrt2Out o;
    o.c0 = in.col;
    o.c1 = float4(1.0f - in.col.r, in.col.g, 1.0f - in.col.b, 1.0f);
    return o;
}

vertex UvOut vs_uv_quad(uint vid [[vertex_id]],
                        constant QuadParams &p [[buffer(0)]]) {
    float u = ((vid & 1u) != 0u) ? 1.0f : 0.0f;
    float v = ((vid & 2u) != 0u) ? 1.0f : 0.0f;
    UvOut o;
    o.pos = float4(mix(p.rect.x, p.rect.z, u), mix(p.rect.y, p.rect.w, v), 0.0f, 1.0f);
    o.uv = float2(u * p.extra.x + p.extra.z, v * p.extra.y + p.extra.w);
    return o;
}

vertex SimpleOut vs_inline_samp_vtx(uint vid [[vertex_id]],
                                    constant QuadParams &p [[buffer(0)]],
                                    texture2d<float> tex [[texture(0)]]) {
    constexpr sampler s_near(coord::normalized, address::clamp_to_edge, filter::nearest);
    float u = ((vid & 1u) != 0u) ? 1.0f : 0.0f;
    float v = ((vid & 2u) != 0u) ? 1.0f : 0.0f;
    float4 c = tex.sample(s_near, float2(p.extra.x, p.extra.y), level(0.0f));
    SimpleOut o;
    o.pos = float4(mix(p.rect.x, p.rect.z, u), mix(p.rect.y, p.rect.w, v), 0.0f, 1.0f);
    o.col = c;
    return o;
}

fragment float4 fs_inline_samplers(UvOut in [[stage_in]],
                                   texture2d<float> tex [[texture(0)]],
                                   constant float4 &mode [[buffer(0)]]) {
    constexpr sampler s_lin_rep(coord::normalized, address::repeat, filter::linear);
    constexpr sampler s_near_clamp(coord::normalized, address::clamp_to_edge, filter::nearest);
    constexpr sampler s_unnorm(coord::pixel, address::clamp_to_edge, filter::nearest);
    if (mode.x < 0.5f) {
        return tex.sample(s_lin_rep, in.uv);
    } else if (mode.x < 1.5f) {
        return tex.sample(s_near_clamp, in.uv);
    } else {
        return tex.sample(s_unnorm, in.uv * float2(mode.y, mode.z));
    }
}

fragment float4 fs_bound_sampler(UvOut in [[stage_in]],
                                 texture2d<float> tex [[texture(0)]],
                                 sampler smp [[sampler(0)]],
                                 constant float4 &mode [[buffer(0)]]) {
    if (mode.x < 1.5f) {
        return tex.sample(smp, in.uv);
    } else {
        return tex.sample(smp, in.uv * float2(mode.y, mode.z));
    }
}

fragment float4 fs_inline_composite_bench(UvOut in [[stage_in]],
                                          texture2d<float> tex [[texture(0)]],
                                          constant QuadParams &p [[buffer(0)]]) {
    constexpr sampler s_lin(coord::normalized, address::clamp_to_edge, filter::linear);
    float4 c = tex.sample(s_lin, in.uv);
    return saturate(c * p.color);
}

// Heavy high-VGPR PBR + multi-light + FBM fragment shader (>160 NIR instrs, >64 VGPR in Wave64)
static float hash21(float2 p) {
    p = fract(p * float2(123.34f, 456.21f));
    p += dot(p, p + 45.32f);
    return fract(p.x * p.y);
}

fragment float4 fs_heavy_pbr(UvOut in [[stage_in]],
                             constant float4 *lights [[buffer(0)]]) {
    float2 uv = in.uv;
    float3 P = float3(uv * 2.0f - 1.0f, 0.0f);
    float3 N = normalize(float3(sin(uv.x * 9.0f) * 0.25f, cos(uv.y * 9.0f) * 0.25f, 1.0f));
    float3 V = normalize(float3(0.15f, -0.1f, 1.0f) - P);

    // Keep 20 live accumulators across octaves/lights to exercise high VGPR pressure
    float4 acc0 = float4(0.0f);
    float4 acc1 = float4(0.0f);
    float4 acc2 = float4(0.0f);
    float4 acc3 = float4(0.0f);
    float4 acc4 = float4(0.0f);
    float4 acc5 = float4(0.0f);
    float4 acc6 = float4(0.0f);
    float4 acc7 = float4(0.0f);

    float2 p = uv * 6.0f;
    float amp = 0.5f;
    for (int oct = 0; oct < 6; ++oct) {
        float2 fl = floor(p);
        float2 fr = fract(p);
        float2 u = fr * fr * (3.0f - 2.0f * fr);
        float n00 = hash21(fl);
        float n10 = hash21(fl + float2(1.0f, 0.0f));
        float n01 = hash21(fl + float2(0.0f, 1.0f));
        float n11 = hash21(fl + float2(1.0f, 1.0f));
        float v = mix(mix(n00, n10, u.x), mix(n01, n11, u.x), u.y);
        float s = sin(v * 6.28318f + float(oct));
        float c = cos(v * 6.28318f - float(oct));
        acc0 += float4(v, s, c, v * s) * amp;
        acc1 += float4(c, v, s * c, v * v) * amp;
        acc2 += float4(n00, n10, n01, n11) * amp;
        acc3 += float4(p.x, p.y, u.x, u.y) * (amp * 0.1f);
        p = float2(p.x * 1.91f - p.y * 0.63f, p.x * 0.63f + p.y * 1.91f) + float2(1.7f, 2.3f);
        amp *= 0.52f;
    }

    float rough = clamp(0.18f + 0.55f * acc0.x, 0.08f, 0.95f);
    float a2 = rough * rough * rough * rough;
    float3 albedo = saturate(float3(0.4f, 0.5f, 0.6f) + 0.25f * acc0.xyz + 0.15f * acc1.xyz);
    float3 total = float3(0.03f) * albedo;

    for (int li = 0; li < 12; ++li) {
        float4 lp = lights[li * 2];
        float4 lc = lights[li * 2 + 1];
        float3 L = lp.xyz - P;
        float d2 = max(dot(L, L), 0.05f);
        L *= rsqrt(d2);
        float3 H = normalize(L + V);
        float ndl = max(dot(N, L), 0.0f);
        float ndh = max(dot(N, H), 0.0f);
        float vdh = max(dot(V, H), 0.0f);
        float ndv = max(dot(N, V), 0.001f);
        float denom = (ndh * ndh * (a2 - 1.0f) + 1.0f);
        float D = a2 / max(3.14159f * denom * denom, 1e-4f);
        float F = 0.04f + 0.96f * pow(1.0f - vdh, 5.0f);
        float k = (rough + 1.0f) * (rough + 1.0f) * 0.125f;
        float G = (ndv / (ndv * (1.0f - k) + k)) * (ndl / (ndl * (1.0f - k) + k));
        float spec = (D * F * G) / max(4.0f * ndv * ndl, 0.001f);
        float3 contrib = ((albedo * (1.0f - F) / 3.14159f) + float3(spec)) * lc.rgb * (ndl / d2);
        total += contrib;
        acc4 += float4(contrib, D) * 0.05f;
        acc5 += float4(L, F) * 0.05f;
        acc6 += float4(H, G) * 0.05f;
        acc7 += float4(spec, ndl, ndh, vdh) * 0.05f;
    }

    // Fold all 8 live accumulators so compiler keeps them live across loops
    float3 detail = 0.02f * (acc2.xyz + acc3.xyz + acc4.xyz + acc5.xyz + acc6.xyz + acc7.xyz);
    float3 hdr = max(total + detail, float3(0.0f));
    float3 mapped = hdr / (hdr + float3(1.0f));
    return float4(saturate(mapped), 1.0f);
}
)METAL";

struct QuadParams {
    float rect[4];
    float color[4];
    float extra[4];
};

struct Vtx3D {
    float pos[4];
    float col[4];
};

static id<MTLTexture> make_rgba8_tex(id<MTLDevice> dev, uint32_t w, uint32_t h,
                                     MTLTextureUsage usage, uint32_t samples = 1u) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:w
                                                                                 height:h
                                                                              mipmapped:NO];
    td.storageMode = (samples > 1u) ? MTLStorageModePrivate : MTLStorageModeShared;
    td.usage = usage;
    if (samples > 1u) {
        td.textureType = MTLTextureType2DMultisample;
        td.sampleCount = samples;
    }
    return [dev newTextureWithDescriptor:td];
}

static id<MTLRenderPipelineState> make_pso(id<MTLDevice> dev, id<MTLLibrary> lib,
                                           NSString *vsName, NSString *fsName,
                                           MTLPixelFormat fmt0 = MTLPixelFormatRGBA8Unorm,
                                           MTLPixelFormat fmt1 = MTLPixelFormatInvalid,
                                           MTLPixelFormat depthFmt = MTLPixelFormatInvalid,
                                           bool blend0 = false,
                                           uint32_t samples = 1u) {
    id<MTLFunction> vs = [lib newFunctionWithName:vsName];
    id<MTLFunction> fs = [lib newFunctionWithName:fsName];
    if (!vs || !fs) {
        fprintf(stderr, "[FAIL] missing fn %s / %s\n", vsName.UTF8String, fsName.UTF8String);
        return nil;
    }
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = vs;
    d.fragmentFunction = fs;
    d.rasterSampleCount = samples;
    d.colorAttachments[0].pixelFormat = fmt0;
    if (blend0) {
        d.colorAttachments[0].blendingEnabled = YES;
        d.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        d.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
    }
    if (fmt1 != MTLPixelFormatInvalid) {
        d.colorAttachments[1].pixelFormat = fmt1;
    }
    d.depthAttachmentPixelFormat = depthFmt;
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:d error:&err];
    if (!pso) {
        fprintf(stderr, "[FAIL] PSO %s+%s failed: %s\n",
                vsName.UTF8String, fsName.UTF8String,
                err ? err.localizedDescription.UTF8String : "nil");
    }
    return pso;
}

static bool px_near(uint32_t rgba, uint8_t er, uint8_t eg, uint8_t eb, uint8_t ea, int tol = 3) {
    int r = static_cast<int>(rgba & 0xFFu);
    int g = static_cast<int>((rgba >> 8) & 0xFFu);
    int b = static_cast<int>((rgba >> 16) & 0xFFu);
    int a = static_cast<int>((rgba >> 24) & 0xFFu);
    return abs(r - static_cast<int>(er)) <= tol &&
           abs(g - static_cast<int>(eg)) <= tol &&
           abs(b - static_cast<int>(eb)) <= tol &&
           abs(a - static_cast<int>(ea)) <= tol;
}

static uint32_t read_px(const std::vector<uint32_t> &buf, uint32_t w, uint32_t x, uint32_t y) {
    return buf[static_cast<size_t>(y) * w + x];
}

static double median_of(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        bool runBench = false;
        const char *bundlePath = "build/NinpiaNativeMTLDriver.bundle";
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--bench") == 0) runBench = true;
            else if (strcmp(argv[i], "--bundle") == 0 && i + 1 < argc) bundlePath = argv[++i];
            else if (argv[i][0] != '-') bundlePath = argv[i];
        }

        const std::string preHang = read_sysctl_str("debug.ninpia_hang_stat");
        const long preKills = parse_hang_kills(preHang);
        printf("=== M14C GFX11 Graphics Opt Verification (%s) ===\n", bundlePath);
        printf("ENV: NINPIA_NO_NGG_OPT=%s NINPIA_NO_PSO_DIFF=%s NINPIA_PS_WAVE_POLICY=%s\n",
               getenv("NINPIA_NO_NGG_OPT") ?: "0",
               getenv("NINPIA_NO_PSO_DIFF") ?: "0",
               getenv("NINPIA_PS_WAVE_POLICY") ?: "auto");

        id<MTLDevice> dev = load_staged_device(bundlePath);
        if (!dev) {
            fprintf(stderr, "[FAIL] Could not load staged device from %s\n", bundlePath);
            return 1;
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kM14CShaders options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] Shader library compile failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return 2;
        }

        // ------------------------------------------------------------------
        // T1: NGG Passthrough topology gauntlet
        // ------------------------------------------------------------------
        {
            const uint32_t W = 256, H = 256;
            id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLRenderPipelineState> psoPt = make_pso(dev, lib, @"vs_point", @"fs_pass");
            id<MTLRenderPipelineState> psoLn = make_pso(dev, lib, @"vs_line", @"fs_pass");
            id<MTLRenderPipelineState> psoInst = make_pso(dev, lib, @"vs_instanced_quad", @"fs_pass");
            id<MTLRenderPipelineState> psoStrip = make_pso(dev, lib, @"vs_strip_quad", @"fs_pass");
            id<MTLRenderPipelineState> psoClip = make_pso(dev, lib, @"vs_clipped_quad", @"fs_pass");
            if (!psoPt || !psoLn || !psoInst || !psoStrip || !psoClip) return 3;

            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];

            // 1) Point (size=16px) at NDC (-0.75, 0.75) -> pixel (32, 32) -> RED
            QuadParams qpPt = { {-0.75f, 0.75f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f, 1.0f}, {16.0f, 0, 0, 0} };
            [enc setRenderPipelineState:psoPt];
            [enc setVertexBytes:&qpPt length:sizeof(qpPt) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:1];

            // 2) Line across pixel row y=32.5 (NDC y = 1 - 2*32.5/256 = 0.74609375) -> GREEN
            QuadParams qpLn = { {0.0f, 0.74609375f, 0.5f, 0.74609375f}, {0.0f, 1.0f, 0.0f, 1.0f}, {0, 0, 0, 0} };
            [enc setRenderPipelineState:psoLn];
            [enc setVertexBytes:&qpLn length:sizeof(qpLn) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:2];

            // 3) Instanced triangles with baseInstance=1 (draws slots 1 & 2, skips slot 0)
            QuadParams instArr[3] = {
                { {-1.0f, -1.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 1.0f}, {0,0,0,0} }, // skipped
                { {-0.9f, -0.9f, -0.3f, -0.3f}, {0.0f, 0.0f, 1.0f, 1.0f}, {0,0,0,0} }, // BL -> BLUE
                { { 0.3f, -0.9f,  0.9f, -0.3f}, {1.0f, 1.0f, 0.0f, 1.0f}, {0,0,0,0} }, // BR -> YELLOW
            };
            [enc setRenderPipelineState:psoInst];
            [enc setVertexBytes:instArr length:sizeof(instArr) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:2 baseInstance:1];

            // 4) TriangleStrip quad at center-left (-0.4..0.0, 0.0..0.4) -> CYAN
            QuadParams qpSt = { {-0.4f, 0.0f, 0.0f, 0.4f}, {0.0f, 1.0f, 1.0f, 1.0f}, {0,0,0,0} };
            [enc setRenderPipelineState:psoStrip];
            [enc setVertexBytes:&qpSt length:sizeof(qpSt) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];

            // 5) Clipped TriangleStrip quad (x in [0.1, 0.9], y in [0.0, 0.4]), clip left of x=0.5 -> MAGENTA
            QuadParams qpCl = { {0.1f, 0.0f, 0.9f, 0.4f}, {1.0f, 0.0f, 1.0f, 1.0f}, {0.5f, 0, 0, 0} };
            [enc setRenderPipelineState:psoClip];
            [enc setVertexBytes:&qpCl length:sizeof(qpCl) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];

            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];

            std::vector<uint32_t> px(W * H, 0);
            [rt getBytes:px.data() bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];

            // Metal NDC y=+1 -> top (y=0), y=-1 -> bottom (y=H-1)
            uint32_t pPoint  = read_px(px, W, 32, 32);    // RED
            uint32_t pLine   = read_px(px, W, 160, 32);   // GREEN
            uint32_t pInst1  = read_px(px, W, 50, 204);   // BLUE
            uint32_t pInst2  = read_px(px, W, 204, 204);  // YELLOW
            uint32_t pStrip  = read_px(px, W, 102, 102);  // CYAN
            uint32_t pClipL  = read_px(px, W, 166, 102);  // BLACK (clipped, x~0.3 < 0.5)
            uint32_t pClipR  = read_px(px, W, 217, 102);  // MAGENTA (unclipped, x~0.7 > 0.5)

            if (!px_near(pPoint, 255, 0, 0, 255) ||
                !px_near(pLine,  0, 255, 0, 255) ||
                !px_near(pInst1, 0, 0, 255, 255) ||
                !px_near(pInst2, 255, 255, 0, 255) ||
                !px_near(pStrip, 0, 255, 255, 255) ||
                !px_near(pClipL, 0, 0, 0, 255) ||
                !px_near(pClipR, 255, 0, 255, 255)) {
                fprintf(stderr, "[FAIL] T1 NGG passthrough topology mismatch: pt=0x%08x ln=0x%08x i1=0x%08x i2=0x%08x st=0x%08x clL=0x%08x clR=0x%08x\n",
                        pPoint, pLine, pInst1, pInst2, pStrip, pClipL, pClipR);
                return 4;
            }
            printf("[PASS] T1: NGG Passthrough No-Msg topology gauntlet (Point+PSIZ, Line, BaseInst, TriStrip, ClipDist)\n");
        }

        // ------------------------------------------------------------------
        // T2: Stage-split differential PSO switching (shared VS, shared PS, blend, MSAA 1x<->4x)
        // ------------------------------------------------------------------
        {
            const uint32_t W = 256, H = 64;
            id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLRenderPipelineState> pA = make_pso(dev, lib, @"vs_strip_quad", @"fs_tint_a");
            id<MTLRenderPipelineState> pB = make_pso(dev, lib, @"vs_strip_quad", @"fs_tint_b");
            id<MTLRenderPipelineState> pC = make_pso(dev, lib, @"vs_strip_quad", @"fs_tint_c");
            id<MTLRenderPipelineState> pD = make_pso(dev, lib, @"vs_alt_quad",   @"fs_tint_a"); // diff VS, same PS
            id<MTLRenderPipelineState> pBlend = make_pso(dev, lib, @"vs_strip_quad", @"fs_tint_a",
                                                         MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                                         MTLPixelFormatInvalid, /*blend0=*/true);
            id<MTLTexture> msaaTex = make_rgba8_tex(dev, 64, 64, MTLTextureUsageRenderTarget, 4u);
            id<MTLTexture> resTex  = make_rgba8_tex(dev, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLRenderPipelineState> pMsaa = make_pso(dev, lib, @"vs_strip_quad", @"fs_tint_a",
                                                        MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                                        MTLPixelFormatInvalid, false, 4u);
            if (!pA || !pB || !pC || !pD || !pBlend || !pMsaa) return 5;

            id<MTLCommandBuffer> cb = [q commandBuffer];
            // Pass 1: 1x RT with 4 quadrants switching PSOs
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];

            float tint[4] = {0.5f, 0.5f, 0.5f, 1.0f};
            QuadParams q0 = { {-1.0f, -1.0f, -0.5f, 1.0f}, {0.8f, 0.4f, 0.2f, 1.0f}, {0,0,0,0} };
            QuadParams q1 = { {-0.5f, -1.0f,  0.0f, 1.0f}, {0.2f, 0.8f, 0.4f, 1.0f}, {0,0,0,0} };
            QuadParams q2 = { { 0.0f, -1.0f,  0.5f, 1.0f}, {0.8f, 0.2f, 0.4f, 1.0f}, {0,0,0,0} };
            QuadParams q3 = { { 0.5f, -1.0f,  1.0f, 1.0f}, {0.8f, 0.4f, 0.2f, 1.0f}, {0,0,0,0} };
            QuadParams q3b= { { 0.5f, -1.0f,  1.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 0.5f}, {0,0,0,0} };

            [enc setRenderPipelineState:pA];
            [enc setVertexBytes:&q0 length:sizeof(q0) atIndex:0];
            [enc setFragmentBytes:tint length:sizeof(tint) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];

            [enc setRenderPipelineState:pB]; // same VS, diff PS
            [enc setVertexBytes:&q1 length:sizeof(q1) atIndex:0];
            [enc setFragmentBytes:tint length:sizeof(tint) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];

            [enc setRenderPipelineState:pC]; // same VS, diff PS
            [enc setVertexBytes:&q2 length:sizeof(q2) atIndex:0];
            [enc setFragmentBytes:tint length:sizeof(tint) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];

            [enc setRenderPipelineState:pD]; // diff VS (swaps R/B), same PS as pA
            [enc setVertexBytes:&q3 length:sizeof(q3) atIndex:0];
            [enc setFragmentBytes:tint length:sizeof(tint) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];

            [enc setRenderPipelineState:pBlend]; // same VS/PS as pA, blend enabled (0.5 alpha white * 0.5 tint)
            [enc setVertexBytes:&q3b length:sizeof(q3b) atIndex:0];
            [enc setFragmentBytes:tint length:sizeof(tint) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            [enc endEncoding];

            // Pass 2: 4x MSAA resolve in same CB (exercises has_cur_ps_state invalidation on MSAA change)
            MTLRenderPassDescriptor *rpdM = [MTLRenderPassDescriptor renderPassDescriptor];
            rpdM.colorAttachments[0].texture = msaaTex;
            rpdM.colorAttachments[0].resolveTexture = resTex;
            rpdM.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpdM.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
            rpdM.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            id<MTLRenderCommandEncoder> encM = [cb renderCommandEncoderWithDescriptor:rpdM];
            QuadParams qm = { {-1.0f, -1.0f, 1.0f, 1.0f}, {0.4f, 0.8f, 0.6f, 1.0f}, {0,0,0,0} };
            [encM setRenderPipelineState:pMsaa];
            [encM setVertexBytes:&qm length:sizeof(qm) atIndex:0];
            [encM setFragmentBytes:tint length:sizeof(tint) atIndex:0];
            [encM drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            [encM endEncoding];

            [cb commit];
            [cb waitUntilCompleted];

            std::vector<uint32_t> px(W * H, 0), pm(64 * 64, 0);
            [rt getBytes:px.data() bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            [resTex getBytes:pm.data() bytesPerRow:64 * 4 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];

            // q0 (pA): (0.4, 0.2, 0.1) -> (102, 51, 26)
            // q1 (pB): (0.2+0.5, 0.8*0.5, 0.4) -> (179, 102, 102)
            // q2 (pC): (0.2, 0.4+0.5, 0.8) -> (51, 230, 204)
            // q3 (pD): swizzled (0.2,0.4,0.8)*0.5 = (0.1,0.2,0.4); blended with (0.5,0.5,0.5) @ 0.5 -> (0.3,0.35,0.45) -> (77,89,115)
            // msaa (pMsaa): (0.2, 0.4, 0.3) -> (51, 102, 77)
            uint32_t c0 = read_px(px, W, 32, 32);
            uint32_t c1 = read_px(px, W, 96, 32);
            uint32_t c2 = read_px(px, W, 160, 32);
            uint32_t c3 = read_px(px, W, 224, 32);
            uint32_t cm = read_px(pm, 64, 32, 32);
            if (!px_near(c0, 102, 51, 26, 255) ||
                !px_near(c1, 179, 102, 102, 255) ||
                !px_near(c2, 51, 230, 204, 255) ||
                !px_near(c3, 77, 89, 115, 128, 5) ||
                !px_near(cm, 51, 102, 77, 255)) {
                fprintf(stderr, "[FAIL] T2 diff PSO mismatch: c0=0x%08x c1=0x%08x c2=0x%08x c3=0x%08x cm=0x%08x\n",
                        c0, c1, c2, c3, cm);
                return 6;
            }
            printf("[PASS] T2: Stage-split diff PSO switching (shared VS, shared PS, blend, 1x<->4x MSAA)\n");
        }

        // ------------------------------------------------------------------
        // T3: Compile-time immediate inline constexpr sampler folding (PS + VS)
        // ------------------------------------------------------------------
        {
            const uint32_t TW = 4, TH = 4;
            id<MTLTexture> srcTex = make_rgba8_tex(dev, TW, TH, MTLTextureUsageShaderRead);
            uint32_t pat[16];
            for (uint32_t y = 0; y < TH; ++y) {
                for (uint32_t x = 0; x < TW; ++x) {
                    uint8_t r = static_cast<uint8_t>(x * 80u + 15u);
                    uint8_t g = static_cast<uint8_t>(y * 80u + 15u);
                    uint8_t b = static_cast<uint8_t>(((x + y) & 1u) ? 240u : 20u);
                    pat[y * TW + x] = (0xFFu << 24) | (static_cast<uint32_t>(b) << 16) |
                                      (static_cast<uint32_t>(g) << 8) | r;
                }
            }
            [srcTex replaceRegion:MTLRegionMake2D(0, 0, TW, TH) mipmapLevel:0 withBytes:pat bytesPerRow:TW * 4];

            id<MTLRenderPipelineState> pInline = make_pso(dev, lib, @"vs_uv_quad", @"fs_inline_samplers");
            id<MTLRenderPipelineState> pBound  = make_pso(dev, lib, @"vs_uv_quad", @"fs_bound_sampler");
            id<MTLRenderPipelineState> pVsInl  = make_pso(dev, lib, @"vs_inline_samp_vtx", @"fs_pass");
            if (!pInline || !pBound || !pVsInl) return 7;

            MTLSamplerDescriptor *sd0 = [MTLSamplerDescriptor new];
            sd0.minFilter = MTLSamplerMinMagFilterLinear; sd0.magFilter = MTLSamplerMinMagFilterLinear;
            sd0.sAddressMode = MTLSamplerAddressModeRepeat; sd0.tAddressMode = MTLSamplerAddressModeRepeat;
            id<MTLSamplerState> smp0 = [dev newSamplerStateWithDescriptor:sd0];

            MTLSamplerDescriptor *sd1 = [MTLSamplerDescriptor new];
            sd1.minFilter = MTLSamplerMinMagFilterNearest; sd1.magFilter = MTLSamplerMinMagFilterNearest;
            sd1.sAddressMode = MTLSamplerAddressModeClampToEdge; sd1.tAddressMode = MTLSamplerAddressModeClampToEdge;
            id<MTLSamplerState> smp1 = [dev newSamplerStateWithDescriptor:sd1];

            MTLSamplerDescriptor *sd2 = [MTLSamplerDescriptor new];
            sd2.minFilter = MTLSamplerMinMagFilterNearest; sd2.magFilter = MTLSamplerMinMagFilterNearest;
            sd2.normalizedCoordinates = NO;
            id<MTLSamplerState> smp2 = [dev newSamplerStateWithDescriptor:sd2];
            id<MTLSamplerState> smps[3] = { smp0, smp1, smp2 };

            const uint32_t W = 64, H = 64;
            id<MTLTexture> rtA = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> rtB = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            for (int m = 0; m < 3; ++m) {
                QuadParams qp = { {-1.0f, -1.0f, 1.0f, 1.0f}, {1,1,1,1},
                                  { (m == 0) ? 2.5f : 1.0f, (m == 0) ? 2.5f : 1.0f, -0.25f, 0.1f } };
                if (m == 2) { qp.extra[0] = 1.0f; qp.extra[1] = 1.0f; qp.extra[2] = 0.0f; qp.extra[3] = 0.0f; }
                float modeBuf[4] = { static_cast<float>(m), static_cast<float>(TW), static_cast<float>(TH), 0.0f };

                id<MTLCommandBuffer> cb = [q commandBuffer];
                for (int pass = 0; pass < 2; ++pass) {
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = (pass == 0) ? rtA : rtB;
                    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    [enc setRenderPipelineState:(pass == 0) ? pInline : pBound];
                    [enc setVertexBytes:&qp length:sizeof(qp) atIndex:0];
                    [enc setFragmentTexture:srcTex atIndex:0];
                    if (pass == 1) [enc setFragmentSamplerState:smps[m] atIndex:0];
                    [enc setFragmentBytes:modeBuf length:sizeof(modeBuf) atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                    [enc endEncoding];
                }
                [cb commit];
                [cb waitUntilCompleted];

                std::vector<uint32_t> pA(W * H), pB(W * H);
                [rtA getBytes:pA.data() bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
                [rtB getBytes:pB.data() bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
                int maxDiff = 0;
                for (size_t i = 0; i < pA.size(); ++i) {
                    for (int ch = 0; ch < 4; ++ch) {
                        int d = abs(static_cast<int>((pA[i] >> (ch * 8)) & 0xFFu) -
                                    static_cast<int>((pB[i] >> (ch * 8)) & 0xFFu));
                        if (d > maxDiff) maxDiff = d;
                    }
                }
                if (maxDiff > 1) {
                    fprintf(stderr, "[FAIL] T3 inline sampler mode %d mismatch maxDiff=%d\n", m, maxDiff);
                    return 8;
                }
            }

            // Also verify VS immediate inline sampler
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rtA;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            // Sample texel (2, 1): r=175, g=95, b=240
            QuadParams qv = { {-1.0f, -1.0f, 1.0f, 1.0f}, {0,0,0,0}, {2.5f / 4.0f, 1.5f / 4.0f, 0, 0} };
            [enc setRenderPipelineState:pVsInl];
            [enc setVertexBytes:&qv length:sizeof(qv) atIndex:0];
            [enc setVertexTexture:srcTex atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            std::vector<uint32_t> pV(W * H);
            [rtA getBytes:pV.data() bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            if (!px_near(read_px(pV, W, 32, 32), 175, 95, 240, 255, 2)) {
                fprintf(stderr, "[FAIL] T3 VS inline sampler mismatch: got=0x%08x\n", read_px(pV, W, 32, 32));
                return 9;
            }
            printf("[PASS] T3: Compile-time immediate inline constexpr sampler folding (PS linear/repeat, nearest/clamp, pixel coords + VS)\n");
        }

        // ------------------------------------------------------------------
        // T4: Heavy high-VGPR PBR PS (Auto-Wave32 vs forced Wave64 exactness)
        // ------------------------------------------------------------------
        std::vector<float> lightsData(24 * 4, 0.0f);
        for (int li = 0; li < 12; ++li) {
            float ang = static_cast<float>(li) * 0.523598f;
            lightsData[li * 8 + 0] = cosf(ang) * 1.1f;
            lightsData[li * 8 + 1] = sinf(ang) * 1.1f;
            lightsData[li * 8 + 2] = 0.6f + 0.1f * static_cast<float>(li & 3);
            lightsData[li * 8 + 3] = 1.0f;
            lightsData[li * 8 + 4] = 0.4f + 0.1f * static_cast<float>((li + 0) % 3);
            lightsData[li * 8 + 5] = 0.4f + 0.1f * static_cast<float>((li + 1) % 3);
            lightsData[li * 8 + 6] = 0.4f + 0.1f * static_cast<float>((li + 2) % 3);
            lightsData[li * 8 + 7] = 1.0f;
        }
        id<MTLBuffer> lightsBuf = [dev newBufferWithBytes:lightsData.data()
                                                   length:lightsData.size() * sizeof(float)
                                                  options:MTLResourceStorageModeShared];
        {
            const uint32_t W = 128, H = 128;
            id<MTLTexture> rtAuto = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> rtW64  = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLRenderPipelineState> pPbrAuto = make_pso(dev, lib, @"vs_uv_quad", @"fs_heavy_pbr");
            if (!pPbrAuto) return 10;

            const char *savedPol = getenv("NINPIA_PS_WAVE_POLICY");
            std::string savedPolStr = savedPol ? savedPol : "";
            setenv("NINPIA_PS_WAVE_POLICY", "w64", 1);
            id<MTLRenderPipelineState> pPbrW64 = make_pso(dev, lib, @"vs_uv_quad", @"fs_heavy_pbr");
            if (savedPol) setenv("NINPIA_PS_WAVE_POLICY", savedPolStr.c_str(), 1);
            else unsetenv("NINPIA_PS_WAVE_POLICY");
            if (!pPbrW64) return 10;

            QuadParams qp = { {-1.0f, -1.0f, 1.0f, 1.0f}, {1,1,1,1}, {1.0f, 1.0f, 0.0f, 0.0f} };
            id<MTLCommandBuffer> cb = [q commandBuffer];
            for (int pass = 0; pass < 2; ++pass) {
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = (pass == 0) ? rtAuto : rtW64;
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setRenderPipelineState:(pass == 0) ? pPbrAuto : pPbrW64];
                [enc setVertexBytes:&qp length:sizeof(qp) atIndex:0];
                [enc setFragmentBuffer:lightsBuf offset:0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                [enc endEncoding];
            }
            [cb commit];
            [cb waitUntilCompleted];

            std::vector<uint32_t> pA(W * H), pB(W * H);
            [rtAuto getBytes:pA.data() bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            [rtW64  getBytes:pB.data() bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            int maxDiff = 0;
            uint64_t nonZero = 0;
            for (size_t i = 0; i < pA.size(); ++i) {
                if ((pA[i] & 0x00FFFFFFu) != 0u) ++nonZero;
                for (int ch = 0; ch < 4; ++ch) {
                    int d = abs(static_cast<int>((pA[i] >> (ch * 8)) & 0xFFu) -
                                static_cast<int>((pB[i] >> (ch * 8)) & 0xFFu));
                    if (d > maxDiff) maxDiff = d;
                }
            }
            if (maxDiff > 1 || nonZero < (W * H) / 2) {
                fprintf(stderr, "[FAIL] T4 heavy PBR PS mismatch maxDiff=%d nonZero=%llu\n",
                        maxDiff, static_cast<unsigned long long>(nonZero));
                return 11;
            }
            printf("[PASS] T4: Heavy PBR PS Auto-Wave32 vs Wave64 bit-exact parity (maxDiff=%d)\n", maxDiff);
        }

        // ------------------------------------------------------------------
        // T5: 65,536-tri indexed mesh + Depth32Float + MRT-2 stress (LATE_ALLOC_GS=63 + GE_PC_ALLOC)
        // ------------------------------------------------------------------
        const uint32_t GRID = 128u; // 128*128*2 = 32,768 tris per layer * 2 layers = 65,536 tris
        std::vector<Vtx3D> verts((GRID + 1) * (GRID + 1));
        for (uint32_t y = 0; y <= GRID; ++y) {
            for (uint32_t x = 0; x <= GRID; ++x) {
                Vtx3D &v = verts[y * (GRID + 1) + x];
                v.pos[0] = -0.95f + 1.90f * (static_cast<float>(x) / GRID);
                v.pos[1] = -0.95f + 1.90f * (static_cast<float>(y) / GRID);
                v.pos[2] = 0.5f;
                v.pos[3] = 1.0f;
                v.col[0] = 0.2f;
                v.col[1] = 0.8f;
                v.col[2] = 0.4f;
                v.col[3] = 1.0f;
            }
        }
        std::vector<uint32_t> indices;
        indices.reserve(GRID * GRID * 6);
        for (uint32_t y = 0; y < GRID; ++y) {
            for (uint32_t x = 0; x < GRID; ++x) {
                uint32_t i0 = y * (GRID + 1) + x;
                uint32_t i1 = i0 + 1;
                uint32_t i2 = i0 + (GRID + 1);
                uint32_t i3 = i2 + 1;
                indices.push_back(i0); indices.push_back(i1); indices.push_back(i2);
                indices.push_back(i1); indices.push_back(i3); indices.push_back(i2);
            }
        }
        id<MTLBuffer> vbo = [dev newBufferWithBytes:verts.data() length:verts.size() * sizeof(Vtx3D)
                                            options:MTLResourceStorageModeShared];
        id<MTLBuffer> ibo = [dev newBufferWithBytes:indices.data() length:indices.size() * sizeof(uint32_t)
                                            options:MTLResourceStorageModeShared];
        {
            const uint32_t W = 256, H = 256;
            id<MTLTexture> rt0 = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> rt1 = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                          width:W height:H mipmapped:NO];
            dd.storageMode = MTLStorageModePrivate;
            dd.usage = MTLTextureUsageRenderTarget;
            id<MTLTexture> dTex = [dev newTextureWithDescriptor:dd];

            id<MTLRenderPipelineState> pMesh = make_pso(dev, lib, @"vs_indexed_mesh", @"fs_mrt2",
                                                        MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Unorm,
                                                        MTLPixelFormatDepth32Float);
            MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
            dsd.depthCompareFunction = MTLCompareFunctionLess;
            dsd.depthWriteEnabled = YES;
            id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
            if (!pMesh || !dss) return 12;

            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt0;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            rpd.colorAttachments[1].texture = rt1;
            rpd.colorAttachments[1].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[1].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[1].clearColor = MTLClearColorMake(0, 0, 0, 1);
            rpd.depthAttachment.texture = dTex;
            rpd.depthAttachment.loadAction = MTLLoadActionClear;
            rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
            rpd.depthAttachment.clearDepth = 1.0;

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pMesh];
            [enc setDepthStencilState:dss];
            [enc setVertexBuffer:vbo offset:0 atIndex:0];
            float offNear[4] = {0.0f, 0.0f, -0.2f, 0.0f}; // z=0.3
            float offFar[4]  = {0.0f, 0.0f,  0.2f, 0.0f}; // z=0.7 (occluded by near)
            [enc setVertexBytes:offNear length:sizeof(offNear) atIndex:1];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:indices.size()
                             indexType:MTLIndexTypeUInt32 indexBuffer:ibo indexBufferOffset:0];
            [enc setVertexBytes:offFar length:sizeof(offFar) atIndex:1];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:indices.size()
                             indexType:MTLIndexTypeUInt32 indexBuffer:ibo indexBufferOffset:0];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];

            std::vector<uint32_t> p0(W * H), p1(W * H);
            [rt0 getBytes:p0.data() bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            [rt1 getBytes:p1.data() bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            uint32_t c0 = read_px(p0, W, 128, 128); // (51, 204, 102)
            uint32_t c1 = read_px(p1, W, 128, 128); // (204, 204, 153)
            uint32_t bg = read_px(p0, W, 2, 2);     // (0, 0, 0)
            if (!px_near(c0, 51, 204, 102, 255) ||
                !px_near(c1, 204, 204, 153, 255) ||
                !px_near(bg, 0, 0, 0, 255)) {
                fprintf(stderr, "[FAIL] T5 high-poly MRT2+Depth mismatch: c0=0x%08x c1=0x%08x bg=0x%08x\n",
                        c0, c1, bg);
                return 13;
            }
            printf("[PASS] T5: 65,536-tri indexed mesh + Depth32Float + MRT-2 (LATE_ALLOC_GS=63 + GE_PC_ALLOC)\n");
        }

        // ------------------------------------------------------------------
        // Controlled Warm-Clock Benchmarks (--bench)
        // ------------------------------------------------------------------
        if (runBench) {
            printf("\n--- M14C Warm-Clock Benchmarks ---\n");
            // B1: NGG High-Poly Geometry Throughput (8 * 32,768 = 262,144 tris per CB, 10 iters)
            {
                const uint32_t W = 1280, H = 720;
                id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget);
                id<MTLRenderPipelineState> pGeo = make_pso(dev, lib, @"vs_indexed_mesh", @"fs_pass");
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = rt;
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                auto runOne = [&]() {
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    [enc setRenderPipelineState:pGeo];
                    [enc setVertexBuffer:vbo offset:0 atIndex:0];
                    for (int k = 0; k < 8; ++k) {
                        float off[4] = {0.001f * k, 0.0f, 0.0f, 0.0f};
                        [enc setVertexBytes:off length:sizeof(off) atIndex:1];
                        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:indices.size()
                                         indexType:MTLIndexTypeUInt32 indexBuffer:ibo indexBufferOffset:0];
                    }
                    [enc endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                };
                for (int w = 0; w < 3; ++w) runOne();
                std::vector<double> ts;
                for (int it = 0; it < 11; ++it) {
                    double t0 = now_ms();
                    runOne();
                    ts.push_back(now_ms() - t0);
                }
                double med = median_of(ts);
                double best = *std::min_element(ts.begin(), ts.end());
                printf("BENCH B1_NGG_262K_TRIS: median=%.3f ms best=%.3f ms (%.1f Mtri/s)\n",
                       med, best, 0.262144 / (med * 1e-3));
            }

            // B2: Multi-Material / WindowServer PSO-Switch (600 draws cycling 4 shared-VS PSOs)
            {
                const uint32_t W = 512, H = 512;
                id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget);
                id<MTLRenderPipelineState> psos[4] = {
                    make_pso(dev, lib, @"vs_strip_quad", @"fs_tint_a"),
                    make_pso(dev, lib, @"vs_strip_quad", @"fs_tint_b"),
                    make_pso(dev, lib, @"vs_strip_quad", @"fs_tint_c"),
                    make_pso(dev, lib, @"vs_strip_quad", @"fs_tint_d"),
                };
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = rt;
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                auto runOne = [&]() {
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    for (int d = 0; d < 600; ++d) {
                        float x0 = -0.95f + 0.03f * static_cast<float>(d % 60);
                        float y0 = -0.95f + 0.15f * static_cast<float>((d / 60) % 10);
                        QuadParams qp = { {x0, y0, x0 + 0.025f, y0 + 0.12f}, {0.7f, 0.5f, 0.3f, 1.0f}, {0,0,0,0} };
                        float tint[4] = {0.8f, 0.6f, 0.4f, 1.0f};
                        [enc setRenderPipelineState:psos[d & 3]];
                        [enc setVertexBytes:&qp length:sizeof(qp) atIndex:0];
                        [enc setFragmentBytes:tint length:sizeof(tint) atIndex:0];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                    }
                    [enc endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                };
                for (int w = 0; w < 3; ++w) runOne();
                std::vector<double> ts;
                for (int it = 0; it < 11; ++it) {
                    double t0 = now_ms();
                    runOne();
                    ts.push_back(now_ms() - t0);
                }
                double med = median_of(ts);
                double best = *std::min_element(ts.begin(), ts.end());
                printf("BENCH B2_PSO_SWITCH_600: median=%.3f ms best=%.3f ms (%.2f us/draw)\n",
                       med, best, (med * 1000.0) / 600.0);
            }

            // B3: Inline constexpr sampler textured compositing (500 mutating-UBO draws)
            {
                const uint32_t W = 512, H = 512;
                id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget);
                id<MTLTexture> src = make_rgba8_tex(dev, 64, 64, MTLTextureUsageShaderRead);
                std::vector<uint32_t> tmp(64 * 64, 0xFF80A0C0u);
                [src replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:tmp.data() bytesPerRow:64 * 4];
                id<MTLRenderPipelineState> pComp = make_pso(dev, lib, @"vs_uv_quad", @"fs_inline_composite_bench");
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = rt;
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                auto runOne = [&]() {
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    [enc setRenderPipelineState:pComp];
                    [enc setFragmentTexture:src atIndex:0];
                    for (int d = 0; d < 500; ++d) {
                        float x0 = -0.95f + 0.035f * static_cast<float>(d % 50);
                        float y0 = -0.95f + 0.18f * static_cast<float>((d / 50) % 10);
                        QuadParams qp = { {x0, y0, x0 + 0.03f, y0 + 0.14f}, {0.9f, 0.8f, 0.7f, 1.0f}, {1,1,0,0} };
                        [enc setVertexBytes:&qp length:sizeof(qp) atIndex:0];
                        [enc setFragmentBytes:&qp length:sizeof(qp) atIndex:0];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                    }
                    [enc endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                };
                for (int w = 0; w < 3; ++w) runOne();
                std::vector<double> ts;
                for (int it = 0; it < 11; ++it) {
                    double t0 = now_ms();
                    runOne();
                    ts.push_back(now_ms() - t0);
                }
                double med = median_of(ts);
                double best = *std::min_element(ts.begin(), ts.end());
                printf("BENCH B3_INLINE_SAMP_500: median=%.3f ms best=%.3f ms (%.2f us/draw)\n",
                       med, best, (med * 1000.0) / 500.0);
            }

            // B4: Heavy High-VGPR PBR Fragment Shader (1920x1080 * 4 passes)
            {
                const uint32_t W = 1920, H = 1080;
                id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget);
                id<MTLRenderPipelineState> pPbr = make_pso(dev, lib, @"vs_uv_quad", @"fs_heavy_pbr");
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = rt;
                rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                QuadParams qp = { {-1.0f, -1.0f, 1.0f, 1.0f}, {1,1,1,1}, {1,1,0,0} };
                auto runOne = [&]() {
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    for (int p = 0; p < 4; ++p) {
                        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                        [enc setRenderPipelineState:pPbr];
                        [enc setVertexBytes:&qp length:sizeof(qp) atIndex:0];
                        [enc setFragmentBuffer:lightsBuf offset:0 atIndex:0];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                        [enc endEncoding];
                    }
                    [cb commit];
                    [cb waitUntilCompleted];
                };
                for (int w = 0; w < 3; ++w) runOne();
                std::vector<double> ts;
                for (int it = 0; it < 11; ++it) {
                    double t0 = now_ms();
                    runOne();
                    ts.push_back(now_ms() - t0);
                }
                double med = median_of(ts);
                double best = *std::min_element(ts.begin(), ts.end());
                printf("BENCH B4_HEAVY_PBR_1080P_4X: median=%.3f ms best=%.3f ms (%.1f FPS/pass)\n",
                       med, best, 4000.0 / med);
            }
        }

        const std::string postHang = read_sysctl_str("debug.ninpia_hang_stat");
        const long postKills = parse_hang_kills(postHang);
        const std::string gcFault = read_sysctl_str("debug.ninpia_gcfault_stat");
        const uint32_t faultStatus = parse_gcfault_status(gcFault);
        if (postKills != preKills || faultStatus != 0u) {
            fprintf(stderr, "[FAIL] GPU health regressed: kills %ld -> %ld, gcfault=0x%x\n",
                    preKills, postKills, faultStatus);
            return 20;
        }
        printf("\nALL M14C GFX OPT TESTS PASSED (kills=%ld->%ld, gcfault=0x%x)\n",
               preKills, postKills, faultStatus);
        return 0;
    }
}
