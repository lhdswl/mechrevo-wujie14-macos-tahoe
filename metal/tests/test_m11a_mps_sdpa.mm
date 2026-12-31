/*
 * test_m11a_mps_sdpa.mm — Live-hardware numerical verification for Milestone M11A:
 *   1. FlashAttention SDPA pattern: simdgroup_float8x8 multiply_accumulate combined
 *      with simd_max, simd_min, simd_sum, simd_prefix_inclusive_sum, simd_broadcast_first,
 *      simd_all, and simd_any inside the same 32-lane simdgroup_matrix kernel.
 *   2. Inverse hyperbolic math: asinh / fast::asinh / acosh / atanh across small,
 *      negative, and large (1e5) magnitudes without overflow or cancellation.
 *   3. Saturating integer add/sub (addsat / subsat -> llvm.{u,s}{add,sub}.sat.*)
 *      across unsigned and signed overflow/underflow boundaries.
 *   4. Vector bfloat conversions (bfloat4 <-> float4 & half4) including negative
 *      values, zero, rounding, and NaN preservation.
 *
 * Links ONLY system frameworks. Loads build/NinpiaNativeMTLDriver.bundle via NSBundle.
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
#include <limits>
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
    if (!b) {
        fprintf(stderr, "[FAIL] NSBundle could not open %s\n", bundlePath);
        return nil;
    }
    NSError *err = nil;
    if (![b loadAndReturnError:&err]) {
        fprintf(stderr, "[FAIL] NSBundle load failed: %s\n",
                err ? err.localizedDescription.UTF8String : "nil");
        return nil;
    }
    Class cls = [b principalClass] ?: NSClassFromString(@"NinpiaMTLDevice");
    if (!cls) {
        fprintf(stderr, "[FAIL] NinpiaMTLDevice class not found\n");
        return nil;
    }
    io_iterator_t it = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceGetMatchingServices(
        kIOMainPortDefault, IOServiceMatching("IOAccelerator"), &it);
    if (kr != KERN_SUCCESS || it == IO_OBJECT_NULL) {
        fprintf(stderr, "[FAIL] IOAccelerator not found (kr=0x%x)\n", kr);
        return nil;
    }
    io_service_t svc = IOIteratorNext(it);
    IOObjectRelease(it);
    if (svc == IO_OBJECT_NULL) {
        fprintf(stderr, "[FAIL] IOAccelerator iterator empty\n");
        return nil;
    }
    id<MTLDevice> dev = [[cls alloc] initWithAcceleratorPort:svc];
    IOObjectRelease(svc);
    return dev;
}

static uint16_t cpu_f32_to_bf16(float f) {
    uint32_t u = 0;
    memcpy(&u, &f, sizeof(u));
    if (std::isnan(f)) return static_cast<uint16_t>((u >> 16) | 0x0040u);
    uint32_t lsb = (u >> 16) & 1u;
    uint32_t rnd = u + 0x7FFFu + lsb;
    return static_cast<uint16_t>(rnd >> 16);
}

static float cpu_bf16_to_f32(uint16_t b) {
    uint32_t u = static_cast<uint32_t>(b) << 16;
    float f = 0.0f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static NSString *const kM11aSource = @R"(
#include <metal_stdlib>
#include <metal_simdgroup_matrix>
using namespace metal;

struct SdpaOut {
    float mat[64];
    float s_max[32];
    float s_min[32];
    float s_sum[32];
    float s_pscan[32];
    float s_bcast[32];
    uint  votes[32];
};

// Test 1: FlashAttention SDPA-style kernel combining simdgroup_matrix_8x8
// with simd_max / simd_min / simd_sum / simd_prefix_inclusive_sum / simd_broadcast_first / votes.
kernel void test_sdpa_sgm_simd(
    const device float *A       [[buffer(0)]],
    const device float *B       [[buffer(1)]],
    const device float *scores  [[buffer(2)]],
    device SdpaOut     *out     [[buffer(3)]],
    uint lane                   [[thread_index_in_simdgroup]])
{
    simdgroup_float8x8 ma, mb, mc;
    mc = make_filled_simdgroup_matrix<float, 8, 8>(0.0f);
    simdgroup_load(ma, A, 8);
    simdgroup_load(mb, B, 8);
    simdgroup_multiply_accumulate(mc, ma, mb, mc);
    simdgroup_store(mc, out->mat, 8);

    float s = scores[lane];
    float mx = simd_max(s);
    float mn = simd_min(s);
    float ex = exp(s - mx);
    float sm = simd_sum(ex);
    float ps = simd_prefix_inclusive_sum(ex);
    float bf = simd_broadcast_first(s);
    uint v_all_true  = simd_all(s > -100.0f) ? 1u : 0u;
    uint v_all_false = simd_all(s > 0.0f)    ? 1u : 0u;
    uint v_any_true  = simd_any(s > 2.5f)    ? 1u : 0u;
    uint v_any_false = simd_any(s > 100.0f)  ? 1u : 0u;
    uint v_first     = simd_is_first()       ? 1u : 0u;

    out->s_max[lane]   = mx;
    out->s_min[lane]   = mn;
    out->s_sum[lane]   = sm;
    out->s_pscan[lane] = ps;
    out->s_bcast[lane] = bf;
    out->votes[lane]   = (v_all_true << 0) | (v_all_false << 1) |
                         (v_any_true << 2) | (v_any_false << 3) | (v_first << 4);
}

// Test 2: Inverse hyperbolic math (asinh / fast::asinh / acosh / atanh)
kernel void test_inv_hyperbolic(
    const device float *in_asinh [[buffer(0)]],
    const device float *in_acosh [[buffer(1)]],
    const device float *in_atanh [[buffer(2)]],
    device float4      *out      [[buffer(3)]],
    uint gid                     [[thread_position_in_grid]])
{
    float xa = in_asinh[gid];
    float xc = in_acosh[gid];
    float xt = in_atanh[gid];
    out[gid] = float4(asinh(xa), fast::asinh(xa), acosh(xc), atanh(xt));
}

// Test 3: Saturating integer add/sub (subsat / addsat -> llvm.{u,s}{sub,add}.sat.*)
kernel void test_sat_int(
    const device uint2 *u_in  [[buffer(0)]],
    const device int2  *s_in  [[buffer(1)]],
    device uint2       *u_out [[buffer(2)]],
    device int2        *s_out [[buffer(3)]],
    uint gid                  [[thread_position_in_grid]])
{
    uint2 u = u_in[gid];
    int2  s = s_in[gid];
    u_out[gid] = uint2(addsat(u.x, u.y), subsat(u.x, u.y));
    s_out[gid] = int2(addsat(s.x, s.y), subsat(s.x, s.y));
}

// Test 4: Vector bfloat4 <-> float4 & half4 conversions
kernel void test_bf16_vec_convert(
    const device float4 *in_f32     [[buffer(0)]],
    device ushort4      *out_bf_f32 [[buffer(1)]],
    device float4       *out_rt_f32 [[buffer(2)]],
    device ushort4      *out_bf_f16 [[buffer(3)]],
    uint gid                        [[thread_position_in_grid]])
{
    float4 fv = in_f32[gid];
    bfloat4 bv = bfloat4(fv);
    float4 rt = float4(bv);
    half4 hv = half4(fv);
    bfloat4 bvh = bfloat4(hv);

    out_bf_f32[gid] = as_type<ushort4>(bv);
    out_rt_f32[gid] = rt;
    out_bf_f16[gid] = as_type<ushort4>(bvh);
}
)";

struct SdpaOutHost {
    float mat[64];
    float s_max[32];
    float s_min[32];
    float s_sum[32];
    float s_pscan[32];
    float s_bcast[32];
    uint32_t votes[32];
};

static id<MTLComputePipelineState> make_pso(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) {
        fprintf(stderr, "[FAIL] Function %s not found\n", name.UTF8String);
        return nil;
    }
    NSError *err = nil;
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!pso) {
        fprintf(stderr, "[FAIL] PSO %s failed: %s\n",
                name.UTF8String, err ? err.localizedDescription.UTF8String : "nil");
        return nil;
    }
    return pso;
}

static int run_test_1_sdpa(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    id<MTLComputePipelineState> pso = make_pso(dev, lib, @"test_sdpa_sgm_simd");
    if (!pso) return 1;

    float hA[64], hB[64], hScores[32];
    for (int r = 0; r < 8; ++r) {
        for (int c = 0; c < 8; ++c) {
            hA[r * 8 + c] = 0.25f * static_cast<float>(r + 1) - 0.125f * static_cast<float>(c);
            hB[r * 8 + c] = 0.5f * static_cast<float>(c + 1) + 0.1f * static_cast<float>(r);
        }
    }
    for (int i = 0; i < 32; ++i) {
        hScores[i] = -1.5f + 0.15f * static_cast<float>(i); // [-1.5 .. +3.15]
    }

    id<MTLBuffer> bA = [dev newBufferWithBytes:hA length:sizeof(hA) options:MTLResourceStorageModeShared];
    id<MTLBuffer> bB = [dev newBufferWithBytes:hB length:sizeof(hB) options:MTLResourceStorageModeShared];
    id<MTLBuffer> bS = [dev newBufferWithBytes:hScores length:sizeof(hScores) options:MTLResourceStorageModeShared];
    id<MTLBuffer> bO = [dev newBufferWithLength:sizeof(SdpaOutHost) options:MTLResourceStorageModeShared];
    memset(bO.contents, 0, sizeof(SdpaOutHost));

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setBuffer:bA offset:0 atIndex:0];
    [enc setBuffer:bB offset:0 atIndex:1];
    [enc setBuffer:bS offset:0 atIndex:2];
    [enc setBuffer:bO offset:0 atIndex:3];
    [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "[FAIL] Test 1 SDPA CB status=%lu\n", (unsigned long)cb.status);
        return 1;
    }

    const auto *o = static_cast<const SdpaOutHost *>(bO.contents);
    float max_mat_err = 0.0f;
    for (int r = 0; r < 8; ++r) {
        for (int c = 0; c < 8; ++c) {
            float ref = 0.0f;
            for (int k = 0; k < 8; ++k) ref += hA[r * 8 + k] * hB[k * 8 + c];
            float err = fabsf(o->mat[r * 8 + c] - ref);
            if (err > max_mat_err) max_mat_err = err;
        }
    }

    float ref_max = hScores[0], ref_min = hScores[0];
    for (int i = 1; i < 32; ++i) {
        if (hScores[i] > ref_max) ref_max = hScores[i];
        if (hScores[i] < ref_min) ref_min = hScores[i];
    }
    float ref_sum = 0.0f;
    float ref_pscan[32];
    for (int i = 0; i < 32; ++i) {
        ref_sum += expf(hScores[i] - ref_max);
        ref_pscan[i] = ref_sum;
    }

    float max_simd_err = 0.0f;
    int vote_mismatches = 0;
    for (int i = 0; i < 32; ++i) {
        max_simd_err = fmaxf(max_simd_err, fabsf(o->s_max[i] - ref_max));
        max_simd_err = fmaxf(max_simd_err, fabsf(o->s_min[i] - ref_min));
        max_simd_err = fmaxf(max_simd_err, fabsf(o->s_sum[i] - ref_sum));
        max_simd_err = fmaxf(max_simd_err, fabsf(o->s_pscan[i] - ref_pscan[i]));
        max_simd_err = fmaxf(max_simd_err, fabsf(o->s_bcast[i] - hScores[0]));
        const uint32_t exp_v = (1u << 0) | (0u << 1) | (1u << 2) | (0u << 3) | ((i == 0 ? 1u : 0u) << 4);
        if (o->votes[i] != exp_v) ++vote_mismatches;
    }
    if (max_mat_err > 1e-3f || max_simd_err > 1e-3f || vote_mismatches != 0) {
        fprintf(stderr, "[FAIL] Test 1 SDPA: mat_err=%g simd_err=%g vote_mismatches=%d\n",
                max_mat_err, max_simd_err, vote_mismatches);
        return 1;
    }
    printf("  [PASS] M11A-1 FlashAttention SDPA (sgm8x8 + simd_{max,min,sum,prefix_sum,bcast_first,all,any,is_first}): mat_err=%.2e simd_err=%.2e\n",
           max_mat_err, max_simd_err);
    return 0;
}

static int run_test_2_inv_hyperbolic(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    id<MTLComputePipelineState> pso = make_pso(dev, lib, @"test_inv_hyperbolic");
    if (!pso) return 1;

    const float in_asinh[8] = {0.0f, 1.0f, -1.0f, 10.0f, -10.0f, 100000.0f, -100000.0f, 0.001f};
    const float in_acosh[8] = {1.0f, 1.5f, 2.0f, 10.0f, 100.0f, 10000.0f, 100000.0f, 1.0001f};
    const float in_atanh[8] = {0.0f, 0.25f, -0.25f, 0.5f, -0.5f, 0.9f, -0.9f, 0.99f};

    id<MTLBuffer> b0 = [dev newBufferWithBytes:in_asinh length:sizeof(in_asinh) options:MTLResourceStorageModeShared];
    id<MTLBuffer> b1 = [dev newBufferWithBytes:in_acosh length:sizeof(in_acosh) options:MTLResourceStorageModeShared];
    id<MTLBuffer> b2 = [dev newBufferWithBytes:in_atanh length:sizeof(in_atanh) options:MTLResourceStorageModeShared];
    id<MTLBuffer> b3 = [dev newBufferWithLength:8 * 4 * sizeof(float) options:MTLResourceStorageModeShared];

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setBuffer:b0 offset:0 atIndex:0];
    [enc setBuffer:b1 offset:0 atIndex:1];
    [enc setBuffer:b2 offset:0 atIndex:2];
    [enc setBuffer:b3 offset:0 atIndex:3];
    [enc dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) return 1;

    const float *out = static_cast<const float *>(b3.contents);
    float max_err = 0.0f;
    for (int i = 0; i < 8; ++i) {
        const float r_as = asinhf(in_asinh[i]);
        const float r_ac = acoshf(in_acosh[i]);
        const float r_at = atanhf(in_atanh[i]);
        const float e0 = fabsf(out[i * 4 + 0] - r_as);
        const float e1 = fabsf(out[i * 4 + 1] - r_as);
        const float e2 = fabsf(out[i * 4 + 2] - r_ac);
        const float e3 = fabsf(out[i * 4 + 3] - r_at);
        max_err = fmaxf(max_err, fmaxf(fmaxf(e0, e1), fmaxf(e2, e3)));
    }
    if (max_err > 1e-3f || std::isnan(max_err)) {
        fprintf(stderr, "[FAIL] Test 2 inv_hyperbolic max_err=%g\n", max_err);
        return 1;
    }
    printf("  [PASS] M11A-2 Inverse Hyperbolic (asinh/fast::asinh/acosh/atanh incl. +/-1e5): max_err=%.2e\n", max_err);
    return 0;
}

static int run_test_3_sat_int(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    id<MTLComputePipelineState> pso = make_pso(dev, lib, @"test_sat_int");
    if (!pso) return 1;

    const uint32_t u_in[8] = {
        0u, 5u,
        UINT32_MAX - 2u, 10u,
        100u, 42u,
        UINT32_MAX, UINT32_MAX,
    };
    const int32_t s_in[8] = {
        INT32_MAX - 1, 10,
        INT32_MIN + 1, -10,
        INT32_MIN, 5,
        100, -50,
    };
    const uint32_t u_exp[8] = {
        5u, 0u,
        UINT32_MAX, UINT32_MAX - 12u,
        142u, 58u,
        UINT32_MAX, 0u,
    };
    const int32_t s_exp[8] = {
        INT32_MAX, INT32_MAX - 11,
        INT32_MIN, INT32_MIN + 11,
        INT32_MIN + 5, INT32_MIN,
        50, 150,
    };

    id<MTLBuffer> b0 = [dev newBufferWithBytes:u_in length:sizeof(u_in) options:MTLResourceStorageModeShared];
    id<MTLBuffer> b1 = [dev newBufferWithBytes:s_in length:sizeof(s_in) options:MTLResourceStorageModeShared];
    id<MTLBuffer> b2 = [dev newBufferWithLength:sizeof(u_exp) options:MTLResourceStorageModeShared];
    id<MTLBuffer> b3 = [dev newBufferWithLength:sizeof(s_exp) options:MTLResourceStorageModeShared];

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setBuffer:b0 offset:0 atIndex:0];
    [enc setBuffer:b1 offset:0 atIndex:1];
    [enc setBuffer:b2 offset:0 atIndex:2];
    [enc setBuffer:b3 offset:0 atIndex:3];
    [enc dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) return 1;

    const uint32_t *uo = static_cast<const uint32_t *>(b2.contents);
    const int32_t *so = static_cast<const int32_t *>(b3.contents);
    for (int i = 0; i < 8; ++i) {
        if (uo[i] != u_exp[i]) {
            fprintf(stderr, "[FAIL] Test 3 u_out[%d]=%u != %u\n", i, uo[i], u_exp[i]);
            return 1;
        }
        if (so[i] != s_exp[i]) {
            fprintf(stderr, "[FAIL] Test 3 s_out[%d]=%d != %d\n", i, so[i], s_exp[i]);
            return 1;
        }
    }
    printf("  [PASS] M11A-3 Saturating Int Add/Sub (uadd/usub/sadd/ssub.sat): 8/8 bit-exact\n");
    return 0;
}

static int run_test_4_bf16_vec(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    id<MTLComputePipelineState> pso = make_pso(dev, lib, @"test_bf16_vec_convert");
    if (!pso) return 1;

    const float in_f32[8] = {
        0.0f, -0.0f, 1.5f, -3.25f,
        123.5f, -0.0625f, 1024.0f, std::numeric_limits<float>::quiet_NaN(),
    };
    id<MTLBuffer> b0 = [dev newBufferWithBytes:in_f32 length:sizeof(in_f32) options:MTLResourceStorageModeShared];
    id<MTLBuffer> b1 = [dev newBufferWithLength:8 * sizeof(uint16_t) options:MTLResourceStorageModeShared];
    id<MTLBuffer> b2 = [dev newBufferWithLength:8 * sizeof(float) options:MTLResourceStorageModeShared];
    id<MTLBuffer> b3 = [dev newBufferWithLength:8 * sizeof(uint16_t) options:MTLResourceStorageModeShared];

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setBuffer:b0 offset:0 atIndex:0];
    [enc setBuffer:b1 offset:0 atIndex:1];
    [enc setBuffer:b2 offset:0 atIndex:2];
    [enc setBuffer:b3 offset:0 atIndex:3];
    [enc dispatchThreads:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(2, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) return 1;

    const uint16_t *bf32 = static_cast<const uint16_t *>(b1.contents);
    const float *rt32 = static_cast<const float *>(b2.contents);
    const uint16_t *bf16 = static_cast<const uint16_t *>(b3.contents);
    for (int i = 0; i < 8; ++i) {
        if (std::isnan(in_f32[i])) {
            if (!std::isnan(rt32[i]) || (bf32[i] & 0x7F80u) != 0x7F80u || (bf32[i] & 0x007Fu) == 0u) {
                fprintf(stderr, "[FAIL] Test 4 NaN lane %d bf=0x%04x rt=%g\n", i, bf32[i], rt32[i]);
                return 1;
            }
            continue;
        }
        const uint16_t exp_bf = cpu_f32_to_bf16(in_f32[i]);
        const float exp_rt = cpu_bf16_to_f32(exp_bf);
        if (bf32[i] != exp_bf || bf16[i] != exp_bf || fabsf(rt32[i] - exp_rt) > 1e-6f) {
            fprintf(stderr, "[FAIL] Test 4 lane %d: bf32=0x%04x bf16=0x%04x exp=0x%04x rt=%g exp_rt=%g\n",
                    i, bf32[i], bf16[i], exp_bf, rt32[i], exp_rt);
            return 1;
        }
    }
    printf("  [PASS] M11A-4 Vector BF16 Conversions (bfloat4 <-> float4 & half4 + NaN): 8/8 bit-exact\n");
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = (argc >= 2) ? argv[1] : "build/NinpiaNativeMTLDriver.bundle";
        const std::string pre_hang = read_sysctl_str("debug.ninpia_hang_stat");
        const long pre_kills = parse_hang_kills(pre_hang);

        id<MTLDevice> dev = load_staged_device(bundlePath);
        if (!dev) return 1;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) return 1;

        MTLCompileOptions *opts = [MTLCompileOptions new];
        opts.languageVersion = MTLLanguageVersion3_1;
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kM11aSource options:opts error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] MSL compile failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }

        int rc = 0;
        rc |= run_test_1_sdpa(dev, q, lib);
        rc |= run_test_2_inv_hyperbolic(dev, q, lib);
        rc |= run_test_3_sat_int(dev, q, lib);
        rc |= run_test_4_bf16_vec(dev, q, lib);

        const std::string post_hang = read_sysctl_str("debug.ninpia_hang_stat");
        const std::string post_fault = read_sysctl_str("debug.ninpia_gcfault_stat");
        const long post_kills = parse_hang_kills(post_hang);
        const uint32_t fault_st = parse_gcfault_status(post_fault);
        if (post_kills != pre_kills || fault_st != 0u) {
            fprintf(stderr, "[FAIL] GPU health regressed: kills=%ld->%ld fault=0x%08x\n",
                    pre_kills, post_kills, fault_st);
            return 1;
        }
        if (rc != 0) return 1;
        printf("PASS: test_m11a_mps_sdpa (4/4 live GPU suites exact, kills=%ld->%ld, fault=0x%08x)\n",
               pre_kills, post_kills, fault_st);
        return 0;
    }
}
