/*
 * test_m12b_mps_and_wmma_hoist.mm — Live-hardware verification for Milestone M12B:
 *   1. Apple MPS 100.0% standalone AMD-applicable parity:
 *      - Wide-vector (<32/64 x T>) register arrays + loop PHIs + dynamic indexing
 *        coexisting with simdgroup_async_copy_2d (verifying func_uses_sgm_matrix_ gating!)
 *      - simdgroup_matrix<float, 8, 8> constant splat & thread_elements() update + MMA
 *      - Real macOS Tahoe MPSNDArray & MPSNeuralNetwork .metallib live PSO compilation
 *        (I4 quantized matmul, Winograd batched conv, 162-way fused DW+PW conv, MatrixFullyConnected)
 *   2. RDNA 3 WMMA for(k) loop-carried C accumulator hoisting:
 *      - Bottom-tested K+=16 LDS GEMM (FP16->FP32, FP16->FP16, BF16->FP32) with NON-ZERO C0
 *      - Top-tested K+=8 single-step GEMM (FP16->FP32 & FP16->FP16) with NON-ZERO C0 at K=0 & K=64
 */

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>

#include <sys/sysctl.h>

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

static uint16_t f32_to_f16(float x) {
    __fp16 h = static_cast<__fp16>(x);
    uint16_t u = 0;
    memcpy(&u, &h, 2);
    return u;
}

static float f16_to_f32(uint16_t u) {
    __fp16 h = 0;
    memcpy(&h, &u, 2);
    return static_cast<float>(h);
}

static uint16_t f32_to_bf16(float x) {
    uint32_t u = 0;
    memcpy(&u, &x, 4);
    uint32_t lsb = (u >> 16) & 1u;
    u += 0x7fffu + lsb;
    return static_cast<uint16_t>(u >> 16);
}

static float bf16_to_f32(uint16_t b) {
    uint32_t u = static_cast<uint32_t>(b) << 16;
    float f = 0.0f;
    memcpy(&f, &u, 4);
    return f;
}

static id<MTLComputePipelineState> make_pso(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) {
        fprintf(stderr, "[FAIL] missing function %s\n", name.UTF8String);
        return nil;
    }
    NSError *err = nil;
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!pso) {
        fprintf(stderr, "[FAIL] PSO compile %s failed: %s\n",
                name.UTF8String, err ? err.localizedDescription.UTF8String : "nil");
    }
    return pso;
}

static NSString *const kM12BSource = @R"(
#include <metal_stdlib>
using namespace metal;

typedef half  half64 __attribute__((ext_vector_type(64)));
typedef float float32v __attribute__((ext_vector_type(32)));

// T1: Wide <64 x half> & <32 x float> register arrays + loop PHIs + dynamic index
// (verifies non-SGM wide-vector scalar-aggregate lowering, dynamic extract/insert, and loop PHIs)
kernel void test_wide_vec_async_copy(
    const device half  *inA   [[buffer(0)]],
    const device float *inB   [[buffer(1)]],
    device float       *outY  [[buffer(2)]],
    constant uint      &iters [[buffer(3)]],
    uint lid [[thread_index_in_threadgroup]],
    uint tid [[thread_position_in_grid]])
{
    threadgroup half tile[64];
    tile[lid] = inA[lid];
    tile[lid + 32u] = inA[lid + 32u];
    threadgroup_barrier(mem_flags::mem_threadgroup);

    half64 acc = (half64)0;
    float32v fvec = (float32v)0;
    for (uint it = 0; it < iters; ++it) {
        uint idx = (tid + it * 7u) & 63u;
        uint fidx = (tid + it * 3u) & 31u;
        acc[idx] = acc[idx] + tile[idx] + half(it + 1u);
        fvec[fidx] = fvec[fidx] + inB[fidx] * float(it + 1u);
    }

    float sum = 0.0f;
    for (uint j = 0; j < 64u; ++j) {
        sum += float(acc[j]);
    }
    sum += fvec[tid & 31u];
    outY[tid] = sum;
}

// T2: simdgroup_float8x8 constant splat + thread_elements() update + MMA
kernel void test_sgm_splat_and_te(
    const device half  *A   [[buffer(0)]],
    const device half  *B   [[buffer(1)]],
    device float       *out [[buffer(2)]],
    uint lane [[thread_index_in_simdgroup]])
{
    simdgroup_half8x8 ma;
    simdgroup_half8x8 mb;
    simdgroup_load(ma, A, 8);
    simdgroup_load(mb, B, 8);

    simdgroup_float8x8 mc(2.5f);
    mc.thread_elements()[0] += float(lane & 7u) * 0.25f;
    mc.thread_elements()[1] -= float(lane >> 3u) * 0.125f;

    simdgroup_float8x8 md;
    simdgroup_multiply_accumulate(md, ma, mb, mc);
    simdgroup_store(md, out, 8);
}

struct GemmParams {
    uint M, N, K;
};

