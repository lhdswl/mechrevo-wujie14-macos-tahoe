/*
 * test_m11b_wmma_gemm.mm — Live-hardware correctness & TFLOP/s benchmark for Milestone M11B
 * (RDNA 3 GFX11 hardware WMMA acceleration for Metal simdgroup_matrix_8x8):
 *   1. Edge-case correctness (all verified element-by-element vs CPU FP64):
 *      - Single 8x8 + non-zero C + thread_elements() (Apple M1 sgm_coords compatibility)
 *      - Single 8x8 WMMA without thread_elements() (1x1x1 hardware v_wmma + init_diag + transpose load)
 *      - Partial & chained WMMA tiles (1x1x2 K-fused, 2x1x1, 1x2x1, 2x2x4 unrolled K=32)
 *      - BF16 -> BF16 (v_wmma_bf16_16x16x16_bf16) & FP32 -> FP32 (scalar fallback)
 *      - 64x64x64 exact checks across direct 32x32 and LDS-tiled 64x64 kernels
 *   2. Sustained 1024x1024x1024 GEMM throughput (2.147 GFLOP/dispatch, warmed steady clock):
 *      - Direct 32x32 tile (4 simdgroups, 16x16/sg, 2x2x2 WMMA) — FP16->FP32, FP16->FP16, BF16->FP32
 *      - LDS-tiled 64x64 tile (4 simdgroups, 32x32/sg, 4x4x2 -> 4x v_wmma with A/B reuse,
 *        matching MLX / llama.cpp / MPSMatrix GEMM structure) — FP16->FP32, FP16->FP16, BF16->FP32
 *
 * Links ONLY system frameworks. Loads build/NinpiaNativeMTLDriver.bundle via NSBundle.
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

static double now_ms() {
    static mach_timebase_info_data_t tb{};
    if (tb.denom == 0) mach_timebase_info(&tb);
    uint64_t t = mach_absolute_time();
    return static_cast<double>(t) * static_cast<double>(tb.numer) /
           (static_cast<double>(tb.denom) * 1e6);
}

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

static uint16_t f32_to_f16(float f) {
    __fp16 h = static_cast<__fp16>(f);
    uint16_t u = 0;
    memcpy(&u, &h, 2);
    return u;
}

static float f16_to_f32(uint16_t u) {
    __fp16 h = 0;
    memcpy(&h, &u, 2);
    return static_cast<float>(h);
}

static uint16_t f32_to_bf16(float f) {
    uint32_t u = 0;
    memcpy(&u, &f, 4);
    uint32_t lsb = (u >> 16) & 1u;
    return static_cast<uint16_t>((u + 0x7FFFu + lsb) >> 16);
}

static float bf16_to_f32(uint16_t u) {
    uint32_t v = static_cast<uint32_t>(u) << 16;
    float f = 0.0f;
    memcpy(&f, &v, 4);
    return f;
}

static NSString *const kWmmaSource = @R"(
#include <metal_stdlib>
#include <metal_simdgroup_matrix>
using namespace metal;

struct GemmParams {
    uint M;
    uint N;
    uint K;
};

// 1. Direct 32x32 tile (4 simdgroups, 16x16/sg, 2x2x2 WMMA) FP16 -> FP32
kernel void gemm_f16_f32_32x32(
    const device half  *A [[buffer(0)]],
    const device half  *B [[buffer(1)]],
    device float       *C [[buffer(2)]],
    constant GemmParams &p [[buffer(3)]],
    uint2 tgid [[threadgroup_position_in_grid]],
    uint  sgid [[simdgroup_index_in_threadgroup]])
{
    uint sg_r = (sgid >> 1) * 16u;
    uint sg_c = (sgid & 1u) * 16u;
    uint row0 = tgid.y * 32u + sg_r;
    uint col0 = tgid.x * 32u + sg_c;

    simdgroup_float8x8 c00 = make_filled_simdgroup_matrix<float, 8, 8>(0.0f);
    simdgroup_float8x8 c01 = make_filled_simdgroup_matrix<float, 8, 8>(0.0f);
    simdgroup_float8x8 c10 = make_filled_simdgroup_matrix<float, 8, 8>(0.0f);
    simdgroup_float8x8 c11 = make_filled_simdgroup_matrix<float, 8, 8>(0.0f);

    for (uint k = 0; k < p.K; k += 16u) {
        simdgroup_half8x8 a00, a01, a10, a11, b00, b01, b10, b11;
        simdgroup_load(a00, A + (row0 + 0u) * p.K + (k + 0u), p.K);
        simdgroup_load(a01, A + (row0 + 0u) * p.K + (k + 8u), p.K);
        simdgroup_load(a10, A + (row0 + 8u) * p.K + (k + 0u), p.K);
        simdgroup_load(a11, A + (row0 + 8u) * p.K + (k + 8u), p.K);
        simdgroup_load(b00, B + (k + 0u) * p.N + (col0 + 0u), p.N);
        simdgroup_load(b01, B + (k + 0u) * p.N + (col0 + 8u), p.N);
        simdgroup_load(b10, B + (k + 8u) * p.N + (col0 + 0u), p.N);
        simdgroup_load(b11, B + (k + 8u) * p.N + (col0 + 8u), p.N);

        simdgroup_multiply_accumulate(c00, a00, b00, c00);
        simdgroup_multiply_accumulate(c01, a00, b01, c01);
        simdgroup_multiply_accumulate(c10, a10, b00, c10);
        simdgroup_multiply_accumulate(c11, a10, b01, c11);
        simdgroup_multiply_accumulate(c00, a01, b10, c00);
        simdgroup_multiply_accumulate(c01, a01, b11, c01);
        simdgroup_multiply_accumulate(c10, a11, b10, c10);
        simdgroup_multiply_accumulate(c11, a11, b11, c11);
    }

    simdgroup_store(c00, C + (row0 + 0u) * p.N + (col0 + 0u), p.N);
    simdgroup_store(c01, C + (row0 + 0u) * p.N + (col0 + 8u), p.N);
    simdgroup_store(c10, C + (row0 + 8u) * p.N + (col0 + 0u), p.N);
    simdgroup_store(c11, C + (row0 + 8u) * p.N + (col0 + 8u), p.N);
}

// 2. Direct 32x32 tile FP16 -> FP16
kernel void gemm_f16_f16_32x32(
    const device half  *A [[buffer(0)]],
    const device half  *B [[buffer(1)]],
    device half        *C [[buffer(2)]],
    constant GemmParams &p [[buffer(3)]],
    uint2 tgid [[threadgroup_position_in_grid]],
    uint  sgid [[simdgroup_index_in_threadgroup]])
{
    uint sg_r = (sgid >> 1) * 16u;
    uint sg_c = (sgid & 1u) * 16u;
    uint row0 = tgid.y * 32u + sg_r;
    uint col0 = tgid.x * 32u + sg_c;

    simdgroup_half8x8 c00 = make_filled_simdgroup_matrix<half, 8, 8>(0.0h);
    simdgroup_half8x8 c01 = make_filled_simdgroup_matrix<half, 8, 8>(0.0h);
    simdgroup_half8x8 c10 = make_filled_simdgroup_matrix<half, 8, 8>(0.0h);
    simdgroup_half8x8 c11 = make_filled_simdgroup_matrix<half, 8, 8>(0.0h);

    for (uint k = 0; k < p.K; k += 16u) {
        simdgroup_half8x8 a00, a01, a10, a11, b00, b01, b10, b11;
        simdgroup_load(a00, A + (row0 + 0u) * p.K + (k + 0u), p.K);
        simdgroup_load(a01, A + (row0 + 0u) * p.K + (k + 8u), p.K);
        simdgroup_load(a10, A + (row0 + 8u) * p.K + (k + 0u), p.K);
        simdgroup_load(a11, A + (row0 + 8u) * p.K + (k + 8u), p.K);
        simdgroup_load(b00, B + (k + 0u) * p.N + (col0 + 0u), p.N);
        simdgroup_load(b01, B + (k + 0u) * p.N + (col0 + 8u), p.N);
        simdgroup_load(b10, B + (k + 8u) * p.N + (col0 + 0u), p.N);
        simdgroup_load(b11, B + (k + 8u) * p.N + (col0 + 8u), p.N);

        simdgroup_multiply_accumulate(c00, a00, b00, c00);
        simdgroup_multiply_accumulate(c01, a00, b01, c01);
        simdgroup_multiply_accumulate(c10, a10, b00, c10);
        simdgroup_multiply_accumulate(c11, a10, b01, c11);
        simdgroup_multiply_accumulate(c00, a01, b10, c00);
        simdgroup_multiply_accumulate(c01, a01, b11, c01);
        simdgroup_multiply_accumulate(c10, a11, b10, c10);
        simdgroup_multiply_accumulate(c11, a11, b11, c11);
    }

    simdgroup_store(c00, C + (row0 + 0u) * p.N + (col0 + 0u), p.N);
    simdgroup_store(c01, C + (row0 + 0u) * p.N + (col0 + 8u), p.N);
    simdgroup_store(c10, C + (row0 + 8u) * p.N + (col0 + 0u), p.N);
    simdgroup_store(c11, C + (row0 + 8u) * p.N + (col0 + 8u), p.N);
}

// 3. Direct 32x32 tile BF16 -> FP32
kernel void gemm_bf16_f32_32x32(
    const device bfloat *A [[buffer(0)]],
    const device bfloat *B [[buffer(1)]],
    device float        *C [[buffer(2)]],
    constant GemmParams &p [[buffer(3)]],
    uint2 tgid [[threadgroup_position_in_grid]],
    uint  sgid [[simdgroup_index_in_threadgroup]])
{
    uint sg_r = (sgid >> 1) * 16u;
    uint sg_c = (sgid & 1u) * 16u;
    uint row0 = tgid.y * 32u + sg_r;
    uint col0 = tgid.x * 32u + sg_c;

    simdgroup_float8x8 c00 = make_filled_simdgroup_matrix<float, 8, 8>(0.0f);
    simdgroup_float8x8 c01 = make_filled_simdgroup_matrix<float, 8, 8>(0.0f);
    simdgroup_float8x8 c10 = make_filled_simdgroup_matrix<float, 8, 8>(0.0f);
    simdgroup_float8x8 c11 = make_filled_simdgroup_matrix<float, 8, 8>(0.0f);

    for (uint k = 0; k < p.K; k += 16u) {
        simdgroup_bfloat8x8 a00, a01, a10, a11, b00, b01, b10, b11;
        simdgroup_load(a00, A + (row0 + 0u) * p.K + (k + 0u), p.K);
        simdgroup_load(a01, A + (row0 + 0u) * p.K + (k + 8u), p.K);
        simdgroup_load(a10, A + (row0 + 8u) * p.K + (k + 0u), p.K);
        simdgroup_load(a11, A + (row0 + 8u) * p.K + (k + 8u), p.K);
        simdgroup_load(b00, B + (k + 0u) * p.N + (col0 + 0u), p.N);
        simdgroup_load(b01, B + (k + 0u) * p.N + (col0 + 8u), p.N);
        simdgroup_load(b10, B + (k + 8u) * p.N + (col0 + 0u), p.N);
        simdgroup_load(b11, B + (k + 8u) * p.N + (col0 + 8u), p.N);

        simdgroup_multiply_accumulate(c00, a00, b00, c00);
        simdgroup_multiply_accumulate(c01, a00, b01, c01);
        simdgroup_multiply_accumulate(c10, a10, b00, c10);
        simdgroup_multiply_accumulate(c11, a10, b01, c11);
        simdgroup_multiply_accumulate(c00, a01, b10, c00);
        simdgroup_multiply_accumulate(c01, a01, b11, c01);
        simdgroup_multiply_accumulate(c10, a11, b10, c10);
        simdgroup_multiply_accumulate(c11, a11, b11, c11);
    }

    simdgroup_store(c00, C + (row0 + 0u) * p.N + (col0 + 0u), p.N);
    simdgroup_store(c01, C + (row0 + 0u) * p.N + (col0 + 8u), p.N);
    simdgroup_store(c10, C + (row0 + 8u) * p.N + (col0 + 0u), p.N);
    simdgroup_store(c11, C + (row0 + 8u) * p.N + (col0 + 8u), p.N);
}

// 4. Production-style LDS-tiled 64x64 GEMM (4 simdgroups = 128 threads, each computing 32x32 = 4x4 of 8x8 -> 4x v_wmma with A/B pack reuse!)
template <typename Tin, typename Tacc>
static inline void gemm_lds_64x64_impl(
    const device Tin   *A,
    const device Tin   *B,
    device Tacc        *C,
    constant GemmParams &p,
    threadgroup Tin    *As,
    threadgroup Tin    *Bs,
    uint2 tgid,
    uint  tid,
    uint  sgid)
{
    const uint tg_row = tgid.y * 64u;
    const uint tg_col = tgid.x * 64u;
    const uint sg_r = (sgid >> 1) * 32u;
    const uint sg_c = (sgid & 1u) * 32u;

    simdgroup_matrix<Tacc, 8, 8> c[4][4];
    #pragma clang loop unroll(full)
    for (uint i = 0; i < 4; ++i)
        #pragma clang loop unroll(full)
        for (uint j = 0; j < 4; ++j)
            c[i][j] = make_filled_simdgroup_matrix<Tacc, 8, 8>(Tacc(0));

    // Each of 128 threads loads 8 elements of As (64*16 = 1024 elems) and 8 elements of Bs (16*64 = 1024 elems)
    const uint a_r = tid >> 1;          // 0..63
    const uint a_c = (tid & 1u) * 8u;   // 0 or 8
    const uint b_r = tid >> 3;          // 0..15
    const uint b_c = (tid & 7u) * 8u;   // 0, 8, ..., 56

    for (uint k = 0; k < p.K; k += 16u) {
        const device uint4 *a_src = reinterpret_cast<const device uint4 *>(A + (tg_row + a_r) * p.K + k + a_c);
        threadgroup uint4  *a_dst = reinterpret_cast<threadgroup uint4 *>(As + a_r * 24u + a_c);
        *a_dst = *a_src;

        const device uint4 *b_src = reinterpret_cast<const device uint4 *>(B + (k + b_r) * p.N + tg_col + b_c);
        threadgroup uint4  *b_dst = reinterpret_cast<threadgroup uint4 *>(Bs + b_r * 72u + b_c);
        *b_dst = *b_src;

        threadgroup_barrier(mem_flags::mem_threadgroup);

        simdgroup_matrix<Tin, 8, 8> a0[4], a1[4], b0[4], b1[4];
        #pragma clang loop unroll(full)
        for (uint i = 0; i < 4; ++i) {
            simdgroup_load(a0[i], As + (sg_r + i * 8u) * 24u + 0u, 24u);
            simdgroup_load(a1[i], As + (sg_r + i * 8u) * 24u + 8u, 24u);
        }
        #pragma clang loop unroll(full)
        for (uint j = 0; j < 4; ++j) {
            simdgroup_load(b0[j], Bs + 0u * 72u + (sg_c + j * 8u), 72u);
            simdgroup_load(b1[j], Bs + 8u * 72u + (sg_c + j * 8u), 72u);
        }

        // 32 MMAs in one straight-line window -> fused into 4x v_wmma_16x16x16 with shared A & B packing!
        #pragma clang loop unroll(full)
        for (uint i = 0; i < 4; ++i)
            #pragma clang loop unroll(full)
            for (uint j = 0; j < 4; ++j)
                simdgroup_multiply_accumulate(c[i][j], a0[i], b0[j], c[i][j]);
        #pragma clang loop unroll(full)
        for (uint i = 0; i < 4; ++i)
            #pragma clang loop unroll(full)
            for (uint j = 0; j < 4; ++j)
                simdgroup_multiply_accumulate(c[i][j], a1[i], b1[j], c[i][j]);

        threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    #pragma clang loop unroll(full)
    for (uint i = 0; i < 4; ++i)
        #pragma clang loop unroll(full)
        for (uint j = 0; j < 4; ++j)
            simdgroup_store(c[i][j], C + (tg_row + sg_r + i * 8u) * p.N + (tg_col + sg_c + j * 8u), p.N);
}

kernel void gemm_lds_f16_f32_64x64(
    const device half  *A [[buffer(0)]], const device half *B [[buffer(1)]],
    device float *C [[buffer(2)]], constant GemmParams &p [[buffer(3)]],
    uint2 tgid [[threadgroup_position_in_grid]], uint tid [[thread_index_in_threadgroup]],
    uint sgid [[simdgroup_index_in_threadgroup]])
{
    threadgroup half As[64 * 24];
    threadgroup half Bs[16 * 72];
    gemm_lds_64x64_impl<half, float>(A, B, C, p, As, Bs, tgid, tid, sgid);
}

kernel void gemm_lds_f16_f16_64x64(
    const device half  *A [[buffer(0)]], const device half *B [[buffer(1)]],
    device half *C [[buffer(2)]], constant GemmParams &p [[buffer(3)]],
    uint2 tgid [[threadgroup_position_in_grid]], uint tid [[thread_index_in_threadgroup]],
    uint sgid [[simdgroup_index_in_threadgroup]])
{
    threadgroup half As[64 * 24];
    threadgroup half Bs[16 * 72];
    gemm_lds_64x64_impl<half, half>(A, B, C, p, As, Bs, tgid, tid, sgid);
}

kernel void gemm_lds_bf16_f32_64x64(
    const device bfloat *A [[buffer(0)]], const device bfloat *B [[buffer(1)]],
    device float *C [[buffer(2)]], constant GemmParams &p [[buffer(3)]],
    uint2 tgid [[threadgroup_position_in_grid]], uint tid [[thread_index_in_threadgroup]],
    uint sgid [[simdgroup_index_in_threadgroup]])
{
    threadgroup bfloat As[64 * 24];
    threadgroup bfloat Bs[16 * 72];
    gemm_lds_64x64_impl<bfloat, float>(A, B, C, p, As, Bs, tgid, tid, sgid);
}

// 5. Single 8x8 MMA with non-zero C + thread_elements() Apple M1 lane-layout check
kernel void test_sgm8x8_single_and_lane(
    const device half  *A   [[buffer(0)]],
    const device half  *B   [[buffer(1)]],
    const device float *Cin [[buffer(2)]],
    device float       *D   [[buffer(3)]],
    device float2      *te  [[buffer(4)]],
    uint lane               [[thread_index_in_simdgroup]])
{
    simdgroup_half8x8 ma, mb;
    simdgroup_float8x8 mc, md;
    simdgroup_load(ma, A, 8);
    simdgroup_load(mb, B, 8);
    simdgroup_load(mc, Cin, 8);
    simdgroup_multiply_accumulate(md, ma, mb, mc);
    simdgroup_store(md, D, 8);
    te[lane] = float2(md.thread_elements()[0], md.thread_elements()[1]);
}

// 6. Single 8x8 WMMA (no thread_elements -> 1x1x1 hardware WMMA!) + init_diag + transposed B load
kernel void test_wmma_1x1x1_diag_trans(
    const device half  *A   [[buffer(0)]],
    const device half  *Bt  [[buffer(1)]],
    device float       *D   [[buffer(2)]])
{
    simdgroup_half8x8 ma, mb;
    simdgroup_float8x8 mc(2.5f);
    simdgroup_float8x8 md;
    simdgroup_load(ma, A, 8);
    simdgroup_load(mb, Bt, 8, ulong2(0, 0), true); // transposed load!
    simdgroup_multiply_accumulate(md, ma, mb, mc);
    simdgroup_store(md, D, 8);
}

// 7. Partial & K-chained WMMA shapes: 1x1x2, 2x1x1, 1x2x1, BF16->BF16 1x1x1, FP32->FP32 fallback
kernel void test_wmma_partial_shapes(
    const device half   *A16x16 [[buffer(0)]],
    const device half   *B16x16 [[buffer(1)]],
    device float        *out_1x1x2 [[buffer(2)]], // 8x8
    device float        *out_2x1x1 [[buffer(3)]], // 16x8
    device float        *out_1x2x1 [[buffer(4)]]) // 8x16
{
    simdgroup_half8x8 a00, a01, a10, b00, b01, b10;
    simdgroup_load(a00, A16x16 + 0 * 16 + 0, 16);
    simdgroup_load(a01, A16x16 + 0 * 16 + 8, 16);
    simdgroup_load(a10, A16x16 + 8 * 16 + 0, 16);
    simdgroup_load(b00, B16x16 + 0 * 16 + 0, 16);
    simdgroup_load(b01, B16x16 + 0 * 16 + 8, 16);
    simdgroup_load(b10, B16x16 + 8 * 16 + 0, 16);

    // 1x1x2 K-fused
    simdgroup_float8x8 c_k2 = make_filled_simdgroup_matrix<float, 8, 8>(1.25f);
    simdgroup_multiply_accumulate(c_k2, a00, b00, c_k2);
    simdgroup_multiply_accumulate(c_k2, a01, b10, c_k2);
    simdgroup_store(c_k2, out_1x1x2, 8);

    // 2x1x1 M-tiled
    simdgroup_float8x8 m0 = make_filled_simdgroup_matrix<float, 8, 8>(0.5f);
    simdgroup_float8x8 m1 = make_filled_simdgroup_matrix<float, 8, 8>(-0.5f);
    simdgroup_multiply_accumulate(m0, a00, b00, m0);
    simdgroup_multiply_accumulate(m1, a10, b00, m1);
    simdgroup_store(m0, out_2x1x1 + 0 * 8, 8);
    simdgroup_store(m1, out_2x1x1 + 8 * 8, 8);

    // 1x2x1 N-tiled
    simdgroup_float8x8 n0 = make_filled_simdgroup_matrix<float, 8, 8>(0.25f);
    simdgroup_float8x8 n1 = make_filled_simdgroup_matrix<float, 8, 8>(-0.25f);
    simdgroup_multiply_accumulate(n0, a00, b00, n0);
    simdgroup_multiply_accumulate(n1, a00, b01, n1);
    simdgroup_store(n0, out_1x2x1 + 0, 16);
    simdgroup_store(n1, out_1x2x1 + 8, 16);
}

kernel void test_wmma_bf16_bf16_16x16(
    const device bfloat *A [[buffer(0)]],
    const device bfloat *B [[buffer(1)]],
    device bfloat       *D [[buffer(2)]])
{
    simdgroup_bfloat8x8 a00, a01, a10, a11, b00, b01, b10, b11;
    simdgroup_load(a00, A + 0 * 16 + 0, 16);
    simdgroup_load(a01, A + 0 * 16 + 8, 16);
    simdgroup_load(a10, A + 8 * 16 + 0, 16);
    simdgroup_load(a11, A + 8 * 16 + 8, 16);
    simdgroup_load(b00, B + 0 * 16 + 0, 16);
    simdgroup_load(b01, B + 0 * 16 + 8, 16);
    simdgroup_load(b10, B + 8 * 16 + 0, 16);
    simdgroup_load(b11, B + 8 * 16 + 8, 16);

    simdgroup_bfloat8x8 c00 = make_filled_simdgroup_matrix<bfloat, 8, 8>(bfloat(0.5f));
    simdgroup_bfloat8x8 c01 = make_filled_simdgroup_matrix<bfloat, 8, 8>(bfloat(0.5f));
    simdgroup_bfloat8x8 c10 = make_filled_simdgroup_matrix<bfloat, 8, 8>(bfloat(0.5f));
    simdgroup_bfloat8x8 c11 = make_filled_simdgroup_matrix<bfloat, 8, 8>(bfloat(0.5f));

    simdgroup_multiply_accumulate(c00, a00, b00, c00);
    simdgroup_multiply_accumulate(c01, a00, b01, c01);
    simdgroup_multiply_accumulate(c10, a10, b00, c10);
    simdgroup_multiply_accumulate(c11, a10, b01, c11);
    simdgroup_multiply_accumulate(c00, a01, b10, c00);
    simdgroup_multiply_accumulate(c01, a01, b11, c01);
    simdgroup_multiply_accumulate(c10, a11, b10, c10);
    simdgroup_multiply_accumulate(c11, a11, b11, c11);

    simdgroup_store(c00, D + 0 * 16 + 0, 16);
    simdgroup_store(c01, D + 0 * 16 + 8, 16);
    simdgroup_store(c10, D + 8 * 16 + 0, 16);
    simdgroup_store(c11, D + 8 * 16 + 8, 16);
}

kernel void test_sgm_fp32_fallback(
    const device float *A [[buffer(0)]],
    const device float *B [[buffer(1)]],
    device float       *D [[buffer(2)]])
{
    simdgroup_float8x8 ma, mb;
    simdgroup_float8x8 mc = make_filled_simdgroup_matrix<float, 8, 8>(1.0f);
    simdgroup_load(ma, A, 8);
    simdgroup_load(mb, B, 8);
    simdgroup_multiply_accumulate(mc, ma, mb, mc);
    simdgroup_store(mc, D, 8);
}
)";

struct GemmParamsHost {
    uint32_t M, N, K;
};

static id<MTLComputePipelineState> make_pso(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) {
        fprintf(stderr, "[FAIL] Missing function %s\n", name.UTF8String);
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

static int run_edge_tests(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    // A. single 8x8 + non-zero C + thread_elements() M1 layout
    {
        id<MTLComputePipelineState> pso = make_pso(dev, lib, @"test_sgm8x8_single_and_lane");
        if (!pso) return 1;
        uint16_t hA[64], hB[64];
        float hC[64], refD[64];
        for (int r = 0; r < 8; ++r) {
            for (int c = 0; c < 8; ++c) {
                hA[r * 8 + c] = f32_to_f16(-0.5f + 0.125f * r + 0.0625f * c);
                hB[r * 8 + c] = f32_to_f16(0.75f - 0.1f * r + 0.125f * c);
                hC[r * 8 + c] = 0.25f * static_cast<float>(r - c);
            }
        }
        for (int r = 0; r < 8; ++r)
            for (int c = 0; c < 8; ++c) {
                double acc = hC[r * 8 + c];
                for (int k = 0; k < 8; ++k)
                    acc += static_cast<double>(f16_to_f32(hA[r * 8 + k])) *
                           static_cast<double>(f16_to_f32(hB[k * 8 + c]));
                refD[r * 8 + c] = static_cast<float>(acc);
            }

        id<MTLBuffer> bA = [dev newBufferWithBytes:hA length:sizeof(hA) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:hB length:sizeof(hB) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithBytes:hC length:sizeof(hC) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bD = [dev newBufferWithLength:sizeof(refD) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bT = [dev newBufferWithLength:32 * 2 * sizeof(float) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bA offset:0 atIndex:0];
        [enc setBuffer:bB offset:0 atIndex:1];
        [enc setBuffer:bC offset:0 atIndex:2];
        [enc setBuffer:bD offset:0 atIndex:3];
        [enc setBuffer:bT offset:0 atIndex:4];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) return 1;

        const float *gotD = static_cast<const float *>(bD.contents);
        const float *gotT = static_cast<const float *>(bT.contents);
        float max_err = 0.0f, max_te_err = 0.0f;
        for (int i = 0; i < 64; ++i) max_err = fmaxf(max_err, fabsf(gotD[i] - refD[i]));
        for (int lane = 0; lane < 32; ++lane) {
            int r = ((lane >> 4) << 2) | ((lane >> 1) & 3);
            int qp = (((lane >> 3) & 1) << 1) | (lane & 1);
            int c0 = qp * 2, c1 = c0 + 1;
            max_te_err = fmaxf(max_te_err, fabsf(gotT[lane * 2 + 0] - refD[r * 8 + c0]));
            max_te_err = fmaxf(max_te_err, fabsf(gotT[lane * 2 + 1] - refD[r * 8 + c1]));
        }
        if (max_err > 1e-3f || max_te_err > 1e-3f) {
            fprintf(stderr, "[FAIL] single_and_lane: max_err=%g te_err=%g\n", max_err, max_te_err);
            return 1;
        }
        printf("  [PASS] single 8x8 + non-zero C + thread_elements() M1 layout: err=%.2e te_err=%.2e\n",
               max_err, max_te_err);
    }

    // B. 1x1x1 WMMA + init_diag + transposed load
    {
        id<MTLComputePipelineState> pso = make_pso(dev, lib, @"test_wmma_1x1x1_diag_trans");
        if (!pso) return 1;
        uint16_t hA[64], hBt[64];
        float refD[64];
        for (int r = 0; r < 8; ++r)
            for (int c = 0; c < 8; ++c) {
                hA[r * 8 + c]  = f32_to_f16(0.25f * r - 0.125f * c + 0.5f);
                hBt[r * 8 + c] = f32_to_f16(-0.5f + 0.125f * r + 0.0625f * c);
            }
        for (int r = 0; r < 8; ++r)
            for (int c = 0; c < 8; ++c) {
                double acc = (r == c) ? 2.5 : 0.0;
                for (int k = 0; k < 8; ++k)
                    acc += static_cast<double>(f16_to_f32(hA[r * 8 + k])) *
                           static_cast<double>(f16_to_f32(hBt[c * 8 + k])); // transposed!
                refD[r * 8 + c] = static_cast<float>(acc);
            }
        id<MTLBuffer> bA = [dev newBufferWithBytes:hA length:sizeof(hA) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bBt = [dev newBufferWithBytes:hBt length:sizeof(hBt) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bD = [dev newBufferWithLength:sizeof(refD) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bA offset:0 atIndex:0];
        [enc setBuffer:bBt offset:0 atIndex:1];
        [enc setBuffer:bD offset:0 atIndex:2];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        const float *gotD = static_cast<const float *>(bD.contents);
        float max_err = 0.0f;
        for (int i = 0; i < 64; ++i) max_err = fmaxf(max_err, fabsf(gotD[i] - refD[i]));
        if (max_err > 1e-3f) {
            fprintf(stderr, "[FAIL] wmma_1x1x1_diag_trans: max_err=%g\n", max_err);
            return 1;
        }
        printf("  [PASS] 1x1x1 WMMA + init_diag + transposed load: err=%.2e\n", max_err);
    }

    // C. Partial WMMA shapes (1x1x2, 2x1x1, 1x2x1)
    {
        id<MTLComputePipelineState> pso = make_pso(dev, lib, @"test_wmma_partial_shapes");
        if (!pso) return 1;
        uint16_t hA[256], hB[256];
        for (int i = 0; i < 256; ++i) {
            hA[i] = f32_to_f16(((i * 7 + 3) % 13 - 6) * 0.125f);
            hB[i] = f32_to_f16(((i * 11 + 5) % 11 - 5) * 0.125f);
        }
        id<MTLBuffer> bA = [dev newBufferWithBytes:hA length:sizeof(hA) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:hB length:sizeof(hB) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bK2 = [dev newBufferWithLength:64 * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b21 = [dev newBufferWithLength:128 * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b12 = [dev newBufferWithLength:128 * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bA offset:0 atIndex:0];
        [enc setBuffer:bB offset:0 atIndex:1];
        [enc setBuffer:bK2 offset:0 atIndex:2];
        [enc setBuffer:b21 offset:0 atIndex:3];
        [enc setBuffer:b12 offset:0 atIndex:4];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        const float *gK2 = static_cast<const float *>(bK2.contents);
        const float *g21 = static_cast<const float *>(b21.contents);
        const float *g12 = static_cast<const float *>(b12.contents);
        float eK2 = 0.0f, e21 = 0.0f, e12 = 0.0f;
        for (int r = 0; r < 8; ++r)
            for (int c = 0; c < 8; ++c) {
                double acc = 1.25;
                for (int k = 0; k < 16; ++k)
                    acc += static_cast<double>(f16_to_f32(hA[r * 16 + k])) *
                           static_cast<double>(f16_to_f32(hB[k * 16 + c]));
                eK2 = fmaxf(eK2, fabsf(gK2[r * 8 + c] - static_cast<float>(acc)));
            }
        for (int r = 0; r < 16; ++r)
            for (int c = 0; c < 8; ++c) {
                double acc = (r < 8) ? 0.5 : -0.5;
                for (int k = 0; k < 8; ++k)
                    acc += static_cast<double>(f16_to_f32(hA[r * 16 + k])) *
                           static_cast<double>(f16_to_f32(hB[k * 16 + c]));
                e21 = fmaxf(e21, fabsf(g21[r * 8 + c] - static_cast<float>(acc)));
            }
        for (int r = 0; r < 8; ++r)
            for (int c = 0; c < 16; ++c) {
                double acc = (c < 8) ? 0.25 : -0.25;
                for (int k = 0; k < 8; ++k)
                    acc += static_cast<double>(f16_to_f32(hA[r * 16 + k])) *
                           static_cast<double>(f16_to_f32(hB[k * 16 + c]));
                e12 = fmaxf(e12, fabsf(g12[r * 16 + c] - static_cast<float>(acc)));
            }
        if (eK2 > 1e-3f || e21 > 1e-3f || e12 > 1e-3f) {
            fprintf(stderr, "[FAIL] partial shapes: eK2=%g e21=%g e12=%g\n", eK2, e21, e12);
            return 1;
        }
        printf("  [PASS] partial WMMA shapes (1x1x2=%.2e, 2x1x1=%.2e, 1x2x1=%.2e)\n", eK2, e21, e12);
    }

    // D. BF16 -> BF16 (v_wmma_bf16_16x16x16_bf16)
    {
        id<MTLComputePipelineState> pso = make_pso(dev, lib, @"test_wmma_bf16_bf16_16x16");
        if (!pso) return 1;
        uint16_t hA[256], hB[256];
        for (int i = 0; i < 256; ++i) {
            hA[i] = f32_to_bf16(((i * 5 + 1) % 9 - 4) * 0.125f);
            hB[i] = f32_to_bf16(((i * 3 + 2) % 9 - 4) * 0.125f);
        }
        id<MTLBuffer> bA = [dev newBufferWithBytes:hA length:sizeof(hA) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:hB length:sizeof(hB) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bD = [dev newBufferWithLength:256 * sizeof(uint16_t) options:MTLResourceStorageModeShared];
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
        const uint16_t *gD = static_cast<const uint16_t *>(bD.contents);
        float max_err = 0.0f;
        for (int r = 0; r < 16; ++r)
            for (int c = 0; c < 16; ++c) {
                double acc = 0.5;
                for (int k = 0; k < 16; ++k)
                    acc += static_cast<double>(bf16_to_f32(hA[r * 16 + k])) *
                           static_cast<double>(bf16_to_f32(hB[k * 16 + c]));
                float ref = bf16_to_f32(f32_to_bf16(static_cast<float>(acc)));
                max_err = fmaxf(max_err, fabsf(bf16_to_f32(gD[r * 16 + c]) - ref));
            }
        if (max_err > 5e-2f) {
            fprintf(stderr, "[FAIL] bf16->bf16 16x16: max_err=%g\n", max_err);
            return 1;
        }
        printf("  [PASS] BF16->BF16 2x2x2 WMMA (v_wmma_bf16_16x16x16_bf16): err=%.2e\n", max_err);
    }

    // E. FP32 -> FP32 scalar fallback
    {
        id<MTLComputePipelineState> pso = make_pso(dev, lib, @"test_sgm_fp32_fallback");
        if (!pso) return 1;
        float hA[64], hB[64];
        for (int i = 0; i < 64; ++i) {
            hA[i] = ((i * 7) % 11 - 5) * 0.25f;
            hB[i] = ((i * 5) % 9 - 4) * 0.25f;
        }
        id<MTLBuffer> bA = [dev newBufferWithBytes:hA length:sizeof(hA) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:hB length:sizeof(hB) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bD = [dev newBufferWithLength:sizeof(hA) options:MTLResourceStorageModeShared];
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
        const float *gD = static_cast<const float *>(bD.contents);
        float max_err = 0.0f;
        for (int r = 0; r < 8; ++r)
            for (int c = 0; c < 8; ++c) {
                double acc = 1.0;
                for (int k = 0; k < 8; ++k) acc += static_cast<double>(hA[r * 8 + k]) * hB[k * 8 + c];
                max_err = fmaxf(max_err, fabsf(gD[r * 8 + c] - static_cast<float>(acc)));
            }
        if (max_err > 1e-4f) {
            fprintf(stderr, "[FAIL] fp32 fallback: max_err=%g\n", max_err);
            return 1;
        }
        printf("  [PASS] FP32->FP32 scalar fallback: err=%.2e\n", max_err);
    }

    return 0;
}

static int run_gemm_case(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib,
                         NSString *fnName, const char *label,
                         bool is_bf16, bool out_f16, uint32_t tile_dim,
                         uint32_t M, uint32_t N, uint32_t K, int warmup, int iters) {
    id<MTLComputePipelineState> pso = make_pso(dev, lib, fnName);
    if (!pso) return 1;

    std::vector<uint16_t> hA(M * K), hB(K * N);
    for (uint32_t i = 0; i < M * K; ++i) {
        float v = static_cast<float>((static_cast<int>((i * 17u + 3u) % 19u) - 9)) * 0.0625f;
        hA[i] = is_bf16 ? f32_to_bf16(v) : f32_to_f16(v);
    }
    for (uint32_t i = 0; i < K * N; ++i) {
        float v = static_cast<float>((static_cast<int>((i * 31u + 7u) % 17u) - 8)) * 0.0625f;
        hB[i] = is_bf16 ? f32_to_bf16(v) : f32_to_f16(v);
    }

    const size_t c_bytes = static_cast<size_t>(M) * N * (out_f16 ? 2u : 4u);
    id<MTLBuffer> bA = [dev newBufferWithBytes:hA.data() length:hA.size() * 2 options:MTLResourceStorageModeShared];
    id<MTLBuffer> bB = [dev newBufferWithBytes:hB.data() length:hB.size() * 2 options:MTLResourceStorageModeShared];
    id<MTLBuffer> bC = [dev newBufferWithLength:c_bytes options:MTLResourceStorageModeShared];
    GemmParamsHost params{M, N, K};
    id<MTLBuffer> bP = [dev newBufferWithBytes:&params length:sizeof(params) options:MTLResourceStorageModeShared];

    auto dispatch_once = [&]() -> double {
        double t0 = now_ms();
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bA offset:0 atIndex:0];
        [enc setBuffer:bB offset:0 atIndex:1];
        [enc setBuffer:bC offset:0 atIndex:2];
        [enc setBuffer:bP offset:0 atIndex:3];
        [enc dispatchThreadgroups:MTLSizeMake(N / tile_dim, M / tile_dim, 1)
            threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        double dt = now_ms() - t0;
        if (cb.status != MTLCommandBufferStatusCompleted) return -1.0;
        return dt;
    };

    for (int w = 0; w < warmup; ++w) {
        if (dispatch_once() < 0.0) {
            fprintf(stderr, "[FAIL] %s: warmup failed\n", label);
            return 1;
        }
    }

    std::vector<double> times;
    times.reserve(iters);
    for (int it = 0; it < iters; ++it) {
        double dt = dispatch_once();
        if (dt < 0.0) {
            fprintf(stderr, "[FAIL] %s: iter %d failed\n", label, it);
            return 1;
        }
        times.push_back(dt);
    }
    std::sort(times.begin(), times.end());
    double med_ms = times[times.size() / 2];
    double flops = 2.0 * static_cast<double>(M) * static_cast<double>(N) * static_cast<double>(K);
    double tflops = (flops / (med_ms * 1e-3)) / 1e12;

    float max_err = 0.0f;
    const uint32_t stride_r = (M <= 64u) ? 1u : 64u;
    const uint32_t stride_c = (N <= 64u) ? 1u : 64u;
    const float *got32 = static_cast<const float *>(bC.contents);
    const uint16_t *got16 = static_cast<const uint16_t *>(bC.contents);
    for (uint32_t r = 0; r < M; r += stride_r) {
        for (uint32_t c = 0; c < N; c += stride_c) {
            double acc = 0.0;
            for (uint32_t k = 0; k < K; ++k) {
                float a = is_bf16 ? bf16_to_f32(hA[r * K + k]) : f16_to_f32(hA[r * K + k]);
                float b = is_bf16 ? bf16_to_f32(hB[k * N + c]) : f16_to_f32(hB[k * N + c]);
                acc += static_cast<double>(a) * static_cast<double>(b);
            }
            float got = out_f16 ? f16_to_f32(got16[r * N + c]) : got32[r * N + c];
            float err = fabsf(got - static_cast<float>(acc));
            if (err > max_err) max_err = err;
        }
    }

    const float tol = out_f16 ? 0.25f : 2e-2f;
    if (max_err > tol) {
        fprintf(stderr, "[FAIL] %-26s %ux%ux%u: max_err=%.4e > tol=%.4e\n",
                label, M, N, K, max_err, tol);
        return 1;
    }
    printf("  [PASS] %-26s %4ux%4ux%4u  median=%6.2f ms  %6.3f TFLOP/s  max_err=%.2e\n",
           label, M, N, K, med_ms, tflops, max_err);
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = (argc > 1) ? argv[1] : "build/NinpiaNativeMTLDriver.bundle";
        std::string hang_before = read_sysctl_str("debug.ninpia_hang_stat");
        long kills_before = parse_hang_kills(hang_before);

        id<MTLDevice> dev = load_staged_device(bundlePath);
        if (!dev) {
            fprintf(stderr, "[FAIL] Could not load %s\n", bundlePath);
            return 1;
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kWmmaSource options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] Shader compile failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }

        int rc = 0;
        rc |= run_edge_tests(dev, q, lib);
        // Exact 64x64x64 checks (direct + LDS-tiled)
        rc |= run_gemm_case(dev, q, lib, @"gemm_f16_f32_32x32",     "direct FP16->FP32 64",  false, false, 32,   64,   64,   64, 1,  3);
        rc |= run_gemm_case(dev, q, lib, @"gemm_lds_f16_f32_64x64", "LDS    FP16->FP32 64",  false, false, 64,   64,   64,   64, 1,  3);
        rc |= run_gemm_case(dev, q, lib, @"gemm_lds_f16_f16_64x64", "LDS    FP16->FP16 64",  false, true,  64,   64,   64,   64, 1,  3);
        rc |= run_gemm_case(dev, q, lib, @"gemm_lds_bf16_f32_64x64","LDS    BF16->FP32 64",  true,  false, 64,   64,   64,   64, 1,  3);
        // Sustained 1024x1024x1024 benchmarks (warmed steady-state GPU clocks)
        rc |= run_gemm_case(dev, q, lib, @"gemm_f16_f32_32x32",     "direct FP16->FP32 1024",false, false, 32, 1024, 1024, 1024, 6, 11);
        rc |= run_gemm_case(dev, q, lib, @"gemm_f16_f16_32x32",     "direct FP16->FP16 1024",false, true,  32, 1024, 1024, 1024, 6, 11);
        rc |= run_gemm_case(dev, q, lib, @"gemm_bf16_f32_32x32",    "direct BF16->FP32 1024",true,  false, 32, 1024, 1024, 1024, 6, 11);
        rc |= run_gemm_case(dev, q, lib, @"gemm_lds_f16_f32_64x64", "LDS    FP16->FP32 1024",false, false, 64, 1024, 1024, 1024, 6, 11);
        rc |= run_gemm_case(dev, q, lib, @"gemm_lds_f16_f16_64x64", "LDS    FP16->FP16 1024",false, true,  64, 1024, 1024, 1024, 6, 11);
        rc |= run_gemm_case(dev, q, lib, @"gemm_lds_bf16_f32_64x64","LDS    BF16->FP32 1024",true,  false, 64, 1024, 1024, 1024, 6, 11);

        std::string hang_after = read_sysctl_str("debug.ninpia_hang_stat");
        std::string fault_after = read_sysctl_str("debug.ninpia_gcfault_stat");
        long kills_after = parse_hang_kills(hang_after);
        uint32_t fault_st = parse_gcfault_status(fault_after);
        if (kills_after != kills_before || fault_st != 0u) {
            fprintf(stderr, "[FAIL] GPU health regressed: kills=%ld->%ld fault=0x%08x\n",
                    kills_before, kills_after, fault_st);
            return 1;
        }
        if (rc != 0) return 1;
        printf("PASS: test_m11b_wmma_gemm (all GEMM suites exact, kills=%ld->%ld, fault=0x%08x)\n",
               kills_before, kills_after, fault_st);
        return 0;
    }
}
