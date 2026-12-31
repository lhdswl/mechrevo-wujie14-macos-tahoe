/*
 * test_m14b_compute_tuning.mm — Live Radeon 780M (GFX11.0.3) correctness & A/B
 * verification suite for NinpiaMetal M14B (v56):
 *   T1: Exact constant [[threads_per_threadgroup]] / [[threads_per_grid]] specialization
 *       (partial_tg=false on dispatchThreadgroups & exact-multiple dispatchThreads,
 *       partial_tg=true on non-multiple dispatchThreads edge truncation)
 *   T2: Real MTLDispatchTypeConcurrent encoder (dispatchType API, concurrent overlap,
 *       explicit memoryBarrierWithScope: visibility, and serial vs concurrent timing)
 *   T3: Live GPU benchmarks matching Geekbench 7.1.0 hot compute patterns
 *       (B1: FP32 LDS tiled GEMM [gemm_block_size], B2: N-body particle reduction,
 *        B3: divergent high-VGPR BVH ray-AABB+tri, B4: bandwidth-bound Jacobi pressure,
 *        B5: VALU-heavy RGB demosaic+3x3 CCM, B6: zero-LDS barrier WGP kernel)
 */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mach/mach_time.h>
#include <sys/sysctl.h>
#include <vector>

@interface NSObject (NinpiaMTLDeviceLoader)
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
@end

static id<MTLDevice> load_staged_device(const char *bundlePath) {
    NSBundle *b = [NSBundle bundleWithPath:[NSString stringWithUTF8String:bundlePath]];
    if (!b) return nil;
    NSError *err = nil;
    if (![b loadAndReturnError:&err]) {
        fprintf(stderr, "FAIL: NSBundle load failed: %s\n",
                err ? err.localizedDescription.UTF8String : "nil");
        return nil;
    }
    Class cls = [b principalClass] ?: NSClassFromString(@"NinpiaMTLDevice");
    if (!cls) return nil;
    io_iterator_t it = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOAccelerator"), &it) != KERN_SUCCESS ||
        it == IO_OBJECT_NULL) return nil;
    io_service_t svc = IOIteratorNext(it);
    IOObjectRelease(it);
    if (svc == IO_OBJECT_NULL) return nil;
    id<MTLDevice> dev = [[cls alloc] initWithAcceleratorPort:svc];
    IOObjectRelease(svc);
    return dev;
}

static double now_ms() {
    static mach_timebase_info_data_t tb{};
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * (double)tb.numer / (double)tb.denom / 1e6;
}

static uint32_t read_hang_kills() {
    char buf[512]{};
    size_t sz = sizeof(buf) - 1;
    if (sysctlbyname("debug.ninpia_hang_stat", buf, &sz, nullptr, 0) != 0) return 0u;
    const char *p = strstr(buf, "kills=");
    return p ? (uint32_t)strtoul(p + 6, nullptr, 10) : 0u;
}

static uint32_t read_gcfault_status() {
    char buf[512]{};
    size_t sz = sizeof(buf) - 1;
    if (sysctlbyname("debug.ninpia_gcfault_stat", buf, &sz, nullptr, 0) != 0) return 0u;
    const char *p = strstr(buf, "STATUS ");
    return p ? (uint32_t)strtoul(p + 7, nullptr, 16) : 0u;
}

static uint32_t read_gfxclk() {
    uint32_t v = 0;
    size_t sz = sizeof(v);
    (void)sysctlbyname("debug.ninpia_pm_gfxclk", &v, &sz, nullptr, 0);
    return v;
}

static NSString *const kM14BSrc = @R"MSL(
#include <metal_stdlib>
using namespace metal;

/* T1: Verify [[threads_per_threadgroup]] and [[threads_per_grid]] for both
 * exact-multiple (partial_tg=false) and non-multiple edge threadgroups (partial_tg=true). */
kernel void t1_tg_grid_probe(device uint4 *out [[buffer(0)]],
                             constant uint2 &dims [[buffer(1)]],
                             uint2 gid [[thread_position_in_grid]],
                             uint2 tgsz [[threads_per_threadgroup]],
                             uint2 grsz [[threads_per_grid]]) {
    if (gid.x >= dims.x || gid.y >= dims.y) return;
    out[gid.y * dims.x + gid.x] = uint4(tgsz.x, tgsz.y, grsz.x, grsz.y);
}

/* T2: Concurrent dispatch independent slices + explicit barrier reducer. */
kernel void t2_fill_slice(device uint *buf [[buffer(0)]],
                          constant uint &sliceIdx [[buffer(1)]],
                          constant uint &sliceLen [[buffer(2)]],
                          uint tid [[thread_position_in_grid]]) {
    if (tid >= sliceLen) return;
    uint x = tid * 1664525u + sliceIdx * 1013904223u + 7u;
    for (uint i = 0; i < 64u; ++i) {
        x = x * 1664525u + 1013904223u;
    }
    buf[sliceIdx * sliceLen + tid] = (x & 0xFFFFu) ^ (sliceIdx + 1u);
}

kernel void t2_reduce_slices(const device uint *buf [[buffer(0)]],
                             device uint *out [[buffer(1)]],
                             constant uint &numSlices [[buffer(2)]],
                             constant uint &sliceLen [[buffer(3)]],
                             uint tid [[thread_position_in_grid]]) {
    if (tid >= sliceLen) return;
    uint acc = 0u;
    for (uint s = 0; s < numSlices; ++s) {
        acc ^= buf[s * sliceLen + tid];
    }
    out[tid] = acc;
}

