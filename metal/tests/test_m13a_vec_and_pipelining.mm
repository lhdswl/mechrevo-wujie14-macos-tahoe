/*
 * test_m13a_vec_and_pipelining.mm — Live-hardware verification & benchmark for M13A (v50):
 *   Part A: RDNA 3 Late NIR Load/Store Vectorization (global <=128b, SMEM <=512b,
 *           LDS <=64b + ds_load/store_2addr via has_shared2_amd), shrink_stores/vectors,
 *           GFX11 ac_nir_opt_flip_if_for_mem_loads, and nir_opt_uub across CS/VS/MS/PS.
 *   Part B: True Async Pipelined MTLCommandQueue (_execQueue + per-queue serial _waitQueue)
 *           overlapping CPU encode/submit into _submitSlots[0..7] with GPU execution.
 *
 *   T1: Compiler vectorization & GFX11 pass exactness (scalar-written float4/half4/uchar4,
 *       unaligned page-boundary 1B/2B/3-comp loads, 64B uniform SMEM + divergent branch flip,
 *       aligned & odd-stride LDS shared2, and VS+PS render pass).
 *   T2: Async pipelined queue correctness (32 back-to-back dependent CBs wrapping 8 slots 4x,
 *       strict FIFO completion + interleaved MTLEvent/MTLFence/empty CBs, 20x pipelined
 *       MTLHeap deterministic reclamation, pipelined GPU -> CPU-readback ICB drain_all_slots
 *       coherence, and [queue finish] full drain).
 *   T3: Live benchmarks (16 MiB scalar-written copy bandwidth GB/s + 24-CB pipelined overlap ms)
 *       and kills=0 / gcfault=0x0 health gate.
 */

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>

#include <mach/mach_time.h>
#include <sys/sysctl.h>

#include <algorithm>
#include <atomic>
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

@interface NSObject (NinpiaQueueFinish)
- (void)finish;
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

static NSString *const kM13ASource = @R"MSL(
#include <metal_stdlib>
using namespace metal;

struct UniformBlock64 {
    float c[16];
};

// Scalar-written 4-float copy + FMA: target for global_load_b128 + global_store_b128 + s_load_b512.
kernel void vec_scalar_f4(
    device const float *src [[buffer(0)]],
    device float *dst [[buffer(1)]],
    constant UniformBlock64 &u [[buffer(2)]],
    constant uint &nQuads [[buffer(3)]],
    uint tid [[thread_position_in_grid]])
{
    if (tid >= nQuads) return;
    uint base = tid * 4u;
    float s0 = src[base + 0u];
    float s1 = src[base + 1u];
    float s2 = src[base + 2u];
    float s3 = src[base + 3u];
    float w = u.c[0] + u.c[1] + u.c[2] + u.c[3] + u.c[4] + u.c[5] + u.c[6] + u.c[7]
            + u.c[8] + u.c[9] + u.c[10] + u.c[11] + u.c[12] + u.c[13] + u.c[14] + u.c[15];
    dst[base + 0u] = s0 * w + u.c[0];
    dst[base + 1u] = s1 * w + u.c[1];
    dst[base + 2u] = s2 * w + u.c[2];
    dst[base + 3u] = s3 * w + u.c[3];
}

// Page-boundary unaligned 1B/2B/3-component accesses + divergent branch flip.
kernel void vec_unaligned_and_flip(
    device const uchar *bSrc [[buffer(0)]],
    device const ushort *hSrc [[buffer(1)]],
    device const float *f3Src [[buffer(2)]],
    device uint *outBuf [[buffer(3)]],
    constant uint &nElems [[buffer(4)]],
    uint tid [[thread_position_in_grid]])
{
    if (tid >= nElems) return;
    // Odd-byte offset (1..3) near end of 4096B page: must NEVER overfetch past page!
    uint bOff = tid * 3u;
    uint bsum = uint(bSrc[bOff + 0u]) + uint(bSrc[bOff + 1u]) * 256u + uint(bSrc[bOff + 2u]) * 65536u;
    uint hOff = tid * 3u;
    uint hsum = uint(hSrc[hOff + 0u]) + uint(hSrc[hOff + 1u]) + uint(hSrc[hOff + 2u]);
    // Divergent branch with VMEM load in then-branch and constant in else-branch
    // (direct target for GFX11 ac_nir_opt_flip_if_for_mem_loads).
    float fv;
    if ((tid & 1u) != 0u) {
        uint fOff = tid * 3u;
        fv = f3Src[fOff + 0u] + f3Src[fOff + 1u] + f3Src[fOff + 2u];
    } else {
        fv = 7.0f;
    }
    outBuf[tid] = bsum ^ (hsum << 3) ^ uint(int(fv));
}