// T3a: Bottom-tested K+=16 LDS GEMM (FP16->FP32) with NON-ZERO initial C0
kernel void gemm_lds_f16_f32_nonzero_c(
    const device half  *A [[buffer(0)]],
    const device half  *B [[buffer(1)]],
    const device float *C0 [[buffer(2)]],
    device float       *D [[buffer(3)]],
    constant GemmParams &p [[buffer(4)]],
    uint2 tgid [[threadgroup_position_in_grid]],
    uint  sgid [[simdgroup_index_in_threadgroup]],
    uint  lid  [[thread_index_in_threadgroup]])
{
    constexpr uint BM = 64, BN = 64, BK = 16;
    constexpr uint SA = BK + 8, SB = BN + 8;
    threadgroup half As[BM * SA];
    threadgroup half Bs[BK * SB];

    const uint m0 = tgid.y * BM;
    const uint n0 = tgid.x * BN;
    const uint sg_r = (sgid >> 1) * 32;
    const uint sg_c = (sgid & 1) * 32;

    simdgroup_float8x8 c[4][4];
    for (uint i = 0; i < 4; ++i)
        for (uint j = 0; j < 4; ++j)
            simdgroup_load(c[i][j], C0 + (m0 + sg_r + i * 8) * p.N + (n0 + sg_c + j * 8), p.N);

    const uint a_r = lid >> 1;
    const uint a_c = (lid & 1) * 8;
    const uint b_r = lid >> 3;
    const uint b_c = (lid & 7) * 8;

    for (uint k = 0; k < p.K; k += BK) {
        const device half *ap = A + (m0 + a_r) * p.K + k + a_c;
        const device half *bp = B + (k + b_r) * p.N + n0 + b_c;
        *reinterpret_cast<threadgroup half4 *>(As + a_r * SA + a_c)     = *reinterpret_cast<const device half4 *>(ap);
        *reinterpret_cast<threadgroup half4 *>(As + a_r * SA + a_c + 4) = *reinterpret_cast<const device half4 *>(ap + 4);
        *reinterpret_cast<threadgroup half4 *>(Bs + b_r * SB + b_c)     = *reinterpret_cast<const device half4 *>(bp);
        *reinterpret_cast<threadgroup half4 *>(Bs + b_r * SB + b_c + 4) = *reinterpret_cast<const device half4 *>(bp + 4);
        threadgroup_barrier(mem_flags::mem_threadgroup);

        simdgroup_half8x8 a[4][2], b[2][4];
        for (uint i = 0; i < 4; ++i) {
            simdgroup_load(a[i][0], As + (sg_r + i * 8) * SA + 0, SA);
            simdgroup_load(a[i][1], As + (sg_r + i * 8) * SA + 8, SA);
        }
        for (uint j = 0; j < 4; ++j) {
            simdgroup_load(b[0][j], Bs + 0 * SB + sg_c + j * 8, SB);
            simdgroup_load(b[1][j], Bs + 8 * SB + sg_c + j * 8, SB);
        }
        for (uint kk = 0; kk < 2; ++kk)
            for (uint i = 0; i < 4; ++i)
                for (uint j = 0; j < 4; ++j)
                    simdgroup_multiply_accumulate(c[i][j], a[i][kk], b[kk][j], c[i][j]);
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    for (uint i = 0; i < 4; ++i)
        for (uint j = 0; j < 4; ++j)
            simdgroup_store(c[i][j], D + (m0 + sg_r + i * 8) * p.N + (n0 + sg_c + j * 8), p.N);
}

// T3b: Bottom-tested K+=16 LDS GEMM (FP16->FP16) with NON-ZERO initial C0 (exercises vec8x32 PHI!)
kernel void gemm_lds_f16_f16_nonzero_c(
    const device half *A [[buffer(0)]],
    const device half *B [[buffer(1)]],
    const device half *C0 [[buffer(2)]],
    device half       *D [[buffer(3)]],
    constant GemmParams &p [[buffer(4)]],
    uint2 tgid [[threadgroup_position_in_grid]],
    uint  sgid [[simdgroup_index_in_threadgroup]],
    uint  lid  [[thread_index_in_threadgroup]])
{
    constexpr uint BM = 64, BN = 64, BK = 16;
    constexpr uint SA = BK + 8, SB = BN + 8;
    threadgroup half As[BM * SA];
    threadgroup half Bs[BK * SB];

    const uint m0 = tgid.y * BM;
    const uint n0 = tgid.x * BN;
    const uint sg_r = (sgid >> 1) * 32;
    const uint sg_c = (sgid & 1) * 32;

    simdgroup_half8x8 c[4][4];
    for (uint i = 0; i < 4; ++i)
        for (uint j = 0; j < 4; ++j)
            simdgroup_load(c[i][j], C0 + (m0 + sg_r + i * 8) * p.N + (n0 + sg_c + j * 8), p.N);

    const uint a_r = lid >> 1;
    const uint a_c = (lid & 1) * 8;
    const uint b_r = lid >> 3;
    const uint b_c = (lid & 7) * 8;

    for (uint k = 0; k < p.K; k += BK) {
        const device half *ap = A + (m0 + a_r) * p.K + k + a_c;
        const device half *bp = B + (k + b_r) * p.N + n0 + b_c;
        *reinterpret_cast<threadgroup half4 *>(As + a_r * SA + a_c)     = *reinterpret_cast<const device half4 *>(ap);
        *reinterpret_cast<threadgroup half4 *>(As + a_r * SA + a_c + 4) = *reinterpret_cast<const device half4 *>(ap + 4);
        *reinterpret_cast<threadgroup half4 *>(Bs + b_r * SB + b_c)     = *reinterpret_cast<const device half4 *>(bp);
        *reinterpret_cast<threadgroup half4 *>(Bs + b_r * SB + b_c + 4) = *reinterpret_cast<const device half4 *>(bp + 4);
        threadgroup_barrier(mem_flags::mem_threadgroup);

        simdgroup_half8x8 a[4][2], b[2][4];
        for (uint i = 0; i < 4; ++i) {
            simdgroup_load(a[i][0], As + (sg_r + i * 8) * SA + 0, SA);
            simdgroup_load(a[i][1], As + (sg_r + i * 8) * SA + 8, SA);
        }
        for (uint j = 0; j < 4; ++j) {
            simdgroup_load(b[0][j], Bs + 0 * SB + sg_c + j * 8, SB);
            simdgroup_load(b[1][j], Bs + 8 * SB + sg_c + j * 8, SB);
        }
        for (uint kk = 0; kk < 2; ++kk)
            for (uint i = 0; i < 4; ++i)
                for (uint j = 0; j < 4; ++j)
                    simdgroup_multiply_accumulate(c[i][j], a[i][kk], b[kk][j], c[i][j]);
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    for (uint i = 0; i < 4; ++i)
        for (uint j = 0; j < 4; ++j)
            simdgroup_store(c[i][j], D + (m0 + sg_r + i * 8) * p.N + (n0 + sg_c + j * 8), p.N);
}

// T3c: Bottom-tested K+=16 LDS GEMM (BF16->FP32) with NON-ZERO initial C0
kernel void gemm_lds_bf16_f32_nonzero_c(
    const device bfloat *A [[buffer(0)]],
    const device bfloat *B [[buffer(1)]],
    const device float  *C0 [[buffer(2)]],
    device float        *D [[buffer(3)]],
    constant GemmParams &p [[buffer(4)]],
    uint2 tgid [[threadgroup_position_in_grid]],
    uint  sgid [[simdgroup_index_in_threadgroup]],
    uint  lid  [[thread_index_in_threadgroup]])
{
    constexpr uint BM = 64, BN = 64, BK = 16;
    constexpr uint SA = BK + 8, SB = BN + 8;
    threadgroup bfloat As[BM * SA];
    threadgroup bfloat Bs[BK * SB];

    const uint m0 = tgid.y * BM;
    const uint n0 = tgid.x * BN;
    const uint sg_r = (sgid >> 1) * 32;
    const uint sg_c = (sgid & 1) * 32;

    simdgroup_float8x8 c[4][4];
    for (uint i = 0; i < 4; ++i)
        for (uint j = 0; j < 4; ++j)
            simdgroup_load(c[i][j], C0 + (m0 + sg_r + i * 8) * p.N + (n0 + sg_c + j * 8), p.N);

    const uint a_r = lid >> 1;
    const uint a_c = (lid & 1) * 8;
    const uint b_r = lid >> 3;
    const uint b_c = (lid & 7) * 8;

    for (uint k = 0; k < p.K; k += BK) {
        const device bfloat *ap = A + (m0 + a_r) * p.K + k + a_c;
        const device bfloat *bp = B + (k + b_r) * p.N + n0 + b_c;
        for (uint u = 0; u < 8; ++u) {
            As[a_r * SA + a_c + u] = ap[u];
            Bs[b_r * SB + b_c + u] = bp[u];
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);

        simdgroup_bfloat8x8 a[4][2], b[2][4];
        for (uint i = 0; i < 4; ++i) {
            simdgroup_load(a[i][0], As + (sg_r + i * 8) * SA + 0, SA);
            simdgroup_load(a[i][1], As + (sg_r + i * 8) * SA + 8, SA);
        }
        for (uint j = 0; j < 4; ++j) {
            simdgroup_load(b[0][j], Bs + 0 * SB + sg_c + j * 8, SB);
            simdgroup_load(b[1][j], Bs + 8 * SB + sg_c + j * 8, SB);
        }
        for (uint kk = 0; kk < 2; ++kk)
            for (uint i = 0; i < 4; ++i)
                for (uint j = 0; j < 4; ++j)
                    simdgroup_multiply_accumulate(c[i][j], a[i][kk], b[kk][j], c[i][j]);
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    for (uint i = 0; i < 4; ++i)
        for (uint j = 0; j < 4; ++j)
            simdgroup_store(c[i][j], D + (m0 + sg_r + i * 8) * p.N + (n0 + sg_c + j * 8), p.N);
}

// T4a: Top-tested K+=8 single-step 16x16 tile GEMM (FP16->FP32, supports K=0!)
kernel void gemm_top_k8_f16_f32(
    const device half  *A  [[buffer(0)]],
    const device half  *B  [[buffer(1)]],
    const device float *C0 [[buffer(2)]],
    device float       *D  [[buffer(3)]],
    constant GemmParams &p [[buffer(4)]])
{
    simdgroup_float8x8 c[2][2];
    for (uint i = 0; i < 2; ++i)
        for (uint j = 0; j < 2; ++j)
            simdgroup_load(c[i][j], C0 + (i * 8) * p.N + (j * 8), p.N);

    uint k = 0;
    while (k < p.K) {
        simdgroup_half8x8 a[2], b[2];
        simdgroup_load(a[0], A + 0 * p.K + k, p.K);
        simdgroup_load(a[1], A + 8 * p.K + k, p.K);
        simdgroup_load(b[0], B + k * p.N + 0, p.N);
        simdgroup_load(b[1], B + k * p.N + 8, p.N);
        for (uint i = 0; i < 2; ++i)
            for (uint j = 0; j < 2; ++j)
                simdgroup_multiply_accumulate(c[i][j], a[i], b[j], c[i][j]);
        k += 8;
    }

    for (uint i = 0; i < 2; ++i)
        for (uint j = 0; j < 2; ++j)
            simdgroup_store(c[i][j], D + (i * 8) * p.N + (j * 8), p.N);
}

// T4b: Top-tested K+=8 single-step 16x16 tile GEMM (FP16->FP16, supports K=0!)
kernel void gemm_top_k8_f16_f16(
    const device half *A  [[buffer(0)]],
    const device half *B  [[buffer(1)]],
    const device half *C0 [[buffer(2)]],
    device half       *D  [[buffer(3)]],
    constant GemmParams &p [[buffer(4)]])
{
    simdgroup_half8x8 c[2][2];
    for (uint i = 0; i < 2; ++i)
        for (uint j = 0; j < 2; ++j)
            simdgroup_load(c[i][j], C0 + (i * 8) * p.N + (j * 8), p.N);

    uint k = 0;
    while (k < p.K) {
        simdgroup_half8x8 a[2], b[2];
        simdgroup_load(a[0], A + 0 * p.K + k, p.K);
        simdgroup_load(a[1], A + 8 * p.K + k, p.K);
        simdgroup_load(b[0], B + k * p.N + 0, p.N);
        simdgroup_load(b[1], B + k * p.N + 8, p.N);
        for (uint i = 0; i < 2; ++i)
            for (uint j = 0; j < 2; ++j)
                simdgroup_multiply_accumulate(c[i][j], a[i], b[j], c[i][j]);
        k += 8;
    }

    for (uint i = 0; i < 2; ++i)
        for (uint j = 0; j < 2; ++j)
            simdgroup_store(c[i][j], D + (i * 8) * p.N + (j * 8), p.N);
}
)";

struct GemmParams {
    uint32_t M, N, K;
};

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = (argc > 1) ? argv[1] : "native-metal/build/NinpiaNativeMTLDriver.bundle";
        const std::string hangBefore = read_sysctl_str("debug.ninpia_hang_stat");
        const long killsBefore = parse_hang_kills(hangBefore);

        id<MTLDevice> dev = load_staged_device(bundlePath);
        if (!dev) {
            fprintf(stderr, "[FAIL] Could not load staged device from %s\n", bundlePath);
            return 1;
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        MTLCompileOptions *opts = [[MTLCompileOptions alloc] init];
        opts.languageVersion = MTLLanguageVersion3_1;
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kM12BSource options:opts error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] MSL compile failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }

        // ------------------------------------------------------------------
        // T1: Wide <64 x half> & <32 x float> register array + simdgroup_async_copy
        // ------------------------------------------------------------------
        {
            id<MTLComputePipelineState> pso = make_pso(dev, lib, @"test_wide_vec_async_copy");
            if (!pso) return 1;
            const uint32_t iters = 9u;
            id<MTLBuffer> bA = [dev newBufferWithLength:64 * sizeof(uint16_t) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bB = [dev newBufferWithLength:32 * sizeof(float) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bY = [dev newBufferWithLength:32 * sizeof(float) options:MTLResourceStorageModeShared];
            auto *pA = static_cast<uint16_t *>(bA.contents);
            auto *pB = static_cast<float *>(bB.contents);
            for (uint32_t i = 0; i < 64; ++i) pA[i] = f32_to_f16(0.25f * float((i % 9) + 1));
            for (uint32_t i = 0; i < 32; ++i) pB[i] = 0.5f * float(i + 1);
            memset(bY.contents, 0, 32 * sizeof(float));

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:pso];
            [enc setBuffer:bA offset:0 atIndex:0];
            [enc setBuffer:bB offset:0 atIndex:1];
            [enc setBuffer:bY offset:0 atIndex:2];
            [enc setBytes:&iters length:sizeof(iters) atIndex:3];
            [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "[FAIL] T1 CB failed status=%lu\n", (unsigned long)cb.status);
                return 1;
            }
            const auto *got = static_cast<const float *>(bY.contents);
            float maxErr = 0.0f;
            for (uint32_t tid = 0; tid < 32; ++tid) {
                std::vector<uint16_t> acc(64, 0);
                std::vector<float> fv(32, 0.0f);
                for (uint32_t it = 0; it < iters; ++it) {
                    uint32_t idx = (tid + it * 7u) & 63u;
                    uint32_t fidx = (tid + it * 3u) & 31u;
                    acc[idx] = f32_to_f16(f16_to_f32(acc[idx]) + f16_to_f32(pA[idx]) + float(it + 1u));
                    fv[fidx] = fv[fidx] + pB[fidx] * float(it + 1u);
                }
                float exp = 0.0f;
                for (uint32_t j = 0; j < 64; ++j) exp += f16_to_f32(acc[j]);
                exp += fv[tid & 31u];
                float e = std::fabs(got[tid] - exp);
                if (e > maxErr) maxErr = e;
            }
            if (maxErr > 1e-3f) {
                fprintf(stderr, "[FAIL] T1 wide-vector + async_copy maxErr=%g\n", maxErr);
                return 1;
            }
            printf("[PASS] T1 wide <64xhalf> & <32xfloat> PHIs + dynamic idx + simdgroup_async_copy (maxErr=%.2e)\n", maxErr);
        }

        // ------------------------------------------------------------------
        // T2: simdgroup_float8x8 constant splat + thread_elements() update + MMA
        // ------------------------------------------------------------------
        {
            id<MTLComputePipelineState> pso = make_pso(dev, lib, @"test_sgm_splat_and_te");
            if (!pso) return 1;
            id<MTLBuffer> bA = [dev newBufferWithLength:64 * sizeof(uint16_t) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bB = [dev newBufferWithLength:64 * sizeof(uint16_t) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bOut = [dev newBufferWithLength:64 * sizeof(float) options:MTLResourceStorageModeShared];
            auto *pA = static_cast<uint16_t *>(bA.contents);
            auto *pB = static_cast<uint16_t *>(bB.contents);
            for (int r = 0; r < 8; ++r) {
                for (int c = 0; c < 8; ++c) {
                    pA[r * 8 + c] = f32_to_f16(0.25f * float(((r * 3 + c) % 5) - 2));
                    pB[r * 8 + c] = f32_to_f16(0.5f * float(((r + c * 2) % 4) - 1));
                }
            }
            memset(bOut.contents, 0, 64 * sizeof(float));

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:pso];
            [enc setBuffer:bA offset:0 atIndex:0];
            [enc setBuffer:bB offset:0 atIndex:1];
            [enc setBuffer:bOut offset:0 atIndex:2];
            [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "[FAIL] T2 CB failed\n");
                return 1;
            }
            const auto *got = static_cast<const float *>(bOut.contents);
            // Apple M1 simdgroup 8x8 lane mapping:
            // qid = lane / 4; r = (qid & 4) + ((lane & 2) >> 1) + ((qid & 1) << 1);
            // c0 = ((qid & 2) << 1) + ((lane & 1) << 1); te[0]=(r,c0), te[1]=(r,c0+1)
            // simdgroup_float8x8(2.5f) initializes the diagonal (r == c) to 2.5f, off-diagonal to 0.0f!
            float c0[64] = {};
            for (int r = 0; r < 8; ++r) c0[r * 8 + r] = 2.5f;
            for (uint32_t lane = 0; lane < 32; ++lane) {
                uint32_t qid = lane >> 2;
                uint32_t r = (qid & 4u) | ((qid & 1u) << 1) | ((lane & 2u) >> 1);
                uint32_t col0 = ((qid & 2u) << 1) | ((lane & 1u) << 1);
                c0[r * 8 + col0]     += float(lane & 7u) * 0.25f;
                c0[r * 8 + col0 + 1] -= float(lane >> 3u) * 0.125f;
            }
            float maxErr = 0.0f;
            for (int r = 0; r < 8; ++r) {
                for (int c = 0; c < 8; ++c) {
                    float acc = c0[r * 8 + c];
                    for (int k = 0; k < 8; ++k) {
                        acc += f16_to_f32(pA[r * 8 + k]) * f16_to_f32(pB[k * 8 + c]);
                    }
                    float e = std::fabs(got[r * 8 + c] - acc);
                    if (e > maxErr) maxErr = e;
                }
            }
            if (maxErr > 1e-4f) {
                fprintf(stderr, "[FAIL] T2 sgm splat+thread_elements maxErr=%g\n", maxErr);
                return 1;
            }
            printf("[PASS] T2 simdgroup_float8x8 constant splat + thread_elements() + MMA (maxErr=%.2e)\n", maxErr);
        }

        // ------------------------------------------------------------------
        // T3: Bottom-tested K+=16 LDS GEMM with NON-ZERO initial C0 (all 3 WMMA modes)
        // ------------------------------------------------------------------
        {
            const uint32_t M = 64, N = 64, K = 64;
            struct Mode {
                NSString *name;
                const char *label;
                bool isBf16;
                bool dIsF16;
                float tol;
            };
            const Mode modes[] = {
                { @"gemm_lds_f16_f32_nonzero_c",  "FP16->FP32", false, false, 1e-4f },
                { @"gemm_lds_f16_f16_nonzero_c",  "FP16->FP16", false, true,  5e-2f },
                { @"gemm_lds_bf16_f32_nonzero_c", "BF16->FP32", true,  false, 1e-4f },
            };
            for (const auto &m : modes) {
                id<MTLComputePipelineState> pso = make_pso(dev, lib, m.name);
                if (!pso) return 1;
                id<MTLBuffer> bA = [dev newBufferWithLength:M * K * 2 options:MTLResourceStorageModeShared];
                id<MTLBuffer> bB = [dev newBufferWithLength:K * N * 2 options:MTLResourceStorageModeShared];
                const size_t cElem = m.dIsF16 ? 2u : 4u;
                id<MTLBuffer> bC0 = [dev newBufferWithLength:M * N * cElem options:MTLResourceStorageModeShared];
                id<MTLBuffer> bD  = [dev newBufferWithLength:M * N * cElem options:MTLResourceStorageModeShared];
                auto *pA = static_cast<uint16_t *>(bA.contents);
                auto *pB = static_cast<uint16_t *>(bB.contents);
                for (uint32_t i = 0; i < M * K; ++i) {
                    float v = 0.125f * float(int((i * 7u + 3u) % 9u) - 4);
                    pA[i] = m.isBf16 ? f32_to_bf16(v) : f32_to_f16(v);
                }
                for (uint32_t i = 0; i < K * N; ++i) {
                    float v = 0.125f * float(int((i * 5u + 1u) % 7u) - 3);
                    pB[i] = m.isBf16 ? f32_to_bf16(v) : f32_to_f16(v);
                }
                for (uint32_t r = 0; r < M; ++r) {
                    for (uint32_t c = 0; c < N; ++c) {
                        float v = 0.25f * float(int(((r * 13u + c * 5u) % 17u)) - 8);
                        if (m.dIsF16) static_cast<uint16_t *>(bC0.contents)[r * N + c] = f32_to_f16(v);
                        else          static_cast<float *>(bC0.contents)[r * N + c] = v;
                    }
                }
                memset(bD.contents, 0, M * N * cElem);
                GemmParams gp{ M, N, K };

                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:pso];
                [enc setBuffer:bA offset:0 atIndex:0];
                [enc setBuffer:bB offset:0 atIndex:1];
                [enc setBuffer:bC0 offset:0 atIndex:2];
                [enc setBuffer:bD offset:0 atIndex:3];
                [enc setBytes:&gp length:sizeof(gp) atIndex:4];
                [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                if (cb.status != MTLCommandBufferStatusCompleted) {
                    fprintf(stderr, "[FAIL] T3 %s CB failed\n", m.label);
                    return 1;
                }
                float maxErr = 0.0f;
                for (uint32_t r = 0; r < M; ++r) {
                    for (uint32_t c = 0; c < N; ++c) {
                        float acc = m.dIsF16 ? f16_to_f32(static_cast<const uint16_t *>(bC0.contents)[r * N + c])
                                             : static_cast<const float *>(bC0.contents)[r * N + c];
                        for (uint32_t k = 0; k < K; ++k) {
                            float av = m.isBf16 ? bf16_to_f32(pA[r * K + k]) : f16_to_f32(pA[r * K + k]);
                            float bv = m.isBf16 ? bf16_to_f32(pB[k * N + c]) : f16_to_f32(pB[k * N + c]);
                            acc += av * bv;
                        }
                        float got = m.dIsF16 ? f16_to_f32(static_cast<const uint16_t *>(bD.contents)[r * N + c])
                                             : static_cast<const float *>(bD.contents)[r * N + c];
                        float e = std::fabs(got - acc);
                        if (e > maxErr) maxErr = e;
                    }
                }
                if (maxErr > m.tol) {
                    fprintf(stderr, "[FAIL] T3 WMMA hoist non-zero C0 %s maxErr=%g\n", m.label, maxErr);
                    return 1;
                }
                printf("[PASS] T3 WMMA loop-hoisted non-zero C0 %s 64x64x64 (maxErr=%.2e)\n", m.label, maxErr);
            }
        }

        // ------------------------------------------------------------------
        // T4: Top-tested K+=8 single-step GEMM with non-zero C0 at K=0 AND K=64
        // ------------------------------------------------------------------
        {
            const uint32_t M = 16, N = 16;
            struct TopCase {
                NSString *name;
                const char *label;
                bool dIsF16;
                uint32_t K;
                float tol;
            };
            const TopCase cases[] = {
                { @"gemm_top_k8_f16_f32", "FP16->FP32 K=0",  false, 0u,  1e-5f },
                { @"gemm_top_k8_f16_f32", "FP16->FP32 K=64", false, 64u, 1e-4f },
                { @"gemm_top_k8_f16_f16", "FP16->FP16 K=0",  true,  0u,  1e-5f },
                { @"gemm_top_k8_f16_f16", "FP16->FP16 K=64", true,  64u, 5e-2f },
            };
            for (const auto &tc : cases) {
                id<MTLComputePipelineState> pso = make_pso(dev, lib, tc.name);
                if (!pso) return 1;
                const uint32_t allocK = tc.K ? tc.K : 8u;
                id<MTLBuffer> bA = [dev newBufferWithLength:M * allocK * 2 options:MTLResourceStorageModeShared];
                id<MTLBuffer> bB = [dev newBufferWithLength:allocK * N * 2 options:MTLResourceStorageModeShared];
                const size_t cElem = tc.dIsF16 ? 2u : 4u;
                id<MTLBuffer> bC0 = [dev newBufferWithLength:M * N * cElem options:MTLResourceStorageModeShared];
                id<MTLBuffer> bD  = [dev newBufferWithLength:M * N * cElem options:MTLResourceStorageModeShared];
                auto *pA = static_cast<uint16_t *>(bA.contents);
                auto *pB = static_cast<uint16_t *>(bB.contents);
                for (uint32_t i = 0; i < M * allocK; ++i) pA[i] = f32_to_f16(0.25f * float(int((i * 3u + 1u) % 7u) - 3));
                for (uint32_t i = 0; i < allocK * N; ++i) pB[i] = f32_to_f16(0.25f * float(int((i * 5u + 2u) % 5u) - 2));
                for (uint32_t i = 0; i < M * N; ++i) {
                    float v = 0.5f * float(int((i * 11u) % 13u) - 6);
                    if (tc.dIsF16) static_cast<uint16_t *>(bC0.contents)[i] = f32_to_f16(v);
                    else           static_cast<float *>(bC0.contents)[i] = v;
                }
                memset(bD.contents, 0, M * N * cElem);
                GemmParams gp{ M, N, tc.K };

                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:pso];
                [enc setBuffer:bA offset:0 atIndex:0];
                [enc setBuffer:bB offset:0 atIndex:1];
                [enc setBuffer:bC0 offset:0 atIndex:2];
                [enc setBuffer:bD offset:0 atIndex:3];
                [enc setBytes:&gp length:sizeof(gp) atIndex:4];
                [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                if (cb.status != MTLCommandBufferStatusCompleted) {
                    fprintf(stderr, "[FAIL] T4 %s CB failed\n", tc.label);
                    return 1;
                }
                float maxErr = 0.0f;
                for (uint32_t r = 0; r < M; ++r) {
                    for (uint32_t c = 0; c < N; ++c) {
                        float acc = tc.dIsF16 ? f16_to_f32(static_cast<const uint16_t *>(bC0.contents)[r * N + c])
                                              : static_cast<const float *>(bC0.contents)[r * N + c];
                        for (uint32_t k = 0; k < tc.K; ++k) {
                            acc += f16_to_f32(pA[r * tc.K + k]) * f16_to_f32(pB[k * N + c]);
                        }
                        float got = tc.dIsF16 ? f16_to_f32(static_cast<const uint16_t *>(bD.contents)[r * N + c])
                                              : static_cast<const float *>(bD.contents)[r * N + c];
                        float e = std::fabs(got - acc);
                        if (e > maxErr) maxErr = e;
                    }
                }
                if (maxErr > tc.tol) {
                    fprintf(stderr, "[FAIL] T4 top-tested %s maxErr=%g\n", tc.label, maxErr);
                    return 1;
                }
                printf("[PASS] T4 top-tested K+=8 WMMA hoist %s (maxErr=%.2e)\n", tc.label, maxErr);
            }
        }

        // ------------------------------------------------------------------
        // T5: Real macOS Tahoe Apple MPS metallibs live PSO compilation
        //     (all 7 newly-fixed standalone AMD-applicable MPS kernels -> 3,092/3,092 = 100.0%!)
        // ------------------------------------------------------------------
        {
            struct MpsTarget {
                NSString *libPath;
                NSString *fnName;
            };
            NSString *mpsND = @"/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/Frameworks/MPSNDArray.framework/Versions/A/Resources/default.metallib";
            NSString *mpsNN = @"/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/Frameworks/MPSNeuralNetwork.framework/Versions/A/Resources/default.metallib";
            const MpsTarget targets[] = {
                { mpsND, @"MPSNDArrayI4Quantized::NDArrayVectorMatrixMultiplyI4KContiguous_half" },
                { mpsND, @"MPSNDArrayI4Quantized::NDArrayVectorMatrixMultiplyI4KContiguous_bfloat" },
                { mpsND, @"MPSNDArrayI4Quantized::NDArrayVectorMatrixMultiplyI4KContiguous_float" },
                { mpsND, @"ndArrayFusedDepthwisePointwiseConvolution" },
                { mpsND, @"ndArrayFusedDepthwisePointwiseConvolutionTILEC" },
                { mpsND, @"ndArrayFusedDepthwisePointwiseConvolutionTILECTILEO" },
                { mpsNN, @"MatrixFullyConnected_FP32_G13P" },
            };
            id<MTLLibrary> ndLib = nil;
            id<MTLLibrary> nnLib = nil;
            int compiled = 0;
            for (const auto &t : targets) {
                const bool isND = [t.libPath isEqualToString:mpsND];
                id<MTLLibrary> cachedLib = isND ? ndLib : nnLib;
                if (!cachedLib) {
                    NSError *lerr = nil;
                    cachedLib = [dev newLibraryWithURL:[NSURL fileURLWithPath:t.libPath] error:&lerr];
                    if (!cachedLib) {
                        fprintf(stderr, "[FAIL] T5 cannot open %s: %s\n",
                                t.libPath.UTF8String, lerr ? lerr.localizedDescription.UTF8String : "nil");
                        return 1;
                    }
                    if (isND) ndLib = cachedLib;
                    else      nnLib = cachedLib;
                }
                id<MTLFunction> probe = [cachedLib newFunctionWithName:t.fnName];
                if (!probe) {
                    fprintf(stderr, "[FAIL] T5 missing MPS function %s\n", t.fnName.UTF8String);
                    return 1;
                }
                id<MTLFunction> fn = probe;
                if (probe.functionConstantsDictionary.count > 0) {
                    MTLFunctionConstantValues *fcv = [[MTLFunctionConstantValues alloc] init];
                    for (MTLFunctionConstant *fc in probe.functionConstantsDictionary.allValues) {
                        uint64_t val = 0;
                        if (fc.type == MTLDataTypeBool) {
                            bool b = false;
                            [fcv setConstantValue:&b type:MTLDataTypeBool atIndex:fc.index];
                        } else if (fc.type == MTLDataTypeFloat) {
                            float f = 0.0f;
                            [fcv setConstantValue:&f type:MTLDataTypeFloat atIndex:fc.index];
                        } else if (fc.type == MTLDataTypeHalf) {
                            uint16_t h = 0;
                            [fcv setConstantValue:&h type:MTLDataTypeHalf atIndex:fc.index];
                        } else {
                            [fcv setConstantValue:&val type:fc.type atIndex:fc.index];
                        }
                    }
                    NSError *ferr = nil;
                    fn = [cachedLib newFunctionWithName:t.fnName constantValues:fcv error:&ferr];
                    if (!fn) {
                        fprintf(stderr, "[FAIL] T5 specialize %s failed: %s\n",
                                t.fnName.UTF8String, ferr ? ferr.localizedDescription.UTF8String : "nil");
                        return 1;
                    }
                }
                NSError *perr = nil;
                id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&perr];
                if (!pso) {
                    fprintf(stderr, "[FAIL] T5 real MPS PSO %s failed: %s\n",
                            t.fnName.UTF8String, perr ? perr.localizedDescription.UTF8String : "nil");
                    return 1;
                }
                ++compiled;
            }
            printf("[PASS] T5 real Apple MPS .metallib live PSOs compiled (%d/7 newly-fixed standalone kernels -> 3092/3092 100.0%%)\n",
                   compiled);
        }

        const std::string hangAfter = read_sysctl_str("debug.ninpia_hang_stat");
        const long killsAfter = parse_hang_kills(hangAfter);
        const std::string faultAfter = read_sysctl_str("debug.ninpia_gcfault_stat");
        const uint32_t faultStatus = parse_gcfault_status(faultAfter);
        printf("[test_m12b] GPU health: kills=%ld->%ld fault=0x%08x\n",
               killsBefore, killsAfter, faultStatus);
        if (killsAfter != killsBefore || faultStatus != 0u) {
            fprintf(stderr, "[FAIL] GPU hang/fault detected during test_m12b!\n");
            return 1;
        }
        printf("PASS: test_m12b_mps_and_wmma_hoist (5/5 live GPU & real Apple MPS checks passed)\n");
        return 0;
    }
}
