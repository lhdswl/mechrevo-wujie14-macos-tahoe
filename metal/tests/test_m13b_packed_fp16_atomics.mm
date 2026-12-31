/*
 * test_m13b_packed_fp16_atomics.mm — Live-hardware verification & A/B benchmark for M13B (v51):
 *   RDNA 3 Packed 16-bit VOP3P ALU Vectorization (nir_opt_vectorize + ac_nir_opt_vectorize_cb),
 *   16-bit D16/A16 Tex/Image Optimization (nir_opt_16bit_tex_image), Wavefront Uniform Atomics
 *   (ac_nir_optimize_uniform_atomics + nir_opt_uniform_subgroup), LICM (nir_opt_licm), and
 *   Register-Pressure Scheduling (nir_opt_sink + nir_opt_move + nir_move_comparisons).
 *
 *   T1: Packed FP16 (half4 FMA/add/mul/min/max) & Packed I16/U16 (ushort4 add/sub/mul/bcsel) exactness.
 *   T2: 16-bit D16 texture2d<half> sample + half4 write (Compute) & half2-coord sample (VS+PS) exactness.
 *   T3: Wavefront uniform global & LDS atomics (65,536-thread exact permutation check + sum + max).
 *   T4: LICM loop-invariant uniform/buffer hoisting + high-register-pressure sink/move exactness.
 *   T5: Live benchmarks (Packed FP16 TFLOP/s, Uniform Atomic ms, 1080p half4 texture filter FPS)
 *       + kills=0 / gcfault=0x0 health gate.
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
    id<MTLDevice> dev = [[cls alloc] initWithAcceleratorPort:svc];
    IOObjectRelease(svc);
    return dev;
}

static bool check_cb(id<MTLCommandBuffer> cb, const char *tag) {
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error != nil) {
        fprintf(stderr, "[FAIL] %s: status=%lu err=%s\n",
                tag, static_cast<unsigned long>(cb.status),
                cb.error ? cb.error.localizedDescription.UTF8String : "nil");
        return false;
    }
    return true;
}

static uint16_t f32_to_f16(float f) {
    _Float16 h = static_cast<_Float16>(f);
    uint16_t u = 0;
    memcpy(&u, &h, 2);
    return u;
}

static float f16_to_f32(uint16_t u) {
    _Float16 h;
    memcpy(&h, &u, 2);
    return static_cast<float>(h);
}

static NSString *const kM13BSource = @R"MSL(
#include <metal_stdlib>
using namespace metal;

// T1a & B1: Heavy half4 FMA chain with uniform params -> RDNA 3 Dual-Rate v_pk_fma_f16!
struct Fp16Params {
    half4 b;
    half4 c;
    uint iters;
};

kernel void packed_fp16_fma(
    device const half4 *src [[buffer(0)]],
    device half4 *dst [[buffer(1)]],
    constant Fp16Params &p [[buffer(2)]],
    uint tid [[thread_position_in_grid]])
{
    half4 a = src[tid];
    half4 b = p.b;
    half4 c = p.c;
    half4 nc = -c;
    half4 x = a;
    half4 y = a * half(0.5h) + half(0.25h);
    for (uint i = 0u; i < p.iters; ++i) {
        x = fma(x, b, c);
        y = fma(y, b, c);
        x = fma(x, b, nc);
        y = fma(y, b, nc);
    }
    dst[tid] = clamp(x + y, half4(-64.0h), half4(64.0h));
}

// T1b: Packed 16-bit unsigned integer add/sub/mul/min/max/select -> v_pk_*_u16!
kernel void packed_u16_ops(
    device const ushort4 *srcA [[buffer(0)]],
    device const ushort4 *srcB [[buffer(1)]],
    device ushort4 *dst [[buffer(2)]],
    uint tid [[thread_position_in_grid]])
{
    ushort4 a = srcA[tid];
    ushort4 b = srcB[tid];
    ushort4 s = a + b;
    ushort4 d = a - b;
    ushort4 p = (a & ushort4(0xFFu)) * (b & ushort4(0xFFu));
    ushort4 m = min(s, p) ^ max(d, ushort4(7u));
    dst[tid] = ((tid & 1u) != 0u) ? (m + ushort4(3u)) : (m ^ ushort4(0x55AAu));
}

// T2a & B3: 16-bit D16 texture2d<half> sample + 3x3 filter + half4 image_store!
kernel void tex16_filter_cs(
    texture2d<half, access::sample> inTex [[texture(0)]],
    texture2d<half, access::write> outTex [[texture(1)]],
    uint2 gid [[thread_position_in_grid]])
{
    uint w = outTex.get_width();
    uint h = outTex.get_height();
    if (gid.x >= w || gid.y >= h) return;
    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);
    float2 inv = float2(1.0f / float(w), 1.0f / float(h));
    float2 uv = (float2(gid) + 0.5f) * inv;
    half4 c0 = inTex.sample(s, uv + float2(-inv.x, 0.0f));
    half4 c1 = inTex.sample(s, uv);
    half4 c2 = inTex.sample(s, uv + float2(inv.x, 0.0f));
    half4 c3 = inTex.sample(s, uv + float2(0.0f, -inv.y));
    half4 c4 = inTex.sample(s, uv + float2(0.0f, inv.y));
    half4 acc = fma(c1, half4(0.5h), (c0 + c2 + c3 + c4) * half4(0.125h));
    outTex.write(acc, gid);
}

// T2b: VS+PS sampling 16-bit texture2d<half> + packed half4 math.
struct VsOut16 {
    float4 pos [[position]];
    float2 uv;
};

vertex VsOut16 tex16_vs(uint vid [[vertex_id]])
{
    const float2 pos[3] = { float2(-1.0f, -1.0f), float2(3.0f, -1.0f), float2(-1.0f, 3.0f) };
    const float2 uv[3]  = { float2(0.0f, 0.0f),   float2(2.0f, 0.0f),  float2(0.0f, 2.0f) };
    VsOut16 o;
    o.pos = float4(pos[vid], 0.0f, 1.0f);
    o.uv = uv[vid];
    return o;
}

fragment half4 tex16_fs(
    VsOut16 in [[stage_in]],
    texture2d<half, access::sample> tex [[texture(0)]])
{
    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);
    half4 v = tex.sample(s, in.uv);
    return fma(v, half4(0.5h), half4(0.25h, 0.125h, 0.0h, 0.5h));
}

// T3 & B2: Wavefront uniform global & LDS atomics (ac_nir_optimize_uniform_atomics).
kernel void uniform_atomics_test(
    device atomic_uint *gCounter [[buffer(0)]],
    device atomic_uint *gSum [[buffer(1)]],
    device atomic_uint *gMax [[buffer(2)]],
    device uint *ticketOut [[buffer(3)]],
    device uint *tgSums [[buffer(4)]],
    constant uint &iters [[buffer(5)]],
    uint tid [[thread_position_in_grid]],
    uint lid [[thread_position_in_threadgroup]],
    uint gid [[threadgroup_position_in_grid]])
{
    threadgroup atomic_uint tgAcc;
    if (lid == 0u) {
        atomic_store_explicit(&tgAcc, 0u, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    // Uniform address atomic_fetch_add (returns unique per-lane ticket 0..N-1).
    uint ticket = atomic_fetch_add_explicit(&gCounter[0], 1u, memory_order_relaxed);
    ticketOut[tid] = ticket;

    // Repeated uniform atomic adds to amplify B2 throughput A/B.
    for (uint r = 0u; r < iters; ++r) {
        atomic_fetch_add_explicit(&gSum[0], (tid & 7u) + 1u, memory_order_relaxed);
    }
    atomic_fetch_max_explicit(&gMax[0], tid, memory_order_relaxed);

    // Threadgroup LDS uniform atomic.
    atomic_fetch_add_explicit(&tgAcc, 1u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid == 0u) {
        tgSums[gid] = atomic_load_explicit(&tgAcc, memory_order_relaxed);
    }
}

// T4: LICM loop-invariant loads + high-register-pressure sink/move test.
struct Weights16 {
    float w[16];
};

kernel void licm_and_regpressure(
    device const float *inA [[buffer(0)]],
    device const float *inB [[buffer(1)]],
    device float *outC [[buffer(2)]],
    constant Weights16 &wt [[buffer(3)]],
    constant uint &nLoop [[buffer(4)]],
    uint tid [[thread_position_in_grid]])
{
    float acc0 = inA[tid];
    float acc1 = inB[tid];
    float acc2 = acc0 - acc1;
    float acc3 = acc0 + acc1;
    for (uint k = 0u; k < nLoop; ++k) {
        // Loop-invariant uniform sums (LICM target) + comparisons (nir_move_comparisons target).
        float s0 = wt.w[0] + wt.w[1] + wt.w[2] + wt.w[3];
        float s1 = wt.w[4] + wt.w[5] + wt.w[6] + wt.w[7];
        float s2 = wt.w[8] + wt.w[9] + wt.w[10] + wt.w[11];
        float s3 = wt.w[12] + wt.w[13] + wt.w[14] + wt.w[15];
        bool pick = ((k + tid) & 1u) != 0u;
        float t0 = pick ? (acc0 * s0 + s1) : (acc1 * s2 + s3);
        float t1 = pick ? (acc2 * s3 - s0) : (acc3 * s1 - s2);
        acc0 = fma(t0, 0.25f, acc1 * 0.5f);
        acc1 = fma(t1, 0.25f, acc2 * 0.5f);
        acc2 = fma(acc0, 0.125f, acc3 * 0.5f);
        acc3 = fma(acc1, 0.125f, acc0 * 0.5f);
    }
    outC[tid] = acc0 + acc1 + acc2 + acc3;
}
)MSL";

static id<MTLComputePipelineState> make_pso(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) {
        fprintf(stderr, "[FAIL] Missing Metal function: %s\n", name.UTF8String);
        return nil;
    }
    NSError *err = nil;
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!pso) {
        fprintf(stderr, "[FAIL] Pipeline compile failed for %s: %s\n",
                name.UTF8String, err ? err.localizedDescription.UTF8String : "nil");
        return nil;
    }
    return pso;
}

static bool run_t1_packed_alu(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    id<MTLComputePipelineState> psoF16 = make_pso(dev, lib, @"packed_fp16_fma");
    id<MTLComputePipelineState> psoU16 = make_pso(dev, lib, @"packed_u16_ops");
    if (!psoF16 || !psoU16) return false;

    // T1a: Packed FP16 FMA numerical check (16,384 half4s, 16 iters).
    {
        const uint32_t n = 16384u;
        const uint32_t iters = 16u;
        struct { uint16_t b[4]; uint16_t c[4]; uint32_t iters; } fp16p{};
        const float b[4] = {1.0009765625f, 0.9990234375f, 1.001953125f, 0.998046875f};
        const float c[4] = {0.001953125f, -0.001953125f, 0.00390625f, -0.00390625f};
        for (int k = 0; k < 4; ++k) {
            fp16p.b[k] = f32_to_f16(b[k]);
            fp16p.c[k] = f32_to_f16(c[k]);
        }
        fp16p.iters = iters;
        id<MTLBuffer> src = [dev newBufferWithLength:n * 8u options:MTLResourceStorageModeShared];
        id<MTLBuffer> dst = [dev newBufferWithLength:n * 8u options:MTLResourceStorageModeShared];
        uint16_t *sp = static_cast<uint16_t *>(src.contents);
        for (uint32_t i = 0u; i < n * 4u; ++i) {
            sp[i] = f32_to_f16(static_cast<float>((i * 17u + 3u) % 64u) * 0.0625f - 2.0f);
        }

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:psoF16];
        [enc setBuffer:src offset:0 atIndex:0];
        [enc setBuffer:dst offset:0 atIndex:1];
        [enc setBytes:&fp16p length:sizeof(fp16p) atIndex:2];
        [enc dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "T1a packed_fp16_fma")) return false;

        const uint16_t *dp = static_cast<const uint16_t *>(dst.contents);
        double maxErr = 0.0;
        for (uint32_t i = 0u; i < n; ++i) {
            for (int k = 0; k < 4; ++k) {
                float a = f16_to_f32(sp[i * 4u + k]);
                float x = a;
                float y = a * 0.5f + 0.25f;
                for (uint32_t r = 0u; r < iters; ++r) {
                    x = std::fma(x, b[k], c[k]);
                    y = std::fma(y, b[k], c[k]);
                    x = std::fma(x, b[k], -c[k]);
                    y = std::fma(y, b[k], -c[k]);
                }
                float exp = std::min(std::max(x + y, -64.0f), 64.0f);
                float got = f16_to_f32(dp[i * 4u + k]);
                double err = std::fabs(static_cast<double>(got) - static_cast<double>(exp));
                if (err > maxErr) maxErr = err;
            }
        }
        if (maxErr > 0.05) {
            fprintf(stderr, "[FAIL] T1a packed_fp16_fma maxErr=%g\n", maxErr);
            return false;
        }
        printf("  [PASS] T1a packed FP16 FMA (%u half4s x %u iters, maxErr=%.4f)\n", n, iters, maxErr);
    }

    // T1b: Packed U16 bit-exact check (16,384 ushort4s).
    {
        const uint32_t n = 16384u;
        id<MTLBuffer> bufA = [dev newBufferWithLength:n * 8u options:MTLResourceStorageModeShared];
        id<MTLBuffer> bufB = [dev newBufferWithLength:n * 8u options:MTLResourceStorageModeShared];
        id<MTLBuffer> dst  = [dev newBufferWithLength:n * 8u options:MTLResourceStorageModeShared];
        uint16_t *ap = static_cast<uint16_t *>(bufA.contents);
        uint16_t *bp = static_cast<uint16_t *>(bufB.contents);
        for (uint32_t i = 0u; i < n * 4u; ++i) {
            ap[i] = static_cast<uint16_t>((i * 251u + 13u) & 0xFFFFu);
            bp[i] = static_cast<uint16_t>((i * 193u + 71u) & 0xFFFFu);
        }

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:psoU16];
        [enc setBuffer:bufA offset:0 atIndex:0];
        [enc setBuffer:bufB offset:0 atIndex:1];
        [enc setBuffer:dst offset:0 atIndex:2];
        [enc dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "T1b packed_u16_ops")) return false;

        const uint16_t *dp = static_cast<const uint16_t *>(dst.contents);
        for (uint32_t tid = 0u; tid < n; ++tid) {
            for (int k = 0; k < 4; ++k) {
                uint16_t a = ap[tid * 4u + k];
                uint16_t b = bp[tid * 4u + k];
                uint16_t s = static_cast<uint16_t>(a + b);
                uint16_t d = static_cast<uint16_t>(a - b);
                uint16_t p = static_cast<uint16_t>((a & 0xFFu) * (b & 0xFFu));
                uint16_t m = static_cast<uint16_t>(std::min(s, p) ^ std::max<uint16_t>(d, 7u));
                uint16_t exp = (tid & 1u) ? static_cast<uint16_t>(m + 3u)
                                          : static_cast<uint16_t>(m ^ 0x55AAu);
                if (dp[tid * 4u + k] != exp) {
                    fprintf(stderr, "[FAIL] T1b packed_u16 mismatch tid=%u k=%d got=0x%04x exp=0x%04x\n",
                            tid, k, dp[tid * 4u + k], exp);
                    return false;
                }
            }
        }
        printf("  [PASS] T1b packed U16 ALU + bcsel (%u ushort4s bit-exact)\n", n);
    }

    return true;
}

static bool run_t2_16bit_tex_image(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    id<MTLComputePipelineState> psoTex = make_pso(dev, lib, @"tex16_filter_cs");
    if (!psoTex) return false;

    const uint32_t W = 64u, H = 64u;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                  width:W
                                                                                 height:H
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> inTex  = [dev newTextureWithDescriptor:td];
    id<MTLTexture> outTex = [dev newTextureWithDescriptor:td];

    std::vector<uint16_t> inPx(W * H * 4u);
    for (uint32_t y = 0u; y < H; ++y) {
        for (uint32_t x = 0u; x < W; ++x) {
            size_t idx = (static_cast<size_t>(y) * W + x) * 4u;
            inPx[idx + 0u] = f32_to_f16(0.5f);
            inPx[idx + 1u] = f32_to_f16(0.25f);
            inPx[idx + 2u] = f32_to_f16(0.75f);
            inPx[idx + 3u] = f32_to_f16(1.0f);
        }
    }
    [inTex replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:inPx.data() bytesPerRow:W * 8u];

    // T2a: Compute D16 sample + half4 write.
    {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:psoTex];
        [enc setTexture:inTex atIndex:0];
        [enc setTexture:outTex atIndex:1];
        [enc dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "T2a tex16_filter_cs")) return false;

        std::vector<uint16_t> outPx(W * H * 4u, 0);
        [outTex getBytes:outPx.data() bytesPerRow:W * 8u fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        const float exp[4] = {0.5f, 0.25f, 0.75f, 1.0f};
        double maxErr = 0.0;
        for (size_t i = 0; i < W * H; ++i) {
            for (int c = 0; c < 4; ++c) {
                double e = std::fabs(static_cast<double>(f16_to_f32(outPx[i * 4u + c])) - exp[c]);
                if (e > maxErr) maxErr = e;
            }
        }
        if (maxErr > 1e-3) {
            fprintf(stderr, "[FAIL] T2a tex16_filter_cs maxErr=%g\n", maxErr);
            return false;
        }
        printf("  [PASS] T2a D16 compute texture sample + image_store (64x64 RGBA16F, maxErr=%.2e)\n", maxErr);
    }

    // T2b: Graphics VS+PS D16 sample + packed half4 FMA.
    {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"tex16_vs"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"tex16_fs"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!rpso) {
            fprintf(stderr, "[FAIL] T2b render PSO failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = outTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> renc = [cb renderCommandEncoderWithDescriptor:rp];
        [renc setRenderPipelineState:rpso];
        [renc setFragmentTexture:inTex atIndex:0];
        [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [renc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "T2b tex16_fs")) return false;

        uint16_t px[4] = {};
        [outTex getBytes:px bytesPerRow:W * 8u fromRegion:MTLRegionMake2D(16, 16, 1, 1) mipmapLevel:0];
        // exp = (0.5, 0.25, 0.75, 1.0) * 0.5 + (0.25, 0.125, 0.0, 0.5) = (0.5, 0.25, 0.375, 1.0)
        const float exp[4] = {0.5f, 0.25f, 0.375f, 1.0f};
        double maxErr = 0.0;
        for (int c = 0; c < 4; ++c) {
            double e = std::fabs(static_cast<double>(f16_to_f32(px[c])) - exp[c]);
            if (e > maxErr) maxErr = e;
        }
        if (maxErr > 1e-3) {
            fprintf(stderr, "[FAIL] T2b tex16_fs pixel=(%.3f,%.3f,%.3f,%.3f) maxErr=%g\n",
                    f16_to_f32(px[0]), f16_to_f32(px[1]), f16_to_f32(px[2]), f16_to_f32(px[3]), maxErr);
            return false;
        }
        printf("  [PASS] T2b D16 fragment sample + packed half4 FMA (maxErr=%.2e)\n", maxErr);
    }

    return true;
}

static bool run_t3_uniform_atomics(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    id<MTLComputePipelineState> psoAt = make_pso(dev, lib, @"uniform_atomics_test");
    if (!psoAt) return false;

    const uint32_t nThreads = 65536u;
    const uint32_t nGroups = nThreads / 64u;
    const uint32_t iters = 4u;
    id<MTLBuffer> gCounter = [dev newBufferWithLength:16u options:MTLResourceStorageModeShared];
    id<MTLBuffer> gSum     = [dev newBufferWithLength:16u options:MTLResourceStorageModeShared];
    id<MTLBuffer> gMax     = [dev newBufferWithLength:16u options:MTLResourceStorageModeShared];
    id<MTLBuffer> tickets  = [dev newBufferWithLength:nThreads * sizeof(uint32_t) options:MTLResourceStorageModeShared];
    id<MTLBuffer> tgSums   = [dev newBufferWithLength:nGroups * sizeof(uint32_t) options:MTLResourceStorageModeShared];
    memset(gCounter.contents, 0, 16u);
    memset(gSum.contents, 0, 16u);
    memset(gMax.contents, 0, 16u);
    memset(tickets.contents, 0xFF, nThreads * sizeof(uint32_t));
    memset(tgSums.contents, 0, nGroups * sizeof(uint32_t));

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:psoAt];
    [enc setBuffer:gCounter offset:0 atIndex:0];
    [enc setBuffer:gSum offset:0 atIndex:1];
    [enc setBuffer:gMax offset:0 atIndex:2];
    [enc setBuffer:tickets offset:0 atIndex:3];
    [enc setBuffer:tgSums offset:0 atIndex:4];
    [enc setBytes:&iters length:sizeof(iters) atIndex:5];
    [enc dispatchThreadgroups:MTLSizeMake(nGroups, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (!check_cb(cb, "T3 uniform_atomics_test")) return false;

    const uint32_t gotCnt = *static_cast<const uint32_t *>(gCounter.contents);
    const uint32_t gotSum = *static_cast<const uint32_t *>(gSum.contents);
    const uint32_t gotMax = *static_cast<const uint32_t *>(gMax.contents);
    // Average of ((tid & 7) + 1) over 0..7 is 4.5 -> sum over 65536 = 65536/8 * 36 = 294912 per iter.
    const uint32_t expSum = (nThreads / 8u) * 36u * iters;
    if (gotCnt != nThreads || gotSum != expSum || gotMax != nThreads - 1u) {
        fprintf(stderr, "[FAIL] T3 uniform atomics: cnt=%u(exp %u) sum=%u(exp %u) max=%u(exp %u)\n",
                gotCnt, nThreads, gotSum, expSum, gotMax, nThreads - 1u);
        return false;
    }

    // Verify all 65,536 returned tickets form an EXACT bijection 0..65535 (tests exclusive_scan!).
    std::vector<uint8_t> seen(nThreads, 0);
    const uint32_t *tp = static_cast<const uint32_t *>(tickets.contents);
    for (uint32_t i = 0u; i < nThreads; ++i) {
        if (tp[i] >= nThreads || seen[tp[i]] != 0) {
            fprintf(stderr, "[FAIL] T3 ticket permutation error at tid=%u ticket=%u\n", i, tp[i]);
            return false;
        }
        seen[tp[i]] = 1;
    }
    const uint32_t *tgp = static_cast<const uint32_t *>(tgSums.contents);
    for (uint32_t g = 0u; g < nGroups; ++g) {
        if (tgp[g] != 64u) {
            fprintf(stderr, "[FAIL] T3 LDS uniform atomic group %u got=%u exp=64\n", g, tgp[g]);
            return false;
        }
    }
    printf("  [PASS] T3 wavefront uniform global + LDS atomics (65536 exact tickets, sum=%u, max=%u)\n",
           gotSum, gotMax);
    return true;
}

static bool run_t4_licm_regpressure(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    id<MTLComputePipelineState> pso = make_pso(dev, lib, @"licm_and_regpressure");
    if (!pso) return false;

    const uint32_t n = 4096u;
    const uint32_t nLoop = 32u;
    id<MTLBuffer> bufA = [dev newBufferWithLength:n * sizeof(float) options:MTLResourceStorageModeShared];
    id<MTLBuffer> bufB = [dev newBufferWithLength:n * sizeof(float) options:MTLResourceStorageModeShared];
    id<MTLBuffer> bufC = [dev newBufferWithLength:n * sizeof(float) options:MTLResourceStorageModeShared];
    float *ap = static_cast<float *>(bufA.contents);
    float *bp = static_cast<float *>(bufB.contents);
    for (uint32_t i = 0u; i < n; ++i) {
        ap[i] = static_cast<float>((i * 11u + 5u) % 61u) * 0.05f;
        bp[i] = static_cast<float>((i * 13u + 9u) % 53u) * 0.05f;
    }
    float wt[16];
    for (int i = 0; i < 16; ++i) wt[i] = 0.05f * static_cast<float>((i % 5) + 1);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setBuffer:bufA offset:0 atIndex:0];
    [enc setBuffer:bufB offset:0 atIndex:1];
    [enc setBuffer:bufC offset:0 atIndex:2];
    [enc setBytes:wt length:sizeof(wt) atIndex:3];
    [enc setBytes:&nLoop length:sizeof(nLoop) atIndex:4];
    [enc dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (!check_cb(cb, "T4 licm_and_regpressure")) return false;

    const float *cp = static_cast<const float *>(bufC.contents);
    const float s0 = wt[0] + wt[1] + wt[2] + wt[3];
    const float s1 = wt[4] + wt[5] + wt[6] + wt[7];
    const float s2 = wt[8] + wt[9] + wt[10] + wt[11];
    const float s3 = wt[12] + wt[13] + wt[14] + wt[15];
    double maxErr = 0.0;
    for (uint32_t tid = 0u; tid < n; ++tid) {
        float acc0 = ap[tid], acc1 = bp[tid], acc2 = acc0 - acc1, acc3 = acc0 + acc1;
        for (uint32_t k = 0u; k < nLoop; ++k) {
            bool pick = ((k + tid) & 1u) != 0u;
            float t0 = pick ? (acc0 * s0 + s1) : (acc1 * s2 + s3);
            float t1 = pick ? (acc2 * s3 - s0) : (acc3 * s1 - s2);
            acc0 = std::fma(t0, 0.25f, acc1 * 0.5f);
            acc1 = std::fma(t1, 0.25f, acc2 * 0.5f);
            acc2 = std::fma(acc0, 0.125f, acc3 * 0.5f);
            acc3 = std::fma(acc1, 0.125f, acc0 * 0.5f);
        }
        float exp = acc0 + acc1 + acc2 + acc3;
        double e = std::fabs(static_cast<double>(cp[tid]) - static_cast<double>(exp));
        if (e > maxErr) maxErr = e;
    }
    if (maxErr > 1e-4) {
        fprintf(stderr, "[FAIL] T4 licm_and_regpressure maxErr=%g\n", maxErr);
        return false;
    }
    printf("  [PASS] T4 LICM + sink/move high-pressure loop (%u threads, maxErr=%.2e)\n", n, maxErr);
    return true;
}

static bool run_t5_benchmarks(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    id<MTLComputePipelineState> psoF16 = make_pso(dev, lib, @"packed_fp16_fma");
    id<MTLComputePipelineState> psoAt  = make_pso(dev, lib, @"uniform_atomics_test");
    id<MTLComputePipelineState> psoTex = make_pso(dev, lib, @"tex16_filter_cs");
    if (!psoF16 || !psoAt || !psoTex) return false;

    // B1: Packed FP16 ALU throughput (131,072 half4s x 512 iters x 16 FMAs = 2.147 GFLOP FP16).
    {
        const uint32_t n = 131072u;
        const uint32_t iters = 512u;
        struct { uint16_t b[4]; uint16_t c[4]; uint32_t iters; } fp16p{};
        const float bv[4] = {1.0009765625f, 0.9990234375f, 1.001953125f, 0.998046875f};
        const float cv[4] = {0.001953125f, -0.001953125f, 0.00390625f, -0.00390625f};
        for (int k = 0; k < 4; ++k) {
            fp16p.b[k] = f32_to_f16(bv[k]);
            fp16p.c[k] = f32_to_f16(cv[k]);
        }
        fp16p.iters = iters;
        id<MTLBuffer> src = [dev newBufferWithLength:n * 8u options:MTLResourceStorageModeShared];
        id<MTLBuffer> dst = [dev newBufferWithLength:n * 8u options:MTLResourceStorageModeShared];
        memset(src.contents, 0x3C, n * 8u);

        auto run_once = [&]() -> double {
            double t0 = now_ms();
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:psoF16];
            [enc setBuffer:src offset:0 atIndex:0];
            [enc setBuffer:dst offset:0 atIndex:1];
            [enc setBytes:&fp16p length:sizeof(fp16p) atIndex:2];
            [enc dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            double t1 = now_ms();
            return check_cb(cb, "B1 packed_fp16") ? (t1 - t0) : -1.0;
        };
        // Warm up GPU DPM boost clock (~25 ms) so A/B compares ISA throughput rather than idle ramp.
        for (int w = 0; w < 8; ++w) {
            if (run_once() < 0.0) return false;
        }
        std::vector<double> s;
        for (int k = 0; k < 7; ++k) {
            double ms = run_once();
            if (ms < 0.0) return false;
            s.push_back(ms);
        }
        std::sort(s.begin(), s.end());
        // 4 half4 FMAs per iter = 16 half FMAs = 32 FLOPs per iter per thread.
        double flops = static_cast<double>(n) * static_cast<double>(iters) * 32.0;
        double tflops = (flops / (s[3] / 1000.0)) / 1e12;
        printf("  [BENCH] B1 packed_fp16_fma (131K x 512): median=%.2f ms  %.3f TFLOP/s (FP16)\n",
               s[3], tflops);
    }

    // B2: Wavefront uniform atomic throughput (65,536 threads x 32 uniform atomic adds = 2.1M ops).
    {
        const uint32_t nThreads = 65536u;
        const uint32_t nGroups = nThreads / 64u;
        const uint32_t iters = 32u;
        id<MTLBuffer> g0 = [dev newBufferWithLength:16u options:MTLResourceStorageModeShared];
        id<MTLBuffer> g1 = [dev newBufferWithLength:16u options:MTLResourceStorageModeShared];
        id<MTLBuffer> g2 = [dev newBufferWithLength:16u options:MTLResourceStorageModeShared];
        id<MTLBuffer> tk = [dev newBufferWithLength:nThreads * 4u options:MTLResourceStorageModeShared];
        id<MTLBuffer> tg = [dev newBufferWithLength:nGroups * 4u options:MTLResourceStorageModeShared];

        auto run_once = [&]() -> double {
            double t0 = now_ms();
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:psoAt];
            [enc setBuffer:g0 offset:0 atIndex:0];
            [enc setBuffer:g1 offset:0 atIndex:1];
            [enc setBuffer:g2 offset:0 atIndex:2];
            [enc setBuffer:tk offset:0 atIndex:3];
            [enc setBuffer:tg offset:0 atIndex:4];
            [enc setBytes:&iters length:sizeof(iters) atIndex:5];
            [enc dispatchThreadgroups:MTLSizeMake(nGroups, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            double t1 = now_ms();
            return check_cb(cb, "B2 uniform_atomics") ? (t1 - t0) : -1.0;
        };
        if (run_once() < 0.0) return false;
        std::vector<double> s;
        for (int k = 0; k < 5; ++k) {
            double ms = run_once();
            if (ms < 0.0) return false;
            s.push_back(ms);
        }
        std::sort(s.begin(), s.end());
        printf("  [BENCH] B2 uniform_atomics (2.1M global adds): median=%.3f ms\n", s[2]);
    }

    // B3: 1080p half4 5-tap texture filter (D16 sample + v_pk_fma_f16 + D16 write).
    {
        const uint32_t W = 1920u, H = 1080u;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                      width:W
                                                                                     height:H
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> tIn  = [dev newTextureWithDescriptor:td];
        id<MTLTexture> tOut = [dev newTextureWithDescriptor:td];

        auto run_once = [&]() -> double {
            double t0 = now_ms();
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:psoTex];
            [enc setTexture:tIn atIndex:0];
            [enc setTexture:tOut atIndex:1];
            for (int r = 0; r < 4; ++r) {
                [enc dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            }
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            double t1 = now_ms();
            return check_cb(cb, "B3 tex16_1080p") ? (t1 - t0) / 4.0 : -1.0;
        };
        for (int w = 0; w < 4; ++w) {
            if (run_once() < 0.0) return false;
        }
        std::vector<double> s;
        for (int k = 0; k < 7; ++k) {
            double ms = run_once();
            if (ms < 0.0) return false;
            s.push_back(ms);
        }
        std::sort(s.begin(), s.end());
        printf("  [BENCH] B3 1080p RGBA16F 5-tap D16 filter: median=%.3f ms (%.1f FPS)\n",
               s[3], 1000.0 / s[3]);
    }

    return true;
}

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = (argc > 1 && argv[1][0] != '\0')
                                     ? argv[1]
                                     : "build/NinpiaNativeMTLDriver.bundle";
        const std::string hangPre = read_sysctl_str("debug.ninpia_hang_stat");
        const long killsPre = parse_hang_kills(hangPre);

        id<MTLDevice> dev = load_staged_device(bundlePath);
        if (!dev) {
            fprintf(stderr, "[FAIL] Could not load device from %s\n", bundlePath);
            return 1;
        }
        printf("[test_m13b] Device: %s (bundle=%s)\n", dev.name.UTF8String, bundlePath);

        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kM13BSource options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] Metal source compile failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) {
            fprintf(stderr, "[FAIL] newCommandQueue returned nil\n");
            return 1;
        }

        if (!run_t1_packed_alu(dev, q, lib)) return 1;
        if (!run_t2_16bit_tex_image(dev, q, lib)) return 1;
        if (!run_t3_uniform_atomics(dev, q, lib)) return 1;
        if (!run_t4_licm_regpressure(dev, q, lib)) return 1;
        if (!run_t5_benchmarks(dev, q, lib)) return 1;

        const std::string hangPost = read_sysctl_str("debug.ninpia_hang_stat");
        const long killsPost = parse_hang_kills(hangPost);
        const uint32_t faultPost = parse_gcfault_status(read_sysctl_str("debug.ninpia_gcfault_stat"));
        printf("[test_m13b] GPU health: kills=%ld->%ld fault=0x%08x\n", killsPre, killsPost, faultPost);
        if ((killsPre >= 0 && killsPost > killsPre) || faultPost != 0u) {
            fprintf(stderr, "[FAIL] GPU health regression detected!\n");
            return 1;
        }

        printf("PASS: test_m13b_packed_fp16_atomics (T1 packed ALU + T2 D16 tex + T3 uniform atomics + T4 LICM/sink + T5 benchmarks PASS)\n");
        return 0;
    }
}