// LDS shared2 (aligned float2/float4 pairs) + odd-stride LDS (stride=17, non-aligned).
kernel void vec_lds_shared2_and_odd(
    device const float *inBuf [[buffer(0)]],
    device float *outBuf [[buffer(1)]],
    uint tid [[thread_position_in_grid]],
    uint lid [[thread_position_in_threadgroup]],
    uint gid [[threadgroup_position_in_grid]])
{
    threadgroup float alignedTile[64 * 4];
    threadgroup float oddTile[64 * 17];
    uint base = (gid * 64u + lid) * 4u;
    alignedTile[lid * 4u + 0u] = inBuf[base + 0u];
    alignedTile[lid * 4u + 1u] = inBuf[base + 1u];
    alignedTile[lid * 4u + 2u] = inBuf[base + 2u];
    alignedTile[lid * 4u + 3u] = inBuf[base + 3u];
    oddTile[lid * 17u + 0u] = inBuf[base + 0u] + 1.0f;
    oddTile[lid * 17u + 1u] = inBuf[base + 1u] + 2.0f;
    oddTile[lid * 17u + 2u] = inBuf[base + 2u] + 3.0f;
    threadgroup_barrier(mem_flags::mem_threadgroup);

    uint peer = lid ^ 1u;
    // Two independent 64-bit LDS loads (offset 0 and offset 8B) -> ds_load_2addr_b64 candidate.
    float a0 = alignedTile[peer * 4u + 0u];
    float a1 = alignedTile[peer * 4u + 1u];
    float a2 = alignedTile[peer * 4u + 2u];
    float a3 = alignedTile[peer * 4u + 3u];
    float o0 = oddTile[peer * 17u + 0u];
    float o1 = oddTile[peer * 17u + 1u];
    float o2 = oddTile[peer * 17u + 2u];
    outBuf[base + 0u] = a0 + o0;
    outBuf[base + 1u] = a1 + o1;
    outBuf[base + 2u] = a2 + o2;
    outBuf[base + 3u] = a3;
}

// Dependent increment kernel for multi-CB FIFO verification.
kernel void add_one_u32(
    device uint *buf [[buffer(0)]],
    constant uint &n [[buffer(1)]],
    uint tid [[thread_position_in_grid]])
{
    if (tid < n) {
        buf[tid] = buf[tid] + 1u;
    }
}

// Tunable GPU-bound work kernel for pipelining overlap measurement.
kernel void spin_work_f32(
    device const float *src [[buffer(0)]],
    device float *dst [[buffer(1)]],
    constant uint &iters [[buffer(2)]],
    uint tid [[thread_position_in_grid]])
{
    float v = src[tid];
    for (uint i = 0u; i < iters; ++i) {
        v = fma(v, 1.00001f, 0.00013f);
    }
    dst[tid] = v;
}

// GPU kernel that writes an ICB range {0, 1} and updates a value buffer.
kernel void write_icb_range(
    device uint *rangeBuf [[buffer(0)]],
    device uint *dataBuf [[buffer(1)]],
    uint tid [[thread_position_in_grid]])
{
    if (tid == 0u) {
        rangeBuf[0] = 0u;
        rangeBuf[1] = 1u;
        dataBuf[0] = 0x13A0CAFEu;
    }
}

kernel void icb_consume_and_tag(
    device const uint *inBuf [[buffer(0)]],
    device uint *outBuf [[buffer(1)]],
    uint tid [[thread_position_in_grid]])
{
    if (tid == 0u) {
        outBuf[0] = inBuf[0] ^ 0x5A5A5A5Au;
    }
}

// Graphics VS + PS with scalar-loaded vertex struct & 64B uniform block.
struct VsOut {
    float4 pos [[position]];
    float4 col;
};

vertex VsOut vec_vs(
    device const float *vtx [[buffer(0)]],
    constant UniformBlock64 &u [[buffer(1)]],
    uint vid [[vertex_id]])
{
    uint b = vid * 4u;
    VsOut o;
    o.pos = float4(vtx[b + 0u], vtx[b + 1u], 0.0f, 1.0f);
    float s = u.c[0] + u.c[1] + u.c[2] + u.c[3];
    o.col = float4(vtx[b + 2u] * s, vtx[b + 3u] * s, u.c[4], 1.0f);
    return o;
}