/* B1: Exact Geekbench 7.1.0 gemm_block_size structure (WPT_Y=8, dynamic threadgroup float*). */
#define WPT_Y 8
kernel void b1_gemm_block_size(constant uint &m [[buffer(0)]],
                               constant uint &n [[buffer(1)]],
                               constant uint &k [[buffer(2)]],
                               const device float *a [[buffer(3)]],
                               const device float *b [[buffer(4)]],
                               device float *c [[buffer(5)]],
                               threadgroup float *s_a [[threadgroup(0)]],
                               threadgroup float *s_b [[threadgroup(1)]],
                               uint2 local_id [[thread_position_in_threadgroup]],
                               uint2 local_size [[threads_per_threadgroup]],
                               uint2 gid [[thread_position_in_grid]]) {
    const uint2 local_idx = uint2(local_id.x, local_id.y * WPT_Y);
    const uint2 global_idx = uint2(gid.x, gid.y * WPT_Y);
    const uint tile_size = local_size.x;
    const uint num_sub = (k + tile_size - 1u) / tile_size;

    float c_sum[WPT_Y] = {0.0f};
    for (uint i = 0; i < num_sub; ++i) {
        for (uint j = 0; j < WPT_Y; ++j) {
            s_a[local_idx.x + (local_idx.y + j) * tile_size] =
                a[(global_idx.y + j) * k + i * tile_size + local_idx.x];
        }
        for (uint j = 0; j < WPT_Y; ++j) {
            s_b[local_idx.x + (local_idx.y + j) * tile_size] =
                b[(tile_size * i + local_idx.y + j) * n + global_idx.x];
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for (uint b_row = 0; b_row < tile_size; ++b_row) {
            for (uint l = 0; l < WPT_Y; ++l) {
                c_sum[l] += s_a[(local_idx.y + l) * tile_size + b_row] *
                            s_b[b_row * tile_size + local_idx.x];
            }
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    for (uint j = 0; j < WPT_Y; ++j) {
        c[(global_idx.y + j) * n + global_idx.x] = c_sum[j];
    }
}

/* B2: Geekbench 7.1.0 particle N-body + LDS tree reduction. */
kernel void b2_particle(const device float2 *pos_in [[buffer(0)]],
                        device float2 *force_out [[buffer(1)]],
                        constant uint &num_particles [[buffer(2)]],
                        threadgroup float2 *forces [[threadgroup(0)]],
                        uint gid [[threadgroup_position_in_grid]],
                        ushort tid [[thread_position_in_threadgroup]],
                        ushort lsize [[threads_per_threadgroup]]) {
    if (gid >= num_particles) return;
    float2 pos = pos_in[gid];
    float2 force = float2(0.0f, 0.0f);
    for (uint other = tid; other < num_particles; other += lsize) {
        if (other != gid) {
            float2 rel = pos - pos_in[other];
            float d2 = dot(rel, rel);
            if (d2 < 0.25f && d2 > 0.0f) {
                force += (0.001f / sqrt(d2)) * rel;
            }
        }
    }
    forces[tid] = force;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint off = lsize / 2u; off > 0u; off >>= 1u) {
        if (tid < off) {
            forces[tid] += forces[tid + off];
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (tid == 0) {
        force_out[gid] = forces[0];
    }
}

/* B3: Divergent high-VGPR BVH-style AABB + triangle traversal (tests Wave32 occupancy/VOPD/divergence). */
struct BvhNode {
    float4 bmin;
    float4 bmax;
    uint left;
    uint right;
    uint isLeaf;
    uint pad;
};
kernel void b3_bvh_trace(const device BvhNode *nodes [[buffer(0)]],
                         const device float4 *tris [[buffer(1)]],
                         device float *outT [[buffer(2)]],
                         constant uint &numRays [[buffer(3)]],
                         uint gid [[thread_position_in_grid]]) {
    if (gid >= numRays) return;
    uint x = gid & 255u;
    uint y = gid >> 8;
    float3 orig = float3((float)x * 0.0039f - 0.5f, (float)y * 0.0039f - 0.5f, -2.0f);
    float3 dir = normalize(float3(sin((float)x * 0.05f) * 0.45f,
                                  cos((float)y * 0.05f) * 0.45f, 1.0f));
    float3 invD = 1.0f / dir;

    uint stack[24];
    int sp = 0;
    uint cur = 0u;
    float bestT = 1e6f;
    for (int iter = 0; iter < 64; ++iter) {
        BvhNode nd = nodes[cur];
        float3 t0 = (nd.bmin.xyz - orig) * invD;
        float3 t1 = (nd.bmax.xyz - orig) * invD;
        float tmin = max(max(min(t0.x, t1.x), min(t0.y, t1.y)), max(min(t0.z, t1.z), 0.001f));
        float tmax = min(min(max(t0.x, t1.x), max(t0.y, t1.y)), min(max(t0.z, t1.z), bestT));
        if (tmax >= tmin) {
            if (nd.isLeaf != 0u) {
                uint base = nd.left * 3u;
                float3 v0 = tris[base].xyz;
                float3 e1 = tris[base + 1u].xyz - v0;
                float3 e2 = tris[base + 2u].xyz - v0;
                float3 pvec = cross(dir, e2);
                float det = dot(e1, pvec);
                if (fabs(det) > 1e-7f) {
                    float invDet = 1.0f / det;
                    float3 tvec = orig - v0;
                    float u = dot(tvec, pvec) * invDet;
                    float3 qvec = cross(tvec, e1);
                    float v = dot(dir, qvec) * invDet;
                    float t = dot(e2, qvec) * invDet;
                    if (u >= 0.0f && v >= 0.0f && u + v <= 1.0f && t > 0.001f && t < bestT) {
                        bestT = t;
                    }
                }
                if (sp == 0) break;
                cur = stack[--sp];
            } else {
                if (sp < 23) stack[sp++] = nd.right;
                cur = nd.left;
            }
        } else {
            if (sp == 0) break;
            cur = stack[--sp];
        }
    }
    outT[gid] = bestT;
}

/* B4: Bandwidth-bound Fluid Jacobi pressure solver (checks low-VGPR bandwidth parity). */
kernel void b4_pressure(const device float *div [[buffer(0)]],
                        const device float *pIn [[buffer(1)]],
                        device float *pOut [[buffer(2)]],
                        constant uint &w [[buffer(3)]],
                        constant uint &h [[buffer(4)]],
                        uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= w || gid.y >= h) return;
    uint xm = gid.x > 0u ? gid.x - 1u : 0u;
    uint xp = gid.x + 1u < w ? gid.x + 1u : w - 1u;
    uint ym = gid.y > 0u ? gid.y - 1u : 0u;
    uint yp = gid.y + 1u < h ? gid.y + 1u : h - 1u;
    float sum = pIn[gid.y * w + xm] + pIn[gid.y * w + xp] +
                pIn[ym * w + gid.x] + pIn[yp * w + gid.x] -
                div[gid.y * w + gid.x];
    pOut[gid.y * w + gid.x] = 0.25f * sum;
}

/* B5: VALU-heavy RGB demosaic + 3x3 CCM (tests Wave32 VOPD dual-issue). */
kernel void b5_raw_ccm(const device ushort *raw [[buffer(0)]],
                       device uchar4 *dst [[buffer(1)]],
                       constant float *ccm [[buffer(2)]],
                       constant uint2 &dims [[buffer(3)]],
                       uint2 gid [[thread_position_in_grid]]) {
    uint x = gid.x * 2u;
    uint y = gid.y * 2u;
    if (x + 1u >= dims.x || y + 1u >= dims.y) return;
    float r = (float)raw[y * dims.x + x] * (1.0f / 65535.0f);
    float g1 = (float)raw[y * dims.x + x + 1u] * (1.0f / 65535.0f);
    float g2 = (float)raw[(y + 1u) * dims.x + x] * (1.0f / 65535.0f);
    float b = (float)raw[(y + 1u) * dims.x + x + 1u] * (1.0f / 65535.0f);
    float g = 0.5f * (g1 + g2);
    float3 rgb0 = float3(r, g, b);
    float3 rgb1 = float3(r, g1, b);
    float3 rgb2 = float3(r, g2, b);
    float3 rgb3 = float3(0.5f * (r + b), g, b);
    auto xform = [&](float3 c) -> uchar4 {
        float or0 = clamp(ccm[0] * c.x + ccm[1] * c.y + ccm[2] * c.z, 0.0f, 1.0f);
        float og0 = clamp(ccm[3] * c.x + ccm[4] * c.y + ccm[5] * c.z, 0.0f, 1.0f);
        float ob0 = clamp(ccm[6] * c.x + ccm[7] * c.y + ccm[8] * c.z, 0.0f, 1.0f);
        return uchar4((uchar)(or0 * 255.0f), (uchar)(og0 * 255.0f), (uchar)(ob0 * 255.0f), 255);
    };
    dst[y * dims.x + x] = xform(rgb0);
    dst[y * dims.x + x + 1u] = xform(rgb1);
    dst[(y + 1u) * dims.x + x] = xform(rgb2);
    dst[(y + 1u) * dims.x + x + 1u] = xform(rgb3);
}

/* B6: Zero-LDS multi-pass in-place device-memory barrier kernel (Geekbench ORB
 * sort_keypoints regression: catches WGP CU0/CU1 private-GL0 stale-cache corruption
 * across repeated cross-wave overwrites of the same addresses). */
kernel void b6_zero_lds_barrier(device uint *data [[buffer(0)]],
                                constant uint &n [[buffer(1)]],
                                uint gid [[thread_position_in_grid]],
                                uint tid [[thread_position_in_threadgroup]],
                                uint tgid [[threadgroup_position_in_grid]],
                                uint tgSz [[threads_per_threadgroup]]) {
    uint base = tgid * tgSz;
    if (base + tid >= n) return;
    data[base + tid] = (base + tid) * 3u + 1u;
    threadgroup_barrier(mem_flags::mem_device);
    /* 16 rounds of cross-wave XOR-butterfly exchanges on the exact same addresses
     * (waves 0..3 exchange across 64/128-lane strides so CU0<->CU1 would hit stale GL0
     * if WGP_MODE were erroneously enabled on a zero-LDS barrier shader). */
    for (uint r = 0u; r < 16u; ++r) {
        uint stride = 128u >> (r & 3u);
        uint peer = base + (tid ^ stride);
        uint v = data[peer];
        threadgroup_barrier(mem_flags::mem_device);
        data[base + tid] = (v + r + 1u) ^ 0xA5A5u;
        threadgroup_barrier(mem_flags::mem_device);
    }
}

/* B7: Non-power-of-two 56-byte struct copy + field sum (Geekbench Face-style
 * llvm.memcpy + early SSBO vectorization + struct-field nuw offset folding). */
struct Struct56 {
    uint2 a;
    uint2 b;
    uint2 c;
    uint2 d;
    uint2 e;
    uint2 f;
    uint2 g;
};
kernel void b7_struct56_copy(const device Struct56 *src [[buffer(0)]],
                             device Struct56 *dst [[buffer(1)]],
                             device uint *checksum [[buffer(2)]],
                             constant uint &n [[buffer(3)]],
                             uint gid [[thread_position_in_grid]]) {
    if (gid >= n) return;
    Struct56 s = src[gid];
    dst[gid] = s;
    uint2 acc = s.a + s.b + s.c + s.d + s.e + s.f + s.g;
    checksum[gid] = acc.x ^ acc.y;
}
)MSL";

static double median_of(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = (argc > 1 && argv[1][0] != '\0')
                                     ? argv[1]
                                     : "build/NinpiaNativeMTLDriver.bundle";
        id<MTLDevice> dev = (strcmp(bundlePath, "--live") == 0)
                                ? MTLCreateSystemDefaultDevice()
                                : load_staged_device(bundlePath);
        if (!dev) { fprintf(stderr, "FAIL: load device(%s)\n", bundlePath); return 1; }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) { fprintf(stderr, "FAIL: no command queue\n"); return 1; }

        const uint32_t kills0 = read_hang_kills();
        NSError *err = nil;
        MTLCompileOptions *copts = [MTLCompileOptions new];
        id<MTLLibrary> lib = [dev newLibraryWithSource:kM14BSrc options:copts error:&err];
        if (!lib) {
            fprintf(stderr, "FAIL: compile MSL: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }
        auto makePso = [&](NSString *name) -> id<MTLComputePipelineState> {
            id<MTLFunction> fn = [lib newFunctionWithName:name];
            if (!fn) { fprintf(stderr, "FAIL: missing fn %s\n", name.UTF8String); exit(1); }
            NSError *pe = nil;
            id<MTLComputePipelineState> p = [dev newComputePipelineStateWithFunction:fn error:&pe];
            if (!p) {
                fprintf(stderr, "FAIL: PSO %s: %s\n", name.UTF8String, pe.localizedDescription.UTF8String);
                exit(1);
            }
            return p;
        };

        id<MTLComputePipelineState> pT1 = makePso(@"t1_tg_grid_probe");
        id<MTLComputePipelineState> pT2Fill = makePso(@"t2_fill_slice");
        id<MTLComputePipelineState> pT2Red = makePso(@"t2_reduce_slices");
        id<MTLComputePipelineState> pB1 = makePso(@"b1_gemm_block_size");
        id<MTLComputePipelineState> pB2 = makePso(@"b2_particle");
        id<MTLComputePipelineState> pB3 = makePso(@"b3_bvh_trace");
        id<MTLComputePipelineState> pB4 = makePso(@"b4_pressure");
        id<MTLComputePipelineState> pB5 = makePso(@"b5_raw_ccm");
        id<MTLComputePipelineState> pB6 = makePso(@"b6_zero_lds_barrier");
        id<MTLComputePipelineState> pB7 = makePso(@"b7_struct56_copy");

        /* ===== T1: partial_tg=false vs partial_tg=true exactness ===== */
        {
            const uint32_t cases[3][3] = {
                {256, 256, 0}, /* dispatchThreadgroups 16x16 x 16x16 */
                {256, 256, 1}, /* dispatchThreads exact multiple */
                {250, 243, 2}, /* dispatchThreads non-multiple (edge 10x3) */
            };
            id<MTLBuffer> outBuf = [dev newBufferWithLength:256 * 256 * 16 options:MTLResourceStorageModeShared];
            for (int ci = 0; ci < 3; ++ci) {
                const uint32_t W = cases[ci][0], H = cases[ci][1], mode = cases[ci][2];
                memset(outBuf.contents, 0, outBuf.length);
                uint32_t dims[2] = {W, H};
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:pT1];
                [enc setBuffer:outBuf offset:0 atIndex:0];
                [enc setBytes:dims length:sizeof(dims) atIndex:1];
                if (mode == 0) {
                    [enc dispatchThreadgroups:MTLSizeMake(W / 16, H / 16, 1)
                        threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
                } else {
                    [enc dispatchThreads:MTLSizeMake(W, H, 1)
                   threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
                }
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                const uint32_t *res = (const uint32_t *)outBuf.contents;
                for (uint32_t y = 0; y < H; ++y) {
                    for (uint32_t x = 0; x < W; ++x) {
                        const uint32_t *v = &res[(y * W + x) * 4];
                        const uint32_t expTgX = (mode == 2 && (x / 16) == (W / 16)) ? (W % 16) : 16u;
                        const uint32_t expTgY = (mode == 2 && (y / 16) == (H / 16)) ? (H % 16) : 16u;
                        if (v[0] != expTgX || v[1] != expTgY || v[2] != W || v[3] != H) {
                            fprintf(stderr, "FAIL T1 mode=%u at (%u,%u): got (%u,%u,%u,%u) exp (%u,%u,%u,%u)\n",
                                    mode, x, y, v[0], v[1], v[2], v[3], expTgX, expTgY, W, H);
                            return 1;
                        }
                    }
                }
            }
            printf("  [PASS] T1 partial_tg=false (dispatchThreadgroups + exact) & partial_tg=true (250x243 edge 10x3) exact\n");
        }

        /* ===== T2: Real MTLDispatchTypeConcurrent + memoryBarrier + overlap bench ===== */
        {
            const uint32_t numSlices = 16u;
            const uint32_t sliceLen = 256u; /* tiny 8-wave dispatches -> huge CU overlap gain */
            id<MTLBuffer> slicesBuf = [dev newBufferWithLength:numSlices * sliceLen * 4 options:MTLResourceStorageModeShared];
            id<MTLBuffer> outBuf = [dev newBufferWithLength:sliceLen * 4 options:MTLResourceStorageModeShared];

            /* Verify API dispatchType reporting */
            if (strcmp(bundlePath, "--live") != 0) {
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
                if (e1.dispatchType != MTLDispatchTypeConcurrent) {
                    fprintf(stderr, "FAIL T2: dispatchType != Concurrent\n");
                    return 1;
                }
                [e1 endEncoding];
                MTLComputePassDescriptor *cpd = [MTLComputePassDescriptor new];
                cpd.dispatchType = MTLDispatchTypeConcurrent;
                id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoderWithDescriptor:cpd];
                if (e2.dispatchType != MTLDispatchTypeConcurrent) {
                    fprintf(stderr, "FAIL T2: pass descriptor dispatchType != Concurrent\n");
                    return 1;
                }
                [e2 endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
            }

            /* Exactness + timing: Serial vs Concurrent */
            auto runT2 = [&](MTLDispatchType dt, uint32_t *outCopy) -> double {
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoderWithDispatchType:dt];
                [enc setComputePipelineState:pT2Fill];
                [enc setBuffer:slicesBuf offset:0 atIndex:0];
                [enc setBytes:&sliceLen length:4 atIndex:2];
                double t0 = now_ms();
                for (uint32_t s = 0; s < numSlices; ++s) {
                    [enc setBytes:&s length:4 atIndex:1];
                    [enc dispatchThreadgroups:MTLSizeMake(sliceLen / 32, 1, 1)
                        threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                }
                if (dt == MTLDispatchTypeConcurrent) {
                    [enc memoryBarrierWithScope:MTLBarrierScopeBuffers];
                }
                [enc setComputePipelineState:pT2Red];
                [enc setBuffer:slicesBuf offset:0 atIndex:0];
                [enc setBuffer:outBuf offset:0 atIndex:1];
                [enc setBytes:&numSlices length:4 atIndex:2];
                [enc setBytes:&sliceLen length:4 atIndex:3];
                [enc dispatchThreadgroups:MTLSizeMake(sliceLen / 32, 1, 1)
                    threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                double dtMs = now_ms() - t0;
                if (outCopy) memcpy(outCopy, outBuf.contents, sliceLen * 4);
                return dtMs;
            };
            std::vector<uint32_t> refOut(sliceLen), concOut(sliceLen);
            runT2(MTLDispatchTypeSerial, refOut.data());
            runT2(MTLDispatchTypeConcurrent, concOut.data());
            if (memcmp(refOut.data(), concOut.data(), sliceLen * 4) != 0) {
                fprintf(stderr, "FAIL T2: concurrent+barrier output mismatch vs serial\n");
                return 1;
            }
            std::vector<double> serT, concT;
            for (int r = 0; r < 11; ++r) {
                serT.push_back(runT2(MTLDispatchTypeSerial, nullptr));
                concT.push_back(runT2(MTLDispatchTypeConcurrent, nullptr));
            }
            printf("  [PASS] T2 MTLDispatchTypeConcurrent bit-exact (16-slice serial=%.3f ms -> concurrent=%.3f ms, %.2fx)\n",
                   median_of(serT), median_of(concT), median_of(serT) / median_of(concT));
        }

        /* ===== B6: Zero-LDS multi-pass device-memory barrier GL0 coherence exactness ===== */
        {
            const uint32_t N = 65536u;
            id<MTLBuffer> buf = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
            memset(buf.contents, 0, buf.length);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:pB6];
            [enc setBuffer:buf offset:0 atIndex:0];
            [enc setBytes:&N length:4 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(N / 256, 1, 1)
                threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            /* Reference CPU simulation of the 16-round cross-wave butterfly */
            std::vector<uint32_t> ref(256), tmp(256);
            const uint32_t *p = (const uint32_t *)buf.contents;
            for (uint32_t tg = 0; tg < N / 256u; ++tg) {
                const uint32_t base = tg * 256u;
                for (uint32_t t = 0; t < 256u; ++t) ref[t] = (base + t) * 3u + 1u;
                for (uint32_t r = 0; r < 16u; ++r) {
                    const uint32_t stride = 128u >> (r & 3u);
                    for (uint32_t t = 0; t < 256u; ++t) tmp[t] = (ref[t ^ stride] + r + 1u) ^ 0xA5A5u;
                    ref.swap(tmp);
                }
                for (uint32_t t = 0; t < 256u; ++t) {
                    if (p[base + t] != ref[t]) {
                        fprintf(stderr, "FAIL B6 GL0 coherence at tg=%u tid=%u: got 0x%x exp 0x%x\n",
                                tg, t, p[base + t], ref[t]);
                        return 1;
                    }
                }
            }
            printf("  [PASS] B6 zero-LDS 16-round device-barrier GL0 coherence 65536/65536 bit-exact\n");
        }

        /* ===== GPU DPM Clock Warmup (~650 ms = >2.5x 250ms DPM ticks) ===== */
        {
            const uint32_t W = 1024u, H = 1024u;
            id<MTLBuffer> wA = [dev newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared];
            id<MTLBuffer> wB = [dev newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared];
            id<MTLBuffer> wC = [dev newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared];
            double tStart = now_ms();
            while (now_ms() - tStart < 650.0) {
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:pB4];
                [enc setBuffer:wA offset:0 atIndex:0];
                [enc setBuffer:wB offset:0 atIndex:1];
                [enc setBuffer:wC offset:0 atIndex:2];
                [enc setBytes:&W length:4 atIndex:3];
                [enc setBytes:&H length:4 atIndex:4];
                for (int k = 0; k < 16; ++k) {
                    [enc dispatchThreadgroups:MTLSizeMake(W / 16, H / 16, 1)
                        threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
                }
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
            }
            printf("  [WARM] post-warmup gfxclk=%u MHz\n", read_gfxclk());
        }

        /* ===== B1: Geekbench gemm_block_size (1024x1024x1024 FP32 LDS GEMM) ===== */
        {
            const uint32_t M = 1024u, N = 1024u, K = 1024u;
            id<MTLBuffer> bA = [dev newBufferWithLength:M * K * 4 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bB = [dev newBufferWithLength:K * N * 4 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bC = [dev newBufferWithLength:M * N * 4 options:MTLResourceStorageModeShared];
            float *A = (float *)bA.contents, *B = (float *)bB.contents, *C = (float *)bC.contents;
            for (uint32_t i = 0; i < M * K; ++i) A[i] = (float)((int)(i % 17) - 8) * 0.125f;
            for (uint32_t i = 0; i < K * N; ++i) B[i] = (float)((int)((i * 7) % 19) - 9) * 0.125f;

            auto runB1 = [&]() -> double {
                double t0 = now_ms();
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:pB1];
                [enc setBytes:&M length:4 atIndex:0];
                [enc setBytes:&N length:4 atIndex:1];
                [enc setBytes:&K length:4 atIndex:2];
                [enc setBuffer:bA offset:0 atIndex:3];
                [enc setBuffer:bB offset:0 atIndex:4];
                [enc setBuffer:bC offset:0 atIndex:5];
                [enc setThreadgroupMemoryLength:32 * 32 * 4 atIndex:0];
                [enc setThreadgroupMemoryLength:32 * 32 * 4 atIndex:1];
                [enc dispatchThreadgroups:MTLSizeMake(N / 32, M / 32, 1)
                    threadsPerThreadgroup:MTLSizeMake(32, 4, 1)];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                return now_ms() - t0;
            };
            runB1(); runB1(); /* warmup */
            /* Spot-check 64 elements against CPU */
            float maxErr = 0.0f;
            for (uint32_t s = 0; s < 64; ++s) {
                uint32_t r = (s * 13) % M, col = (s * 29) % N;
                double acc = 0.0;
                for (uint32_t kk = 0; kk < K; ++kk) acc += (double)A[r * K + kk] * (double)B[kk * N + col];
                float e = fabsf(C[r * N + col] - (float)acc);
                if (e > maxErr) maxErr = e;
            }
            if (maxErr > 1e-2f) {
                fprintf(stderr, "FAIL B1 gemm_block_size maxErr=%g\n", maxErr);
                return 1;
            }
            std::vector<double> ts;
            for (int r = 0; r < 9; ++r) ts.push_back(runB1());
            double med = median_of(ts);
            double gflops = (2.0 * M * N * K) / (med * 1e6);
            printf("  [BENCH] B1 gemm_block_size 1024^3 (maxErr=%.2e): median=%.3f ms  %.1f GFLOP/s\n",
                   maxErr, med, gflops);
        }

        /* ===== B2: Geekbench particle (8192 particles, tg=256) ===== */
        {
            const uint32_t NP = 8192u;
            id<MTLBuffer> bPos = [dev newBufferWithLength:NP * 8 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bOut = [dev newBufferWithLength:NP * 8 options:MTLResourceStorageModeShared];
            float *pos = (float *)bPos.contents;
            for (uint32_t i = 0; i < NP; ++i) {
                pos[i * 2] = (float)(i % 96) * 0.02f;
                pos[i * 2 + 1] = (float)(i / 96) * 0.02f;
            }
            auto runB2 = [&]() -> double {
                double t0 = now_ms();
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:pB2];
                [enc setBuffer:bPos offset:0 atIndex:0];
                [enc setBuffer:bOut offset:0 atIndex:1];
                [enc setBytes:&NP length:4 atIndex:2];
                [enc setThreadgroupMemoryLength:256 * 8 atIndex:0];
                [enc dispatchThreadgroups:MTLSizeMake(NP, 1, 1)
                    threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                return now_ms() - t0;
            };
            runB2(); runB2();
            /* Verify particle 0 against CPU */
            double fx = 0.0, fy = 0.0;
            for (uint32_t j = 1; j < NP; ++j) {
                float dx = pos[0] - pos[j * 2], dy = pos[1] - pos[j * 2 + 1];
                float d2 = dx * dx + dy * dy;
                if (d2 < 0.25f && d2 > 0.0f) {
                    float s = 0.001f / sqrtf(d2);
                    fx += s * dx; fy += s * dy;
                }
            }
            const float *fo = (const float *)bOut.contents;
            float err0 = fmaxf(fabsf(fo[0] - (float)fx), fabsf(fo[1] - (float)fy));
            if (err0 > 1e-3f) {
                fprintf(stderr, "FAIL B2 particle err0=%g got=(%g,%g) exp=(%g,%g)\n",
                        err0, fo[0], fo[1], fx, fy);
                return 1;
            }
            std::vector<double> ts;
            for (int r = 0; r < 9; ++r) ts.push_back(runB2());
            printf("  [BENCH] B2 particle 8192 (err=%.2e): median=%.3f ms\n", err0, median_of(ts));
        }

        /* ===== B3: Divergent high-VGPR BVH ray trace (262144 rays, 127-node tree) ===== */
        {
            struct BvhNodeHost { float bmin[4], bmax[4]; uint32_t left, right, isLeaf, pad; };
            const uint32_t numNodes = 127u, numTris = 64u, numRays = 262144u;
            id<MTLBuffer> bNodes = [dev newBufferWithLength:numNodes * sizeof(BvhNodeHost) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bTris = [dev newBufferWithLength:numTris * 3 * 16 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bOut = [dev newBufferWithLength:numRays * 4 options:MTLResourceStorageModeShared];
            BvhNodeHost *nd = (BvhNodeHost *)bNodes.contents;
            float *tr = (float *)bTris.contents;
            for (uint32_t i = 0; i < numNodes; ++i) {
                if (i < 63u) {
                    nd[i] = {{-1.2f, -1.2f, 0.0f, 0}, {1.2f, 1.2f, 4.0f, 0}, i * 2u + 1u, i * 2u + 2u, 0u, 0u};
                } else {
                    uint32_t li = i - 63u;
                    float cx = ((float)(li % 8) - 3.5f) * 0.25f;
                    float cy = ((float)(li / 8) - 3.5f) * 0.25f;
                    float cz = 1.0f + (float)(li % 5) * 0.3f;
                    nd[i] = {{cx - 0.18f, cy - 0.18f, cz - 0.1f, 0},
                             {cx + 0.18f, cy + 0.18f, cz + 0.1f, 0}, li, 0u, 1u, 0u};
                    float *tv = &tr[li * 12];
                    tv[0] = cx - 0.16f; tv[1] = cy - 0.16f; tv[2] = cz; tv[3] = 0;
                    tv[4] = cx + 0.16f; tv[5] = cy - 0.16f; tv[6] = cz; tv[7] = 0;
                    tv[8] = cx;         tv[9] = cy + 0.16f; tv[10] = cz; tv[11] = 0;
                }
            }
            auto runB3 = [&]() -> double {
                double t0 = now_ms();
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:pB3];
                [enc setBuffer:bNodes offset:0 atIndex:0];
                [enc setBuffer:bTris offset:0 atIndex:1];
                [enc setBuffer:bOut offset:0 atIndex:2];
                [enc setBytes:&numRays length:4 atIndex:3];
                [enc dispatchThreadgroups:MTLSizeMake(numRays / 64, 1, 1)
                    threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                return now_ms() - t0;
            };
            runB3(); runB3();
            uint32_t hits = 0;
            const float *ot = (const float *)bOut.contents;
            for (uint32_t i = 0; i < numRays; ++i) if (ot[i] < 1e5f) ++hits;
            if (hits == 0) { fprintf(stderr, "FAIL B3 zero ray hits\n"); return 1; }
            std::vector<double> ts;
            for (int r = 0; r < 9; ++r) ts.push_back(runB3());
            printf("  [BENCH] B3 bvh_trace 262K rays (hits=%u): median=%.3f ms\n", hits, median_of(ts));
        }

        /* ===== B4: Bandwidth-bound Fluid Jacobi pressure (1024x1024 x 40 iters) ===== */
        {
            const uint32_t W = 1024u, H = 1024u;
            id<MTLBuffer> bDiv = [dev newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bP0 = [dev newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bP1 = [dev newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared];
            memset(bDiv.contents, 0, bDiv.length);
            memset(bP0.contents, 0, bP0.length);
            ((float *)bDiv.contents)[512 * W + 512] = 1.0f;
            auto runB4 = [&]() -> double {
                double t0 = now_ms();
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:pB4];
                [enc setBuffer:bDiv offset:0 atIndex:0];
                [enc setBytes:&W length:4 atIndex:3];
                [enc setBytes:&H length:4 atIndex:4];
                for (int it = 0; it < 40; ++it) {
                    [enc setBuffer:(it & 1) ? bP1 : bP0 offset:0 atIndex:1];
                    [enc setBuffer:(it & 1) ? bP0 : bP1 offset:0 atIndex:2];
                    [enc dispatchThreadgroups:MTLSizeMake(W / 16, H / 16, 1)
                        threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
                }
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                return now_ms() - t0;
            };
            runB4(); runB4();
            std::vector<double> ts;
            for (int r = 0; r < 9; ++r) ts.push_back(runB4());
            printf("  [BENCH] B4 fluid_pressure 1024^2 x40: median=%.3f ms\n", median_of(ts));
        }

        /* ===== B5: VALU-heavy RGB demosaic + 3x3 CCM (2048x2048 x 8 dispatches) ===== */
        {
            const uint32_t W = 2048u, H = 2048u;
            uint32_t dims[2] = {W, H};
            float ccm[9] = {1.2f, -0.1f, -0.1f, -0.05f, 1.1f, -0.05f, -0.1f, -0.1f, 1.2f};
            id<MTLBuffer> bRaw = [dev newBufferWithLength:W * H * 2 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bDst = [dev newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared];
            uint16_t *rp = (uint16_t *)bRaw.contents;
            for (uint32_t i = 0; i < W * H; ++i) rp[i] = (uint16_t)((i * 257u) & 0xFFFFu);
            auto runB5 = [&]() -> double {
                double t0 = now_ms();
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:pB5];
                [enc setBuffer:bRaw offset:0 atIndex:0];
                [enc setBuffer:bDst offset:0 atIndex:1];
                [enc setBytes:ccm length:sizeof(ccm) atIndex:2];
                [enc setBytes:dims length:sizeof(dims) atIndex:3];
                for (int k = 0; k < 8; ++k) {
                    [enc dispatchThreadgroups:MTLSizeMake((W / 2) / 16, (H / 2) / 16, 1)
                        threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
                }
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                return now_ms() - t0;
            };
            runB5(); runB5();
            std::vector<double> ts;
            for (int r = 0; r < 9; ++r) ts.push_back(runB5());
            printf("  [BENCH] B5 raw_ccm 2048^2 x8: median=%.3f ms\n", median_of(ts));
        }

        /* ===== B7: 56-byte struct copy + checksum (early SSBO vec + memcpy 16B) ===== */
        {
            const uint32_t N = 131072u;
            const size_t stride = 56u;
            id<MTLBuffer> bSrc = [dev newBufferWithLength:N * stride options:MTLResourceStorageModeShared];
            id<MTLBuffer> bDst = [dev newBufferWithLength:N * stride options:MTLResourceStorageModeShared];
            id<MTLBuffer> bChk = [dev newBufferWithLength:N * 4u options:MTLResourceStorageModeShared];
            uint32_t *sp = (uint32_t *)bSrc.contents;
            for (uint32_t i = 0; i < N * 14u; ++i) sp[i] = i * 2654435761u + 17u;
            memset(bDst.contents, 0, bDst.length);
            memset(bChk.contents, 0, bChk.length);
            auto runB7 = [&]() -> double {
                double t0 = now_ms();
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:pB7];
                [enc setBuffer:bSrc offset:0 atIndex:0];
                [enc setBuffer:bDst offset:0 atIndex:1];
                [enc setBuffer:bChk offset:0 atIndex:2];
                [enc setBytes:&N length:4 atIndex:3];
                for (int k = 0; k < 8; ++k) {
                    [enc dispatchThreadgroups:MTLSizeMake(N / 256u, 1, 1)
                        threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
                }
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                return now_ms() - t0;
            };
            runB7(); runB7();
            const uint32_t *dp = (const uint32_t *)bDst.contents;
            const uint32_t *cp = (const uint32_t *)bChk.contents;
            for (uint32_t i = 0; i < N; ++i) {
                uint32_t sx = 0, sy = 0;
                for (uint32_t f = 0; f < 14u; ++f) {
                    const uint32_t v = sp[i * 14u + f];
                    if (dp[i * 14u + f] != v) {
                        fprintf(stderr, "FAIL B7 copy mismatch at [%u][%u]: got 0x%x exp 0x%x\n",
                                i, f, dp[i * 14u + f], v);
                        return 1;
                    }
                    if ((f & 1u) == 0u) sx += v; else sy += v;
                }
                if (cp[i] != (sx ^ sy)) {
                    fprintf(stderr, "FAIL B7 checksum mismatch at [%u]: got 0x%x exp 0x%x\n",
                            i, cp[i], sx ^ sy);
                    return 1;
                }
            }
            std::vector<double> ts;
            for (int r = 0; r < 9; ++r) ts.push_back(runB7());
            printf("  [PASS] B7 struct56_copy 131K x8 (56B exact): median=%.3f ms\n", median_of(ts));
        }

        const uint32_t kills1 = read_hang_kills();
        const uint32_t gcf = read_gcfault_status();
        printf("[test_m14b] GPU health: gfxclk=%u MHz kills=%u->%u fault=0x%08x\n",
               read_gfxclk(), kills0, kills1, gcf);
        if (kills1 != kills0 || gcf != 0u) {
            fprintf(stderr, "FAIL: GPU health regressed (kills=%u->%u fault=0x%08x)\n", kills0, kills1, gcf);
            return 1;
        }
        printf("PASS: test_m14b_compute_tuning\n");
        return 0;
    }
}
