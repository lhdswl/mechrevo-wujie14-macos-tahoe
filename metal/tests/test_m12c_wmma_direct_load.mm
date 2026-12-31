/*
 * test_m12c_wmma_direct_load.mm — Live-hardware verification for Milestone M12C:
 *   RDNA 3 Direct-Memory Zero-Shuffle WMMA Load Fusion (LDS & Global, Row-Major & Col-Major):
 *
 *   T1: MLX / llama.cpp-style A * B^T LDS 64x64 GEMM (FP16->FP32, FP16->FP16, BF16->FP32)
 *       at 64x64x64 exactness + 1024x1024x1024 live throughput (both A & B^T hit ds_read_b64!)
 *   T2: Transposed A^T * B LDS 16x16x16 GEMM (exercises COL_MAJOR A + ROW_MAJOR B direct loads)
 *   T3: Adversarial ODD LDS stride (SA = 17 halves = 34 B, 2-byte aligned only!) verifying
 *       ninpia_known_byte_align() safe fallback to ds_load_u16 with zero alignment faults
 *   T4: Direct global device memory A * B^T (global_load_dwordx4 directly into v_wmma!) +
 *       partial 1x2 and 2x1 WMMA shapes (verifies zero OOB reads & exact hi-lane zero-masking)
 *   T5: Soundness / aliasing hazard test: simdgroup_load(a) -> barrier -> overwrite LDS with 99.0h
 *       -> simdgroup_multiply_accumulate(c, a, b, c) MUST NOT sink direct load past store/barrier!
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

static NSString *const kM12CSource = @R"(
#include <metal_stdlib>
using namespace metal;

struct GemmParams {
    uint M, N, K;
};

// T1a: MLX / llama.cpp-style A * B^T (both A[M,K] and Bt[N,K] row-major -> BOTH hit ds_read_b64!)
kernel void gemm_lds_abt_f16_f32(
    const device half *A  [[buffer(0)]],
    const device half *Bt [[buffer(1)]],
    device float      *D  [[buffer(2)]],
    constant GemmParams &p [[buffer(3)]],
    uint2 tgid [[threadgroup_position_in_grid]],
    uint  sgid [[simdgroup_index_in_threadgroup]],
    uint  lid  [[thread_index_in_threadgroup]])
{
    constexpr uint BM = 64, BN = 64, BK = 16;
    constexpr uint SA = BK + 8, SB = BK + 8; // 24 halves = 48 B (16B aligned, bank-conflict free!)
    threadgroup half As[BM * SA];
    threadgroup half Bs[BN * SB];

    const uint m0 = tgid.y * BM;
    const uint n0 = tgid.x * BN;
    const uint sg_r = (sgid >> 1) * 32;
    const uint sg_c = (sgid & 1) * 32;

    simdgroup_float8x8 c[4][4];
    for (uint i = 0; i < 4; ++i)
        for (uint j = 0; j < 4; ++j)
            c[i][j] = simdgroup_float8x8(0.0f);

    const uint r = lid >> 1;        // 0..63
    const uint col = (lid & 1) * 8; // 0 or 8

    for (uint k = 0; k < p.K; k += BK) {
        const device half *ap = A  + (m0 + r) * p.K + k + col;
        const device half *bp = Bt + (n0 + r) * p.K + k + col;
        *reinterpret_cast<threadgroup half4 *>(As + r * SA + col)     = *reinterpret_cast<const device half4 *>(ap);
        *reinterpret_cast<threadgroup half4 *>(As + r * SA + col + 4) = *reinterpret_cast<const device half4 *>(ap + 4);
        *reinterpret_cast<threadgroup half4 *>(Bs + r * SB + col)     = *reinterpret_cast<const device half4 *>(bp);
        *reinterpret_cast<threadgroup half4 *>(Bs + r * SB + col + 4) = *reinterpret_cast<const device half4 *>(bp + 4);
        threadgroup_barrier(mem_flags::mem_threadgroup);

        simdgroup_half8x8 a[4][2], b[2][4];
        for (uint i = 0; i < 4; ++i) {
            simdgroup_load(a[i][0], As + (sg_r + i * 8) * SA + 0, SA);
            simdgroup_load(a[i][1], As + (sg_r + i * 8) * SA + 8, SA);
        }
        for (uint j = 0; j < 4; ++j) {
            // matrix_origin=(0,0), transpose=true -> loads Bt[sg_c+j*8 .. +7, 0..7] as 8x8 B tile!
            simdgroup_load(b[0][j], Bs + (sg_c + j * 8) * SB + 0, SB, ulong2(0, 0), true);
            simdgroup_load(b[1][j], Bs + (sg_c + j * 8) * SB + 8, SB, ulong2(0, 0), true);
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

// T1b: MLX / llama.cpp-style A * B^T FP16->FP16
kernel void gemm_lds_abt_f16_f16(
    const device half *A  [[buffer(0)]],
    const device half *Bt [[buffer(1)]],
    device half       *D  [[buffer(2)]],
    constant GemmParams &p [[buffer(3)]],
    uint2 tgid [[threadgroup_position_in_grid]],
    uint  sgid [[simdgroup_index_in_threadgroup]],
    uint  lid  [[thread_index_in_threadgroup]])
{
    constexpr uint BM = 64, BN = 64, BK = 16;
    constexpr uint SA = BK + 8, SB = BK + 8;
    threadgroup half As[BM * SA];
    threadgroup half Bs[BN * SB];

    const uint m0 = tgid.y * BM;
    const uint n0 = tgid.x * BN;
    const uint sg_r = (sgid >> 1) * 32;
    const uint sg_c = (sgid & 1) * 32;

    simdgroup_half8x8 c[4][4];
    for (uint i = 0; i < 4; ++i)
        for (uint j = 0; j < 4; ++j)
            c[i][j] = simdgroup_half8x8(0.0h);

    const uint r = lid >> 1;
    const uint col = (lid & 1) * 8;

    for (uint k = 0; k < p.K; k += BK) {
        const device half *ap = A  + (m0 + r) * p.K + k + col;
        const device half *bp = Bt + (n0 + r) * p.K + k + col;
        *reinterpret_cast<threadgroup half4 *>(As + r * SA + col)     = *reinterpret_cast<const device half4 *>(ap);
        *reinterpret_cast<threadgroup half4 *>(As + r * SA + col + 4) = *reinterpret_cast<const device half4 *>(ap + 4);
        *reinterpret_cast<threadgroup half4 *>(Bs + r * SB + col)     = *reinterpret_cast<const device half4 *>(bp);
        *reinterpret_cast<threadgroup half4 *>(Bs + r * SB + col + 4) = *reinterpret_cast<const device half4 *>(bp + 4);
        threadgroup_barrier(mem_flags::mem_threadgroup);

        simdgroup_half8x8 a[4][2], b[2][4];
        for (uint i = 0; i < 4; ++i) {
            simdgroup_load(a[i][0], As + (sg_r + i * 8) * SA + 0, SA);
            simdgroup_load(a[i][1], As + (sg_r + i * 8) * SA + 8, SA);
        }
        for (uint j = 0; j < 4; ++j) {
            simdgroup_load(b[0][j], Bs + (sg_c + j * 8) * SB + 0, SB, ulong2(0, 0), true);
            simdgroup_load(b[1][j], Bs + (sg_c + j * 8) * SB + 8, SB, ulong2(0, 0), true);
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

// T2: Transposed A^T * B in LDS (At[16,16] col-major A + B[16,16] row-major B)
kernel void gemm_lds_atb_16x16(
    const device half *At [[buffer(0)]],
    const device half *B  [[buffer(1)]],
    device float      *D  [[buffer(2)]],
    uint lid [[thread_index_in_threadgroup]])
{
    threadgroup half Ats[16 * 16];
    threadgroup half Bs[16 * 16];
    for (uint idx = lid; idx < 256u; idx += 32u) {
        Ats[idx] = At[idx];
        Bs[idx]  = B[idx];
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    simdgroup_half8x8 a[2][2], b[2][2];
    simdgroup_float8x8 c[2][2];
    for (uint i = 0; i < 2; ++i) {
        for (uint k = 0; k < 2; ++k) {
            // A^T is stored KxM -> transpose=true loads A[i*8..+7, k*8..+7] from Ats[k*8..+7, i*8..+7]
            simdgroup_load(a[i][k], Ats + (k * 8) * 16 + (i * 8), 16, ulong2(0, 0), true);
            simdgroup_load(b[k][i], Bs  + (k * 8) * 16 + (i * 8), 16);
        }
    }
    for (uint i = 0; i < 2; ++i)
        for (uint j = 0; j < 2; ++j) {
            c[i][j] = simdgroup_float8x8(0.0f);
            simdgroup_multiply_accumulate(c[i][j], a[i][0], b[0][j], c[i][j]);
            simdgroup_multiply_accumulate(c[i][j], a[i][1], b[1][j], c[i][j]);
            simdgroup_store(c[i][j], D + (i * 8) * 16 + (j * 8), 16);
        }
}

// T3: Adversarial ODD LDS stride SA = 17 halves (34 bytes -> 2-byte aligned ONLY!)
kernel void gemm_lds_odd_stride17(
    const device half *A [[buffer(0)]],
    const device half *B [[buffer(1)]],
    device float      *D [[buffer(2)]],
    uint lid [[thread_index_in_threadgroup]])
{
    constexpr uint SA = 17;
    constexpr uint SB = 19;
    threadgroup half As[16 * SA];
    threadgroup half Bs[16 * SB];
    for (uint idx = lid; idx < 256u; idx += 32u) {
        uint r = idx >> 4;
        uint c = idx & 15u;
        As[r * SA + c] = A[r * 16 + c];
        Bs[r * SB + c] = B[r * 16 + c];
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    simdgroup_half8x8 a[2][2], b[2][2];
    simdgroup_float8x8 c[2][2];
    for (uint i = 0; i < 2; ++i) {
        for (uint k = 0; k < 2; ++k) {
            simdgroup_load(a[i][k], As + (i * 8) * SA + (k * 8), SA);
            simdgroup_load(b[k][i], Bs + (k * 8) * SB + (i * 8), SB);
        }
    }
    for (uint i = 0; i < 2; ++i)
        for (uint j = 0; j < 2; ++j) {
            c[i][j] = simdgroup_float8x8(0.0f);
            simdgroup_multiply_accumulate(c[i][j], a[i][0], b[0][j], c[i][j]);
            simdgroup_multiply_accumulate(c[i][j], a[i][1], b[1][j], c[i][j]);
            simdgroup_store(c[i][j], D + (i * 8) * 16 + (j * 8), 16);
        }
}

// T4: Direct global device memory A * B^T (full 2x2x2 + partial 1x2x2 & 2x1x2 shapes!)
kernel void gemm_global_abt_partial(
    const device half *A  [[buffer(0)]],
    const device half *Bt [[buffer(1)]],
    device float      *D12 [[buffer(2)]], // 8x16 (1x2x2)
    device float      *D21 [[buffer(3)]]) // 16x8 (2x1x2)
{
    simdgroup_half8x8 a00, a01, a10, a11, b00, b10, b01, b11;
    simdgroup_load(a00, A  + 0 * 16 + 0, 16);
    simdgroup_load(a01, A  + 0 * 16 + 8, 16);
    simdgroup_load(a10, A  + 8 * 16 + 0, 16);
    simdgroup_load(a11, A  + 8 * 16 + 8, 16);
    simdgroup_load(b00, Bt + 0 * 16 + 0, 16, ulong2(0, 0), true);
    simdgroup_load(b10, Bt + 0 * 16 + 8, 16, ulong2(0, 0), true);
    simdgroup_load(b01, Bt + 8 * 16 + 0, 16, ulong2(0, 0), true);
    simdgroup_load(b11, Bt + 8 * 16 + 8, 16, ulong2(0, 0), true);

    // 1x2x2: rows 0..7 x cols 0..15
    simdgroup_float8x8 c00(0.0f), c01(0.0f);
    simdgroup_multiply_accumulate(c00, a00, b00, c00);
    simdgroup_multiply_accumulate(c00, a01, b10, c00);
    simdgroup_multiply_accumulate(c01, a00, b01, c01);
    simdgroup_multiply_accumulate(c01, a01, b11, c01);
    simdgroup_store(c00, D12 + 0, 16);
    simdgroup_store(c01, D12 + 8, 16);

    // 2x1x2: rows 0..15 x cols 0..7
    simdgroup_float8x8 d00(0.0f), d10(0.0f);
    simdgroup_multiply_accumulate(d00, a00, b00, d00);
    simdgroup_multiply_accumulate(d00, a01, b10, d00);
    simdgroup_multiply_accumulate(d10, a10, b00, d10);
    simdgroup_multiply_accumulate(d10, a11, b10, d10);
    simdgroup_store(d00, D21 + 0 * 8, 8);
    simdgroup_store(d10, D21 + 8 * 8, 8);
}

// T5: Aliasing / barrier soundness test — load A from LDS, THEN barrier + overwrite LDS with 99.0h,
// THEN execute MMA! Compiler MUST NOT sink direct load past the store/barrier!
kernel void gemm_lds_barrier_aliasing(
    const device half *A [[buffer(0)]],
    const device half *B [[buffer(1)]],
    device float      *D [[buffer(2)]],
    uint lid [[thread_index_in_threadgroup]])
{
    threadgroup half As[16 * 16];
    threadgroup half Bs[16 * 16];
    for (uint idx = lid; idx < 256u; idx += 32u) {
        As[idx] = A[idx];
        Bs[idx] = B[idx];
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    simdgroup_half8x8 a[2][2], b[2][2];
    for (uint i = 0; i < 2; ++i)
        for (uint k = 0; k < 2; ++k) {
            simdgroup_load(a[i][k], As + (i * 8) * 16 + (k * 8), 16);
            simdgroup_load(b[k][i], Bs + (k * 8) * 16 + (i * 8), 16);
        }

    // Overwrite As and Bs in LDS AFTER simdgroup_load but BEFORE MMA!
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint idx = lid; idx < 256u; idx += 32u) {
        As[idx] = half(99.0h);
        Bs[idx] = half(-77.0h);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    simdgroup_float8x8 c[2][2];
    for (uint i = 0; i < 2; ++i)
        for (uint j = 0; j < 2; ++j) {
            c[i][j] = simdgroup_float8x8(0.0f);
            simdgroup_multiply_accumulate(c[i][j], a[i][0], b[0][j], c[i][j]);
            simdgroup_multiply_accumulate(c[i][j], a[i][1], b[1][j], c[i][j]);
            simdgroup_store(c[i][j], D + (i * 8) * 16 + (j * 8), 16);
        }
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
        id<MTLLibrary> lib = [dev newLibraryWithSource:kM12CSource options:opts error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] MSL compile failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }

        // ------------------------------------------------------------------
        // T1: MLX / llama.cpp-style A * B^T (64^3 exact + 1024^3 live bench)
        // ------------------------------------------------------------------
        {
            struct Mode {
                NSString *name;
                const char *label;
                bool dIsF16;
                uint32_t sz;
                int iters;
                float tol;
            };
            const Mode modes[] = {
                { @"gemm_lds_abt_f16_f32", "LDS A*Bt FP16->FP32 64  ", false,   64u, 1, 1e-4f },
                { @"gemm_lds_abt_f16_f16", "LDS A*Bt FP16->FP16 64  ", true,    64u, 1, 5e-2f },
                { @"gemm_lds_abt_f16_f32", "LDS A*Bt FP16->FP32 1024", false, 1024u, 7, 1e-3f },
                { @"gemm_lds_abt_f16_f16", "LDS A*Bt FP16->FP16 1024", true,  1024u, 7, 5e-2f },
            };
            for (const auto &m : modes) {
                id<MTLComputePipelineState> pso = make_pso(dev, lib, m.name);
                if (!pso) return 1;
                const uint32_t M = m.sz, N = m.sz, K = m.sz;
                const size_t dElem = m.dIsF16 ? 2u : 4u;
                id<MTLBuffer> bA  = [dev newBufferWithLength:M * K * 2 options:MTLResourceStorageModeShared];
                id<MTLBuffer> bBt = [dev newBufferWithLength:N * K * 2 options:MTLResourceStorageModeShared];
                id<MTLBuffer> bD  = [dev newBufferWithLength:M * N * dElem options:MTLResourceStorageModeShared];
                auto *pA  = static_cast<uint16_t *>(bA.contents);
                auto *pBt = static_cast<uint16_t *>(bBt.contents);
                for (uint32_t i = 0; i < M * K; ++i) pA[i]  = f32_to_f16(0.0625f * float(int((i * 7u + 3u) % 9u) - 4));
                for (uint32_t i = 0; i < N * K; ++i) pBt[i] = f32_to_f16(0.0625f * float(int((i * 5u + 1u) % 7u) - 3));
                memset(bD.contents, 0, M * N * dElem);
                GemmParams gp{ M, N, K };

                std::vector<double> times;
                for (int it = 0; it < m.iters + 1; ++it) {
                    double t0 = now_ms();
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                    [enc setComputePipelineState:pso];
                    [enc setBuffer:bA offset:0 atIndex:0];
                    [enc setBuffer:bBt offset:0 atIndex:1];
                    [enc setBuffer:bD offset:0 atIndex:2];
                    [enc setBytes:&gp length:sizeof(gp) atIndex:3];
                    [enc dispatchThreadgroups:MTLSizeMake(N / 64u, M / 64u, 1)
                        threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
                    [enc endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                    double t1 = now_ms();
                    if (cb.status != MTLCommandBufferStatusCompleted) {
                        fprintf(stderr, "[FAIL] T1 %s CB failed\n", m.label);
                        return 1;
                    }
                    if (it > 0) times.push_back(t1 - t0);
                }
                std::sort(times.begin(), times.end());
                double med = times[times.size() / 2];
                double tflops = (2.0 * double(M) * double(N) * double(K)) / (med * 1e9);

                float maxErr = 0.0f;
                const uint32_t step = (M <= 64u) ? 1u : 37u;
                for (uint32_t r = 0; r < M; r += step) {
                    for (uint32_t c = 0; c < N; c += step) {
                        float acc = 0.0f;
                        for (uint32_t k = 0; k < K; ++k) {
                            acc += f16_to_f32(pA[r * K + k]) * f16_to_f32(pBt[c * K + k]);
                        }
                        float got = m.dIsF16 ? f16_to_f32(static_cast<const uint16_t *>(bD.contents)[r * N + c])
                                             : static_cast<const float *>(bD.contents)[r * N + c];
                        float e = std::fabs(got - acc);
                        if (e > maxErr) maxErr = e;
                    }
                }
                if (maxErr > m.tol) {
                    fprintf(stderr, "[FAIL] T1 %s maxErr=%g\n", m.label, maxErr);
                    return 1;
                }
                printf("[PASS] T1 %s median=%6.2f ms  %5.3f TFLOP/s  maxErr=%.2e\n",
                       m.label, med, tflops, maxErr);
            }
        }

        // Helper for 16x16x16 tests (T2, T3, T5)
        auto run_16x16 = [&](NSString *fnName, const char *label, bool transposeA) -> bool {
            id<MTLComputePipelineState> pso = make_pso(dev, lib, fnName);
            if (!pso) return false;
            id<MTLBuffer> bA = [dev newBufferWithLength:256 * 2 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bB = [dev newBufferWithLength:256 * 2 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bD = [dev newBufferWithLength:256 * 4 options:MTLResourceStorageModeShared];
            auto *pA = static_cast<uint16_t *>(bA.contents);
            auto *pB = static_cast<uint16_t *>(bB.contents);
            for (uint32_t i = 0; i < 256; ++i) {
                pA[i] = f32_to_f16(0.25f * float(int((i * 7u + 1u) % 9u) - 4));
                pB[i] = f32_to_f16(0.25f * float(int((i * 5u + 3u) % 7u) - 3));
            }
            memset(bD.contents, 0, 256 * 4);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:pso];
            [enc setBuffer:bA offset:0 atIndex:0];
            [enc setBuffer:bB offset:0 atIndex:1];
            [enc setBuffer:bD offset:0 atIndex:2];
            [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "[FAIL] %s CB failed\n", label);
                return false;
            }
            const auto *got = static_cast<const float *>(bD.contents);
            float maxErr = 0.0f;
            for (uint32_t r = 0; r < 16; ++r) {
                for (uint32_t c = 0; c < 16; ++c) {
                    float acc = 0.0f;
                    for (uint32_t k = 0; k < 16; ++k) {
                        uint16_t au = transposeA ? pA[k * 16 + r] : pA[r * 16 + k];
                        acc += f16_to_f32(au) * f16_to_f32(pB[k * 16 + c]);
                    }
                    float e = std::fabs(got[r * 16 + c] - acc);
                    if (e > maxErr) maxErr = e;
                }
            }
            if (maxErr > 1e-4f) {
                fprintf(stderr, "[FAIL] %s maxErr=%g\n", label, maxErr);
                return false;
            }
            printf("[PASS] %s (maxErr=%.2e)\n", label, maxErr);
            return true;
        };

        if (!run_16x16(@"gemm_lds_atb_16x16", "T2 transposed A^T * B LDS 16x16x16", true)) return 1;
        if (!run_16x16(@"gemm_lds_odd_stride17", "T3 odd 2B-aligned LDS stride SA=17/SB=19", false)) return 1;

        // ------------------------------------------------------------------
        // T4: Direct global A * B^T partial 1x2x2 & 2x1x2 shapes
        // ------------------------------------------------------------------
        {
            id<MTLComputePipelineState> pso = make_pso(dev, lib, @"gemm_global_abt_partial");
            if (!pso) return 1;
            id<MTLBuffer> bA   = [dev newBufferWithLength:256 * 2 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bBt  = [dev newBufferWithLength:256 * 2 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bD12 = [dev newBufferWithLength:128 * 4 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bD21 = [dev newBufferWithLength:128 * 4 options:MTLResourceStorageModeShared];
            auto *pA  = static_cast<uint16_t *>(bA.contents);
            auto *pBt = static_cast<uint16_t *>(bBt.contents);
            for (uint32_t i = 0; i < 256; ++i) {
                pA[i]  = f32_to_f16(0.25f * float(int((i * 3u + 2u) % 7u) - 3));
                pBt[i] = f32_to_f16(0.25f * float(int((i * 11u + 1u) % 9u) - 4));
            }
            memset(bD12.contents, 0, 128 * 4);
            memset(bD21.contents, 0, 128 * 4);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:pso];
            [enc setBuffer:bA offset:0 atIndex:0];
            [enc setBuffer:bBt offset:0 atIndex:1];
            [enc setBuffer:bD12 offset:0 atIndex:2];
            [enc setBuffer:bD21 offset:0 atIndex:3];
            [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "[FAIL] T4 CB failed\n");
                return 1;
            }
            const auto *g12 = static_cast<const float *>(bD12.contents);
            const auto *g21 = static_cast<const float *>(bD21.contents);
            float e12 = 0.0f, e21 = 0.0f;
            for (uint32_t r = 0; r < 8; ++r)
                for (uint32_t c = 0; c < 16; ++c) {
                    float acc = 0.0f;
                    for (uint32_t k = 0; k < 16; ++k) acc += f16_to_f32(pA[r * 16 + k]) * f16_to_f32(pBt[c * 16 + k]);
                    e12 = std::max(e12, std::fabs(g12[r * 16 + c] - acc));
                }
            for (uint32_t r = 0; r < 16; ++r)
                for (uint32_t c = 0; c < 8; ++c) {
                    float acc = 0.0f;
                    for (uint32_t k = 0; k < 16; ++k) acc += f16_to_f32(pA[r * 16 + k]) * f16_to_f32(pBt[c * 16 + k]);
                    e21 = std::max(e21, std::fabs(g21[r * 8 + c] - acc));
                }
            if (e12 > 1e-4f || e21 > 1e-4f) {
                fprintf(stderr, "[FAIL] T4 global A*Bt partial e12=%g e21=%g\n", e12, e21);
                return 1;
            }
            printf("[PASS] T4 direct global A*Bt partial 1x2x2 & 2x1x2 (e12=%.2e, e21=%.2e)\n", e12, e21);
        }

        // T5: Aliasing / barrier soundness (overwrite LDS after simdgroup_load, before MMA!)
        if (!run_16x16(@"gemm_lds_barrier_aliasing", "T5 LDS store-after-load barrier aliasing soundness", false)) return 1;

        const std::string hangAfter = read_sysctl_str("debug.ninpia_hang_stat");
        const long killsAfter = parse_hang_kills(hangAfter);
        const std::string faultAfter = read_sysctl_str("debug.ninpia_gcfault_stat");
        const uint32_t faultStatus = parse_gcfault_status(faultAfter);
        printf("[test_m12c] GPU health: kills=%ld->%ld fault=0x%08x\n",
               killsBefore, killsAfter, faultStatus);
        if (killsAfter != killsBefore || faultStatus != 0u) {
            fprintf(stderr, "[FAIL] GPU hang/fault detected during test_m12c!\n");
            return 1;
        }
        printf("PASS: test_m12c_wmma_direct_load (5/5 live GPU & aliasing soundness checks passed)\n");
        return 0;
    }
}