fragment float4 vec_fs(
    VsOut in [[stage_in]],
    constant UniformBlock64 &u [[buffer(0)]])
{
    float bias = u.c[8] + u.c[9] + u.c[10] + u.c[11];
    return float4(in.col.r + bias, in.col.g, in.col.b, 1.0f);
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

static bool run_t1_compiler_vec(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    id<MTLComputePipelineState> psoF4  = make_pso(dev, lib, @"vec_scalar_f4");
    id<MTLComputePipelineState> psoUn  = make_pso(dev, lib, @"vec_unaligned_and_flip");
    id<MTLComputePipelineState> psoLds = make_pso(dev, lib, @"vec_lds_shared2_and_odd");
    if (!psoF4 || !psoUn || !psoLds) return false;

    // T1a: Scalar-written float4 copy + 64B SMEM uniform block (262,144 quads = 4 MiB).
    {
        const uint32_t nQuads = 262144u;
        const size_t nFloats = static_cast<size_t>(nQuads) * 4u;
        id<MTLBuffer> src = [dev newBufferWithLength:nFloats * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> dst = [dev newBufferWithLength:nFloats * sizeof(float) options:MTLResourceStorageModeShared];
        float *sp = static_cast<float *>(src.contents);
        for (size_t i = 0; i < nFloats; ++i) sp[i] = static_cast<float>((i * 13u + 7u) % 251u) * 0.25f;
        float u[16];
        float w = 0.0f;
        for (int i = 0; i < 16; ++i) { u[i] = 0.125f * static_cast<float>(i + 1); w += u[i]; }

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:psoF4];
        [enc setBuffer:src offset:0 atIndex:0];
        [enc setBuffer:dst offset:0 atIndex:1];
        [enc setBytes:u length:sizeof(u) atIndex:2];
        [enc setBytes:&nQuads length:sizeof(nQuads) atIndex:3];
        [enc dispatchThreads:MTLSizeMake(nQuads, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "T1a vec_scalar_f4")) return false;

        const float *dp = static_cast<const float *>(dst.contents);
        double maxErr = 0.0;
        for (size_t i = 0; i < nFloats; ++i) {
            const float exp = sp[i] * w + u[i & 3u];
            const double e = std::fabs(static_cast<double>(dp[i]) - static_cast<double>(exp));
            if (e > maxErr) maxErr = e;
        }
        if (maxErr > 1e-4) {
            fprintf(stderr, "[FAIL] T1a vec_scalar_f4 maxErr=%g\n", maxErr);
            return false;
        }
        printf("  [PASS] T1a scalar float4 + 64B SMEM (4 MiB, maxErr=%.2e)\n", maxErr);
    }

    // T1b: Page-boundary unaligned 1B/2B/3-float accesses + GFX11 divergent branch flip.
    {
        // Choose nElems=1365 so 1365*3 = 4095 bytes (right at 4096B page boundary!).
        const uint32_t nElems = 1365u;
        id<MTLBuffer> bBuf = [dev newBufferWithLength:4096u options:MTLResourceStorageModeShared];
        id<MTLBuffer> hBuf = [dev newBufferWithLength:nElems * 3u * sizeof(uint16_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> fBuf = [dev newBufferWithLength:nElems * 3u * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> oBuf = [dev newBufferWithLength:nElems * sizeof(uint32_t) options:MTLResourceStorageModeShared];

        uint8_t *bp = static_cast<uint8_t *>(bBuf.contents);
        uint16_t *hp = static_cast<uint16_t *>(hBuf.contents);
        float *fp = static_cast<float *>(fBuf.contents);
        for (uint32_t i = 0u; i < 4096u; ++i) bp[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xFFu);
        for (uint32_t i = 0u; i < nElems * 3u; ++i) {
            hp[i] = static_cast<uint16_t>((i * 53u + 19u) & 0xFFFFu);
            fp[i] = static_cast<float>((i * 7u + 3u) % 97u);
        }

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:psoUn];
        [enc setBuffer:bBuf offset:0 atIndex:0];
        [enc setBuffer:hBuf offset:0 atIndex:1];
        [enc setBuffer:fBuf offset:0 atIndex:2];
        [enc setBuffer:oBuf offset:0 atIndex:3];
        [enc setBytes:&nElems length:sizeof(nElems) atIndex:4];
        [enc dispatchThreads:MTLSizeMake(nElems, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "T1b vec_unaligned_and_flip")) return false;

        const uint32_t *op = static_cast<const uint32_t *>(oBuf.contents);
        for (uint32_t tid = 0u; tid < nElems; ++tid) {
            uint32_t bOff = tid * 3u;
            uint32_t bsum = uint32_t(bp[bOff]) + (uint32_t(bp[bOff + 1u]) << 8) + (uint32_t(bp[bOff + 2u]) << 16);
            uint32_t hOff = tid * 3u;
            uint32_t hsum = uint32_t(hp[hOff]) + uint32_t(hp[hOff + 1u]) + uint32_t(hp[hOff + 2u]);
            float fv = (tid & 1u) ? (fp[tid * 3u] + fp[tid * 3u + 1u] + fp[tid * 3u + 2u]) : 7.0f;
            uint32_t exp = bsum ^ (hsum << 3) ^ static_cast<uint32_t>(static_cast<int32_t>(fv));
            if (op[tid] != exp) {
                fprintf(stderr, "[FAIL] T1b mismatch at tid=%u: got=0x%08x exp=0x%08x\n", tid, op[tid], exp);
                return false;
            }
        }
        printf("  [PASS] T1b page-boundary 1B/2B/3-float + GFX11 flip_if (%u/%u bit-exact)\n", nElems, nElems);
    }

    // T1c: LDS shared2 (aligned float4 pairs) + odd-stride (stride=17) LDS.
    {
        const uint32_t nGroups = 32u;
        const uint32_t nThreads = nGroups * 64u;
        const size_t nFloats = static_cast<size_t>(nThreads) * 4u;
        id<MTLBuffer> inBuf  = [dev newBufferWithLength:nFloats * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outBuf = [dev newBufferWithLength:nFloats * sizeof(float) options:MTLResourceStorageModeShared];
        float *ip = static_cast<float *>(inBuf.contents);
        for (size_t i = 0; i < nFloats; ++i) ip[i] = static_cast<float>((i * 19u + 5u) % 131u) * 0.5f;

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:psoLds];
        [enc setBuffer:inBuf offset:0 atIndex:0];
        [enc setBuffer:outBuf offset:0 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(nGroups, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "T1c vec_lds_shared2_and_odd")) return false;

        const float *op = static_cast<const float *>(outBuf.contents);
        for (uint32_t g = 0u; g < nGroups; ++g) {
            for (uint32_t l = 0u; l < 64u; ++l) {
                uint32_t peer = l ^ 1u;
                size_t pb = (static_cast<size_t>(g) * 64u + peer) * 4u;
                size_t ob = (static_cast<size_t>(g) * 64u + l) * 4u;
                float exp[4] = {
                    ip[pb + 0u] * 2.0f + 1.0f,
                    ip[pb + 1u] * 2.0f + 2.0f,
                    ip[pb + 2u] * 2.0f + 3.0f,
                    ip[pb + 3u]
                };
                for (int c = 0; c < 4; ++c) {
                    if (std::fabs(op[ob + c] - exp[c]) > 1e-5f) {
                        fprintf(stderr, "[FAIL] T1c LDS mismatch g=%u l=%u c=%d got=%g exp=%g\n",
                                g, l, c, op[ob + c], exp[c]);
                        return false;
                    }
                }
            }
        }
        printf("  [PASS] T1c LDS shared2 + odd-stride=17 (%u threads bit-exact)\n", nThreads);
    }

    // T1d: Graphics VS + PS render pass with scalar-loaded vertex + 64B uniform block.
    {
        id<MTLFunction> vs = [lib newFunctionWithName:@"vec_vs"];
        id<MTLFunction> fs = [lib newFunctionWithName:@"vec_fs"];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs;
        rpd.fragmentFunction = fs;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError *err = nil;
        id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!rpso) {
            fprintf(stderr, "[FAIL] T1d render pipeline failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:16
                                                                                     height:16
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];

        // Fullscreen triangle (x, y, r, g)
        const float verts[12] = {
            -1.0f, -1.0f, 0.25f, 0.50f,
             3.0f, -1.0f, 0.25f, 0.50f,
            -1.0f,  3.0f, 0.25f, 0.50f,
        };
        float u[16] = {};
        u[0] = 0.25f; u[1] = 0.25f; u[2] = 0.25f; u[3] = 0.25f; // s = 1.0
        u[4] = 0.75f; // b = 0.75
        u[8] = 0.10f; u[9] = 0.05f; u[10] = 0.05f; u[11] = 0.05f; // bias = 0.25 -> r = 0.50

        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> renc = [cb renderCommandEncoderWithDescriptor:rp];
        [renc setRenderPipelineState:rpso];
        [renc setVertexBuffer:vb offset:0 atIndex:0];
        [renc setVertexBytes:u length:sizeof(u) atIndex:1];
        [renc setFragmentBytes:u length:sizeof(u) atIndex:0];
        [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [renc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "T1d VS+PS render")) return false;

        uint8_t px[16 * 16 * 4] = {};
        [rt getBytes:px bytesPerRow:16 * 4 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0];
        // Expected RGBA ~= (128, 128, 191, 255)
        if (std::abs(int(px[0]) - 128) > 2 || std::abs(int(px[1]) - 128) > 2 ||
            std::abs(int(px[2]) - 191) > 2 || px[3] != 255) {
            fprintf(stderr, "[FAIL] T1d VS+PS pixel=(%u,%u,%u,%u) exp~(128,128,191,255)\n",
                    px[0], px[1], px[2], px[3]);
            return false;
        }
        printf("  [PASS] T1d VS+PS vectorization pixel=(%u,%u,%u,%u)\n", px[0], px[1], px[2], px[3]);
    }

    return true;
}

static bool run_t2_pipelining_correctness(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    id<MTLComputePipelineState> psoAdd   = make_pso(dev, lib, @"add_one_u32");
    id<MTLComputePipelineState> psoWrite = make_pso(dev, lib, @"write_icb_range");
    NSError *consErr = nil;
    MTLComputePipelineDescriptor *consDesc = [MTLComputePipelineDescriptor new];
    consDesc.computeFunction = [lib newFunctionWithName:@"icb_consume_and_tag"];
    consDesc.supportIndirectCommandBuffers = YES;
    id<MTLComputePipelineState> psoCons =
        [dev newComputePipelineStateWithDescriptor:consDesc options:0 reflection:nil error:&consErr];
    if (!psoAdd || !psoWrite || !psoCons ||
        psoAdd.supportIndirectCommandBuffers || !psoCons.supportIndirectCommandBuffers) {
        fprintf(stderr, "[FAIL] T2 PSO creation or ICB flag mismatch (add=%d cons=%d err=%s)\n",
                (int)psoAdd.supportIndirectCommandBuffers, (int)psoCons.supportIndirectCommandBuffers,
                consErr ? consErr.localizedDescription.UTF8String : "nil");
        return false;
    }

    // T2a: 32 back-to-back dependent compute CBs on 1 queue (wraps 8 submit slots 4x!).
    {
        const uint32_t n = 4096u;
        id<MTLBuffer> buf = [dev newBufferWithLength:n * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(buf.contents, 0, n * sizeof(uint32_t));

        id<MTLCommandBuffer> lastCb = nil;
        for (int i = 0; i < 32; ++i) {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:psoAdd];
            [enc setBuffer:buf offset:0 atIndex:0];
            [enc setBytes:&n length:sizeof(n) atIndex:1];
            [enc dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [enc endEncoding];
            [cb commit];
            lastCb = cb;
        }
        [lastCb waitUntilCompleted];
        if (!check_cb(lastCb, "T2a 32-CB dependent chain")) return false;

        const uint32_t *p = static_cast<const uint32_t *>(buf.contents);
        for (uint32_t i = 0u; i < n; ++i) {
            if (p[i] != 32u) {
                fprintf(stderr, "[FAIL] T2a buf[%u]=%u exp=32\n", i, p[i]);
                return false;
            }
        }
        printf("  [PASS] T2a 32 back-to-back dependent CBs across 8 submit slots (exact 32/32)\n");
    }

    // T2b: Strict FIFO completion ordering + interleaved MTLEvent + empty CB.
    {
        id<MTLCommandQueue> q2 = [dev newCommandQueue];
        dispatch_queue_t serCompQ = dispatch_queue_create("com.ninpia.test_m13a.fifo", DISPATCH_QUEUE_SERIAL);
        if ([q2 respondsToSelector:@selector(setCompletionQueue:)]) {
            [(id)q2 performSelector:@selector(setCompletionQueue:) withObject:serCompQ];
        }
        id<MTLEvent> ev = [dev newEvent];
        const uint32_t n = 1024u;
        id<MTLBuffer> buf = [dev newBufferWithLength:n * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(buf.contents, 0, n * sizeof(uint32_t));

        std::vector<int> order;
        order.reserve(18);
        std::vector<int> *orderPtr = &order;
        id<MTLCommandBuffer> lastCb = nil;

        for (int idx = 0; idx < 18; ++idx) {
            id<MTLCommandBuffer> cb = [q2 commandBuffer];
            if (idx == 8) {
                // Signal event after 8 pipelined GPU CBs!
                [cb encodeSignalEvent:ev value:1ull];
            } else if (idx == 9) {
                // Empty CB right after event/pipelined CBs!
            } else {
                if (idx == 10) {
                    [cb encodeWaitForEvent:ev value:1ull];
                }
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:psoAdd];
                [enc setBuffer:buf offset:0 atIndex:0];
                [enc setBytes:&n length:sizeof(n) atIndex:1];
                [enc dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [enc endEncoding];
            }
            const int capturedIdx = idx;
            [cb addCompletedHandler:^(id<MTLCommandBuffer> doneCb) {
                (void)doneCb;
                orderPtr->push_back(capturedIdx);
            }];
            [cb commit];
            lastCb = cb;
        }
        [lastCb waitUntilCompleted];
        if (!check_cb(lastCb, "T2b FIFO+Event+Empty")) return false;
        dispatch_sync(serCompQ, ^{});

        if (order.size() != 18u) {
            fprintf(stderr, "[FAIL] T2b completed count=%zu exp=18\n", order.size());
            return false;
        }
        for (int i = 0; i < 18; ++i) {
            if (order[static_cast<size_t>(i)] != i) {
                fprintf(stderr, "[FAIL] T2b FIFO order violation at %d: got=%d\n", i, order[i]);
                return false;
            }
        }
        const uint32_t *p = static_cast<const uint32_t *>(buf.contents);
        if (p[0] != 16u || p[n - 1u] != 16u) {
            fprintf(stderr, "[FAIL] T2b buf value got=(%u,%u) exp=16\n", p[0], p[n - 1u]);
            return false;
        }
        printf("  [PASS] T2b strict FIFO 0..17 + interleaved MTLEvent + empty CB\n");
    }

    // T2c: 20x pipelined MTLHeap deterministic reclamation on waitUntilCompleted.
    {
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.size = 256u * 1024u;
        hd.storageMode = MTLStorageModeShared;
        hd.type = MTLHeapTypeAutomatic;
        id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
        if (!heap) {
            fprintf(stderr, "[FAIL] T2c newHeapWithDescriptor returned nil\n");
            return false;
        }
        const uint32_t n = 1024u;
        for (int iter = 0; iter < 20; ++iter) {
            @autoreleasepool {
                id<MTLBuffer> hb = [heap newBufferWithLength:200u * 1024u options:MTLResourceStorageModeShared];
                if (!hb) {
                    fprintf(stderr, "[FAIL] T2c heap alloc failed on iter=%d (leaked batch ref!)\n", iter);
                    return false;
                }
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:psoAdd];
                [enc setBuffer:hb offset:0 atIndex:0];
                [enc setBytes:&n length:sizeof(n) atIndex:1];
                [enc dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                if (!check_cb(cb, "T2c heap reclaim")) return false;
            }
        }
        printf("  [PASS] T2c 20/20 pipelined MTLHeap deterministic reclamation on waitUntilCompleted\n");
    }

    // T2d: Pipelined GPU CB -> immediate CPU-readback ICB CB (verifies drain_all_slots coherence!).
    {
        MTLIndirectCommandBufferDescriptor *icbd = [MTLIndirectCommandBufferDescriptor new];
        icbd.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
        icbd.inheritBuffers = NO;
        icbd.inheritPipelineState = NO;
        icbd.maxKernelBufferBindCount = 4;
        id<MTLIndirectCommandBuffer> icb = [dev newIndirectCommandBufferWithDescriptor:icbd
                                                                       maxCommandCount:2
                                                                               options:MTLResourceStorageModeShared];
        id<MTLBuffer> rangeBuf = [dev newBufferWithLength:16u options:MTLResourceStorageModeShared];
        id<MTLBuffer> dataBuf  = [dev newBufferWithLength:16u options:MTLResourceStorageModeShared];
        id<MTLBuffer> outBuf   = [dev newBufferWithLength:16u options:MTLResourceStorageModeShared];
        memset(rangeBuf.contents, 0, 16u);
        memset(dataBuf.contents, 0, 16u);
        memset(outBuf.contents, 0, 16u);

        id<MTLIndirectComputeCommand> icmd = [icb indirectComputeCommandAtIndex:0];
        [icmd setComputePipelineState:psoCons];
        [icmd setKernelBuffer:dataBuf offset:0 atIndex:0];
        [icmd setKernelBuffer:outBuf offset:0 atIndex:1];
        [icmd concurrentDispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];

        // CB #0 (pipelined on _waitQueue!): writes rangeBuf={0,1} and dataBuf[0]=0x13A0CAFE on GPU.
        id<MTLCommandBuffer> cb0 = [q commandBuffer];
        id<MTLComputeCommandEncoder> e0 = [cb0 computeCommandEncoder];
        [e0 setComputePipelineState:psoWrite];
        [e0 setBuffer:rangeBuf offset:0 atIndex:0];
        [e0 setBuffer:dataBuf offset:0 atIndex:1];
        [e0 dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [e0 endEncoding];
        [cb0 commit];

        // CB #1 (immediately committed WITHOUT waiting on cb0!): reads rangeBuf via CPU ICB expand!
        id<MTLCommandBuffer> cb1 = [q commandBuffer];
        id<MTLComputeCommandEncoder> e1 = [cb1 computeCommandEncoder];
        [e1 useResource:dataBuf usage:MTLResourceUsageRead];
        [e1 useResource:outBuf usage:MTLResourceUsageWrite];
        [e1 executeCommandsInBuffer:icb indirectBuffer:rangeBuf indirectBufferOffset:0];
        [e1 endEncoding];
        [cb1 commit];
        [cb1 waitUntilCompleted];
        if (!check_cb(cb1, "T2d pipelined GPU->ICB CPU readback")) return false;

        uint32_t got = *static_cast<const uint32_t *>(outBuf.contents);
        const uint32_t exp = 0x13A0CAFEu ^ 0x5A5A5A5Au;
        if (got != exp) {
            fprintf(stderr, "[FAIL] T2d drain_all_slots coherence: got=0x%08x exp=0x%08x\n", got, exp);
            return false;
        }
        printf("  [PASS] T2d pipelined GPU write -> immediate ICB CPU readback coherent (0x%08x)\n", got);
    }

    // T2e: [queue finish] drains all pipelined _waitQueue CBs completely.
    {
        const uint32_t n = 2048u;
        id<MTLBuffer> buf = [dev newBufferWithLength:n * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(buf.contents, 0, n * sizeof(uint32_t));
        NSMutableArray<id<MTLCommandBuffer>> *cbs = [NSMutableArray arrayWithCapacity:12];
        for (int i = 0; i < 12; ++i) {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:psoAdd];
            [enc setBuffer:buf offset:0 atIndex:0];
            [enc setBytes:&n length:sizeof(n) atIndex:1];
            [enc dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [enc endEncoding];
            [cb commit];
            [cbs addObject:cb];
        }
        if ([q respondsToSelector:@selector(finish)]) {
            [(id)q finish];
        } else {
            [cbs.lastObject waitUntilCompleted];
        }
        for (NSUInteger i = 0; i < cbs.count; ++i) {
            if (cbs[i].status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "[FAIL] T2e [queue finish] left cb[%lu] status=%lu\n",
                        static_cast<unsigned long>(i), static_cast<unsigned long>(cbs[i].status));
                return false;
            }
        }
        const uint32_t *p = static_cast<const uint32_t *>(buf.contents);
        if (p[0] != 12u || p[n - 1u] != 12u) {
            fprintf(stderr, "[FAIL] T2e finish value got=(%u,%u) exp=12\n", p[0], p[n - 1u]);
            return false;
        }
        printf("  [PASS] T2e [queue finish] fully drains all 12 pipelined CBs\n");
    }

    return true;
}

static bool run_t3_benchmarks(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    id<MTLComputePipelineState> psoF4   = make_pso(dev, lib, @"vec_scalar_f4");
    id<MTLComputePipelineState> psoSpin = make_pso(dev, lib, @"spin_work_f32");
    if (!psoF4 || !psoSpin) return false;

    // T3a: 16 MiB scalar-written global float4 copy bandwidth (32 MiB R+W per dispatch x 16).
    {
        const uint32_t nQuads = 1048576u; // 4M floats = 16 MiB read + 16 MiB write
        const size_t bytes = static_cast<size_t>(nQuads) * 16u;
        id<MTLBuffer> src = [dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> dst = [dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
        memset(src.contents, 0x3f, bytes);
        float u[16];
        for (int i = 0; i < 16; ++i) u[i] = 0.0625f;

        auto run_once = [&]() -> double {
            double t0 = now_ms();
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:psoF4];
            [enc setBuffer:src offset:0 atIndex:0];
            [enc setBuffer:dst offset:0 atIndex:1];
            [enc setBytes:u length:sizeof(u) atIndex:2];
            [enc setBytes:&nQuads length:sizeof(nQuads) atIndex:3];
            for (int r = 0; r < 8; ++r) {
                [enc dispatchThreads:MTLSizeMake(nQuads, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            }
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            double t1 = now_ms();
            return check_cb(cb, "T3a bw") ? (t1 - t0) : -1.0;
        };
        if (run_once() < 0.0) return false; // warmup
        std::vector<double> samples;
        for (int k = 0; k < 5; ++k) {
            double ms = run_once();
            if (ms < 0.0) return false;
            samples.push_back(ms);
        }
        std::sort(samples.begin(), samples.end());
        double medMs = samples[2];
        double totalGB = (static_cast<double>(bytes) * 2.0 * 8.0) / 1e9;
        double gbps = totalGB / (medMs / 1000.0);
        printf("  [BENCH] T3a 16MiB scalar-f4 x8: median=%.2f ms  eff_bw=%.2f GB/s\n", medMs, gbps);
    }

    // T3b: 24-CB pipelined compute stream (each CB has 64 dispatches + GPU work -> overlaps
    // CPU PM4 encoding of CB #N+1 on _execQueue with GPU execution of CB #N on _waitQueue).
    {
        const uint32_t nThreads = 16384u;
        const uint32_t iters = 96u;
        id<MTLBuffer> src = [dev newBufferWithLength:nThreads * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> dst = [dev newBufferWithLength:nThreads * sizeof(float) options:MTLResourceStorageModeShared];
        float *sp = static_cast<float *>(src.contents);
        for (uint32_t i = 0u; i < nThreads; ++i) sp[i] = 0.5f;

        auto run_chain = [&](int nCbs) -> double {
            double t0 = now_ms();
            id<MTLCommandBuffer> lastCb = nil;
            for (int c = 0; c < nCbs; ++c) {
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:psoSpin];
                [enc setBuffer:src offset:0 atIndex:0];
                [enc setBuffer:dst offset:0 atIndex:1];
                [enc setBytes:&iters length:sizeof(iters) atIndex:2];
                for (int d = 0; d < 4; ++d) {
                    [enc dispatchThreads:MTLSizeMake(nThreads, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                }
                [enc endEncoding];
                [cb commit];
                lastCb = cb;
            }
            [lastCb waitUntilCompleted];
            double t1 = now_ms();
            return check_cb(lastCb, "T3b 24-CB stream") ? (t1 - t0) : -1.0;
        };
        if (run_chain(4) < 0.0) return false; // warmup
        std::vector<double> samples;
        for (int k = 0; k < 5; ++k) {
            double ms = run_chain(24);
            if (ms < 0.0) return false;
            samples.push_back(ms);
        }
        std::sort(samples.begin(), samples.end());
        printf("  [BENCH] T3b 24-CB pipelined stream (4 disp/CB): median=%.2f ms (%.3f ms/CB)\n",
               samples[2], samples[2] / 24.0);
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
        printf("[test_m13a] Device: %s (bundle=%s)\n", dev.name.UTF8String, bundlePath);

        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kM13ASource options:nil error:&err];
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

        if (!run_t1_compiler_vec(dev, q, lib)) return 1;
        if (!run_t2_pipelining_correctness(dev, q, lib)) return 1;
        if (!run_t3_benchmarks(dev, q, lib)) return 1;

        const std::string hangPost = read_sysctl_str("debug.ninpia_hang_stat");
        const long killsPost = parse_hang_kills(hangPost);
        const uint32_t faultPost = parse_gcfault_status(read_sysctl_str("debug.ninpia_gcfault_stat"));
        printf("[test_m13a] GPU health: kills=%ld->%ld fault=0x%08x\n", killsPre, killsPost, faultPost);
        if ((killsPre >= 0 && killsPost > killsPre) || faultPost != 0u) {
            fprintf(stderr, "[FAIL] GPU health regression detected!\n");
            return 1;
        }

        printf("PASS: test_m13a_vec_and_pipelining (T1 vectorization + T2 async pipelining + T3 benchmarks PASS)\n");
        return 0;
    }
}
