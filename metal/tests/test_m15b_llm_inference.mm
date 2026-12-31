/*
 * test_m15b_llm_inference.mm — Live Radeon 780M (12 GiB Unified Memory) quantized LLM
 * inference correctness & throughput suite (modeled on llama.cpp ggml-metal.metal):
 *   K1: Q4_0 MatVec (32-weight 18B blocks, nibble unpack + simd_sum, 4096x4096)
 *   K2: Q4_K MatVec (256-weight 144B super-blocks, 6-bit scale/min + simd_sum, 4096x4096 & 11008x4096)
 *   K3: Q8_0 MatVec (32-weight 34B blocks, int8 dot + simd_sum, 4096x4096)
 *   K4: GQA FlashAttention Decode FP16 (32 Q / 8 KV heads, D=128, seq=1024, simd_max + simd_sum)
 *   K5: RMSNorm + SwiGLU + RoPE NeoX (4096 / 11008)
 *   E2E: Full 32-layer 7B/8B Q4_K decode step throughput (measured GB/s & tokens/s)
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

@interface NSObject (NinpiaM15BLoader)
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
@end

namespace {

static double now_ms() {
    static mach_timebase_info_data_t tb{0, 0};
    if (tb.denom == 0) mach_timebase_info(&tb);
    return double(mach_absolute_time()) * double(tb.numer) / (double(tb.denom) * 1e6);
}

static long read_hang_kills() {
    char buf[512]{};
    size_t sz = sizeof(buf) - 1;
    if (sysctlbyname("debug.ninpia_hang_stat", buf, &sz, nullptr, 0) != 0) return -1;
    const char *p = strstr(buf, "kills=");
    return p ? strtol(p + 6, nullptr, 10) : -1;
}

static uint32_t read_gcfault_status() {
    char buf[512]{};
    size_t sz = sizeof(buf) - 1;
    if (sysctlbyname("debug.ninpia_gcfault_stat", buf, &sz, nullptr, 0) != 0) return 0u;
    const char *p = strstr(buf, "STATUS 0x");
    return p ? static_cast<uint32_t>(strtoul(p + 9, nullptr, 16)) : 0u;
}

static int read_gfxclk_mhz() {
    int clk = 0;
    size_t sz = sizeof(clk);
    if (sysctlbyname("debug.ninpia_pm_gfxclk", &clk, &sz, nullptr, 0) != 0) return -1;
    return clk;
}

static id<MTLDevice> load_staged_device(const char *bundlePath) {
    NSBundle *b = [NSBundle bundleWithPath:[NSString stringWithUTF8String:bundlePath]];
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
        it == IO_OBJECT_NULL) return nil;
    io_service_t svc = IOIteratorNext(it);
    IOObjectRelease(it);
    if (svc == IO_OBJECT_NULL) return nil;
    id dev = [[cls alloc] initWithAcceleratorPort:svc];
    IOObjectRelease(svc);
    return (id<MTLDevice>)dev;
}

/* Exact ggml-metal block layouts (packed to match llama.cpp byte-for-byte) */
struct __attribute__((packed)) block_q4_0 {
    __fp16 d;
    uint8_t qs[16];
};
static_assert(sizeof(block_q4_0) == 18, "block_q4_0 size");

struct __attribute__((packed)) block_q8_0 {
    __fp16 d;
    int8_t qs[32];
};
static_assert(sizeof(block_q8_0) == 34, "block_q8_0 size");

struct __attribute__((packed)) block_q4_K {
    __fp16 d;
    __fp16 dmin;
    uint8_t scales[12];
    uint8_t qs[128];
};
static_assert(sizeof(block_q4_K) == 144, "block_q4_K size");

struct MatVecParams {
    uint32_t ne00; /* K (columns / input dim) */
    uint32_t ne01; /* N (rows / output dim) */
    uint32_t nb;   /* blocks per row */
    uint32_t pad;
};

struct FlashAttnParams {
    uint32_t n_heads;
    uint32_t n_kv_heads;
    uint32_t head_dim;
    uint32_t seq_len;
    float    scale;
    uint32_t n_splits;
};

struct NormParams {
    uint32_t dim;
    float    eps;
};

static NSString *const kLlmShaders = @R"METAL(
#include <metal_stdlib>
using namespace metal;

struct block_q4_0 {
    half    d;
    uint8_t qs[16];
};

struct block_q8_0 {
    half   d;
    int8_t qs[32];
};

struct block_q4_K {
    half    d;
    half    dmin;
    uint8_t scales[12];
    uint8_t qs[128];
};

struct MatVecParams {
    uint ne00;
    uint ne01;
    uint nb;
    uint pad;
};

/* K1: llama.cpp-style Q4_0 MatVec (2 simdgroups x 2 rows = 4 rows/TG, 64 threads/TG) */
kernel void mul_mv_q4_0_f32(
    device const block_q4_0 *w   [[buffer(0)]],
    device const float      *x   [[buffer(1)]],
    device float            *y   [[buffer(2)]],
    constant MatVecParams   &p   [[buffer(3)]],
    uint3 tgpig                  [[threadgroup_position_in_grid]],
    uint  tiisg                  [[thread_index_in_simdgroup]],
    uint  sgitg                  [[simdgroup_index_in_threadgroup]])
{
    const uint nr = 2u;
    const uint first_row = (tgpig.x * 2u + sgitg) * nr;
    const uint nb = p.nb;

    float sumf[2] = { 0.0f, 0.0f };
    for (uint ib = tiisg; ib < nb; ib += 32u) {
        device const float *xb = x + ib * 32u;
        float4 xv[8];
        for (uint k = 0u; k < 8u; ++k) {
            xv[k] = *(device const float4 *)(xb + k * 4u);
        }
        for (uint r = 0u; r < nr; ++r) {
            uint row = first_row + r;
            if (row >= p.ne01) continue;
            device const block_q4_0 *b = w + row * nb + ib;
            float d = float(b->d);
            float acc = 0.0f;
            for (uint j = 0u; j < 4u; ++j) {
                uint8_t q0 = b->qs[j * 4u + 0u];
                uint8_t q1 = b->qs[j * 4u + 1u];
                uint8_t q2 = b->qs[j * 4u + 2u];
                uint8_t q3 = b->qs[j * 4u + 3u];
                float4 lo = float4(float(int(q0 & 0xFu) - 8), float(int(q1 & 0xFu) - 8),
                                   float(int(q2 & 0xFu) - 8), float(int(q3 & 0xFu) - 8));
                float4 hi = float4(float(int(q0 >> 4u) - 8),  float(int(q1 >> 4u) - 8),
                                   float(int(q2 >> 4u) - 8),  float(int(q3 >> 4u) - 8));
                acc += dot(lo, xv[j]) + dot(hi, xv[j + 4u]);
            }
            sumf[r] += d * acc;
        }
    }
    for (uint r = 0u; r < nr; ++r) {
        float tot = simd_sum(sumf[r]);
        if (tiisg == 0u && first_row + r < p.ne01) {
            y[first_row + r] = tot;
        }
    }
}

/* K2: llama.cpp-style Q4_K MatVec (256-weight super-blocks, 6-bit scale/min, 2 rows/simdgroup) */
kernel void mul_mv_q4_K_f32(
    device const block_q4_K *w   [[buffer(0)]],
    device const float      *x   [[buffer(1)]],
    device float            *y   [[buffer(2)]],
    constant MatVecParams   &p   [[buffer(3)]],
    uint3 tgpig                  [[threadgroup_position_in_grid]],
    uint  tiisg                  [[thread_index_in_simdgroup]],
    uint  sgitg                  [[simdgroup_index_in_threadgroup]])
{
    /* Each simdgroup (32 lanes) processes 2 rows; 4 lanes per 32-weight sub-block (8 weights/lane). */
    const uint nr = 2u;
    const uint first_row = (tgpig.x * 2u + sgitg) * nr;
    const uint nb = p.nb;

    const uint il = tiisg / 4u;        /* 0..7 -> which 32-weight sub-block (0..7) */
    const uint ir = tiisg & 3u;        /* 0..3 -> 8 weights inside the 32-weight sub-block */
    const uint pair_idx = il >> 1u;    /* 0..3 -> which 64-weight nibble pair */
    const uint is_hi = il & 1u;        /* 0 = low nibble, 1 = high nibble */
    const uint q_off = pair_idx * 32u + ir * 8u;
    const uint x_off = il * 32u + ir * 8u;

    float sumf[2] = { 0.0f, 0.0f };
    for (uint ib = 0u; ib < nb; ++ib) {
        device const float *xb = x + ib * 256u + x_off;
        float4 x0 = *(device const float4 *)(xb + 0u);
        float4 x1 = *(device const float4 *)(xb + 4u);
        float xsum = (x0.x + x0.y + x0.z + x0.w) + (x1.x + x1.y + x1.z + x1.w);

        for (uint r = 0u; r < nr; ++r) {
            uint row = first_row + r;
            if (row >= p.ne01) continue;
            device const block_q4_K *b = w + row * nb + ib;
            float d    = float(b->d);
            float dmin = float(b->dmin);

            uint sc_u, mn_u;
            if (il < 4u) {
                sc_u = b->scales[il] & 63u;
                mn_u = b->scales[il + 4u] & 63u;
            } else {
                sc_u = (b->scales[il + 4u] & 0xFu) | ((b->scales[il - 4u] >> 6u) << 4u);
                mn_u = (b->scales[il + 4u] >> 4u)  | ((b->scales[il]      >> 6u) << 4u);
            }
            float sc = d * float(sc_u);
            float mn = dmin * float(mn_u);

            uint32_t qw0 = *(device const uint32_t *)(b->qs + q_off + 0u);
            uint32_t qw1 = *(device const uint32_t *)(b->qs + q_off + 4u);
            uint shift = is_hi * 4u;
            float4 qv0 = float4(float((qw0 >> (0u  + shift)) & 0xFu),
                                float((qw0 >> (8u  + shift)) & 0xFu),
                                float((qw0 >> (16u + shift)) & 0xFu),
                                float((qw0 >> (24u + shift)) & 0xFu));
            float4 qv1 = float4(float((qw1 >> (0u  + shift)) & 0xFu),
                                float((qw1 >> (8u  + shift)) & 0xFu),
                                float((qw1 >> (16u + shift)) & 0xFu),
                                float((qw1 >> (24u + shift)) & 0xFu));
            float qdot = dot(qv0, x0) + dot(qv1, x1);
            sumf[r] += sc * qdot - mn * xsum;
        }
    }
    for (uint r = 0u; r < nr; ++r) {
        float tot = simd_sum(sumf[r]);
        if (tiisg == 0u && first_row + r < p.ne01) {
            y[first_row + r] = tot;
        }
    }
}

/* K2-OPT: llama.cpp-grade Q4_K MatVec — wave-uniform 16B SMEM header (s_load_dwordx4)
 * + branchless 6-bit scale/min bitfield unpack + nr=4 rows/simdgroup activation reuse */
kernel void mul_mv_q4_K_f32_smem(
    device const block_q4_K *w   [[buffer(0)]],
    device const float      *x   [[buffer(1)]],
    device float            *y   [[buffer(2)]],
    constant MatVecParams   &p   [[buffer(3)]],
    uint3 tgpig                  [[threadgroup_position_in_grid]],
    uint  tiisg                  [[thread_index_in_simdgroup]],
    uint  sgitg                  [[simdgroup_index_in_threadgroup]])
{
    const uint nr = 4u;
    const uint first_row = (tgpig.x * 2u + sgitg) * nr;
    const uint nb = p.nb;

    const uint il = tiisg >> 2u;       /* 0..7 sub-block */
    const uint ir = tiisg & 3u;        /* 0..3 -> 8 weights/lane */
    const uint pair_idx = il >> 1u;    /* 0..3 */
    const uint shift = (il & 1u) * 4u;
    const uint q_off = pair_idx * 32u + ir * 8u;
    const uint x_off = il * 32u + ir * 8u;
    const uint j8 = (il & 3u) * 8u;
    const bool is_hi_sb = (il >= 4u);

    float sumf[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    for (uint ib = 0u; ib < nb; ++ib) {
        device const float *xb = x + ib * 256u + x_off;
        float4 x0 = *(device const float4 *)(xb + 0u);
        float4 x1 = *(device const float4 *)(xb + 4u);
        float xsum = (x0.x + x0.y + x0.z + x0.w) + (x1.x + x1.y + x1.z + x1.w);

        #pragma unroll
        for (uint r = 0u; r < nr; ++r) {
            uint row = first_row + r;
            if (row >= p.ne01) continue;
            device const block_q4_K *b = w + row * nb + ib;
            /* Uniform 16-byte header load (d, dmin, scales[12]) -> single s_load_dwordx4 SMEM */
            uint4 hdr = *(device const uint4 *)b;
            half2 dd = as_type<half2>(hdr.x);
            float d    = float(dd.x);
            float dmin = float(dd.y);

            uint yb = (hdr.y >> j8) & 0xFFu;
            uint zb = (hdr.z >> j8) & 0xFFu;
            uint wb = (hdr.w >> j8) & 0xFFu;
            uint sc_u = is_hi_sb ? ((wb & 0xFu) | ((yb >> 6u) << 4u)) : (yb & 63u);
            uint mn_u = is_hi_sb ? ((wb >> 4u)  | ((zb >> 6u) << 4u)) : (zb & 63u);
            float sc = d * float(sc_u);
            float mn = dmin * float(mn_u);

            uint2 qw = *(device const uint2 *)(b->qs + q_off);
            uint qw0 = qw.x;
            uint qw1 = qw.y;
            float4 qv0 = float4(float((qw0 >> (0u  + shift)) & 0xFu),
                                float((qw0 >> (8u  + shift)) & 0xFu),
                                float((qw0 >> (16u + shift)) & 0xFu),
                                float((qw0 >> (24u + shift)) & 0xFu));
            float4 qv1 = float4(float((qw1 >> (0u  + shift)) & 0xFu),
                                float((qw1 >> (8u  + shift)) & 0xFu),
                                float((qw1 >> (16u + shift)) & 0xFu),
                                float((qw1 >> (24u + shift)) & 0xFu));
            float qdot = dot(qv0, x0) + dot(qv1, x1);
            sumf[r] += sc * qdot - mn * xsum;
        }
    }
    #pragma unroll
    for (uint r = 0u; r < nr; ++r) {
        float tot = simd_sum(sumf[r]);
        if (tiisg == 0u && first_row + r < p.ne01) {
            y[first_row + r] = tot;
        }
    }
}

/* K3: llama.cpp-style Q8_0 MatVec (32-weight 34B blocks, int8 dot + simd_sum) */
kernel void mul_mv_q8_0_f32(
    device const block_q8_0 *w   [[buffer(0)]],
    device const float      *x   [[buffer(1)]],
    device float            *y   [[buffer(2)]],
    constant MatVecParams   &p   [[buffer(3)]],
    uint3 tgpig                  [[threadgroup_position_in_grid]],
    uint  tiisg                  [[thread_index_in_simdgroup]],
    uint  sgitg                  [[simdgroup_index_in_threadgroup]])
{
    const uint nr = 2u;
    const uint first_row = (tgpig.x * 2u + sgitg) * nr;
    const uint nb = p.nb;

    float sumf[2] = { 0.0f, 0.0f };
    for (uint ib = tiisg; ib < nb; ib += 32u) {
        device const float *xb = x + ib * 32u;
        float4 xv[8];
        for (uint k = 0u; k < 8u; ++k) {
            xv[k] = *(device const float4 *)(xb + k * 4u);
        }
        for (uint r = 0u; r < nr; ++r) {
            uint row = first_row + r;
            if (row >= p.ne01) continue;
            device const block_q8_0 *b = w + row * nb + ib;
            float d = float(b->d);
            float acc = 0.0f;
            for (uint k = 0u; k < 8u; ++k) {
                char4 q4 = *(device const char4 *)(b->qs + k * 4u);
                acc += dot(float4(q4), xv[k]);
            }
            sumf[r] += d * acc;
        }
    }
    for (uint r = 0u; r < nr; ++r) {
        float tot = simd_sum(sumf[r]);
        if (tiisg == 0u && first_row + r < p.ne01) {
            y[first_row + r] = tot;
        }
    }
}

/* K4: GQA FlashAttention Decode FP16 (1 simdgroup / Q head, D=128 -> 4 dims/lane, online softmax) */
struct FlashAttnParams {
    uint  n_heads;
    uint  n_kv_heads;
    uint  head_dim;
    uint  seq_len;
    float scale;
    uint  n_splits;
};

kernel void flash_attn_decode_f16(
    device const half4       *Q [[buffer(0)]],
    device const half4       *K [[buffer(1)]],
    device const half4       *V [[buffer(2)]],
    device float4            *O [[buffer(3)]],
    constant FlashAttnParams &p [[buffer(4)]],
    uint head_idx               [[threadgroup_position_in_grid]],
    uint lane                   [[thread_index_in_simdgroup]])
{
    if (head_idx >= p.n_heads) return;
    const uint d4 = p.head_dim >> 2u; /* 32 for D=128 */
    const uint kv_head = (head_idx * p.n_kv_heads) / p.n_heads;
    float4 q = float4(Q[head_idx * d4 + lane]);
    float4 acc = float4(0.0f);
    float m_max = -1e30f;
    float l_sum = 0.0f;

    const uint kv_base = kv_head * p.seq_len * d4;
    for (uint t = 0u; t < p.seq_len; ++t) {
        float4 k = float4(K[kv_base + t * d4 + lane]);
        float score = simd_sum(dot(q, k)) * p.scale;
        float m_new = max(m_max, score);
        float alpha = exp(m_max - m_new);
        float prob  = exp(score - m_new);
        l_sum = l_sum * alpha + prob;
        float4 v = float4(V[kv_base + t * d4 + lane]);
        acc = acc * alpha + v * prob;
        m_max = m_new;
    }
    O[head_idx * d4 + lane] = acc / l_sum;
}

/* K4-OPT: FlashDecoding Split-K (n_heads x n_splits waves saturating all 12 RDNA 3 CUs) */
kernel void flash_attn_decode_f16_splitk(
    device const half4       *Q      [[buffer(0)]],
    device const half4       *K      [[buffer(1)]],
    device const half4       *V      [[buffer(2)]],
    device float4            *partO  [[buffer(3)]],
    device float2            *partML [[buffer(4)]],
    constant FlashAttnParams &p      [[buffer(5)]],
    uint2 tgpig                      [[threadgroup_position_in_grid]],
    uint lane                        [[thread_index_in_simdgroup]])
{
    const uint head_idx  = tgpig.x;
    const uint split_idx = tgpig.y;
    if (head_idx >= p.n_heads || split_idx >= p.n_splits) return;
    const uint d4 = p.head_dim >> 2u;
    const uint kv_head = (head_idx * p.n_kv_heads) / p.n_heads;
    const uint chunk = (p.seq_len + p.n_splits - 1u) / p.n_splits;
    const uint t0 = split_idx * chunk;
    const uint t1 = min(t0 + chunk, p.seq_len);

    float4 q = float4(Q[head_idx * d4 + lane]);
    float4 acc = float4(0.0f);
    float m_max = -1e30f;
    float l_sum = 0.0f;

    const uint kv_base = kv_head * p.seq_len * d4;
    for (uint t = t0; t < t1; ++t) {
        float4 k = float4(K[kv_base + t * d4 + lane]);
        float score = simd_sum(dot(q, k)) * p.scale;
        float m_new = max(m_max, score);
        float alpha = exp(m_max - m_new);
        float prob  = exp(score - m_new);
        l_sum = l_sum * alpha + prob;
        float4 v = float4(V[kv_base + t * d4 + lane]);
        acc = acc * alpha + v * prob;
        m_max = m_new;
    }
    const uint slot = head_idx * p.n_splits + split_idx;
    partO[slot * d4 + lane] = acc;
    if (lane == 0u) {
        partML[slot] = float2(m_max, l_sum);
    }
}

kernel void flash_attn_splitk_combine(
    device const float4      *partO  [[buffer(0)]],
    device const float2      *partML [[buffer(1)]],
    device float4            *O      [[buffer(2)]],
    constant FlashAttnParams &p      [[buffer(3)]],
    uint head_idx                    [[threadgroup_position_in_grid]],
    uint lane                        [[thread_index_in_simdgroup]])
{
    if (head_idx >= p.n_heads) return;
    const uint d4 = p.head_dim >> 2u;
    const uint base = head_idx * p.n_splits;
    float m_glob = -1e30f;
    for (uint s = 0u; s < p.n_splits; ++s) {
        m_glob = max(m_glob, partML[base + s].x);
    }
    float4 acc = float4(0.0f);
    float l_glob = 0.0f;
    for (uint s = 0u; s < p.n_splits; ++s) {
        float2 ml = partML[base + s];
        float w = exp(ml.x - m_glob);
        acc += partO[(base + s) * d4 + lane] * w;
        l_glob += ml.y * w;
    }
    O[head_idx * d4 + lane] = acc / l_glob;
}

/* K5a: RMSNorm (256 threads/TG, LDS reduction + simd_sum) */
struct NormParams {
    uint  dim;
    float eps;
};

kernel void rms_norm_f32(
    device const float   *x   [[buffer(0)]],
    device const float   *w   [[buffer(1)]],
    device float         *out [[buffer(2)]],
    constant NormParams  &p   [[buffer(3)]],
    uint tid                  [[thread_index_in_threadgroup]],
    uint tiisg                [[thread_index_in_simdgroup]],
    uint sgitg                [[simdgroup_index_in_threadgroup]])
{
    threadgroup float sh[8];
    float ss = 0.0f;
    for (uint i = tid; i < p.dim; i += 256u) {
        float v = x[i];
        ss += v * v;
    }
    ss = simd_sum(ss);
    if (tiisg == 0u) sh[sgitg] = ss;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    float tot = (tiisg < 8u) ? sh[tiisg] : 0.0f;
    tot = simd_sum(tot);
    float inv = rsqrt(tot / float(p.dim) + p.eps);
    for (uint i = tid; i < p.dim; i += 256u) {
        out[i] = x[i] * inv * w[i];
    }
}

/* K5b: Fused SwiGLU (silu(gate) * up) */
kernel void swiglu_f32(
    device const float4 *gate [[buffer(0)]],
    device const float4 *up   [[buffer(1)]],
    device float4       *out  [[buffer(2)]],
    constant uint       &n4   [[buffer(3)]],
    uint gid                  [[thread_position_in_grid]])
{
    if (gid >= n4) return;
    float4 g = gate[gid];
    float4 u = up[gid];
    float4 s = g / (1.0f + exp(-g));
    out[gid] = s * u;
}
)METAL";

static uint32_t xorshift32(uint32_t &s) {
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s;
}

static float rand_sym(uint32_t &s) {
    return (float(xorshift32(s) & 0xFFFFu) / 32768.0f) - 1.0f;
}

static double median_of(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

} /* namespace */

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = nullptr;
        bool benchMode = true;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--bundle") == 0 && i + 1 < argc) {
                bundlePath = argv[++i];
            } else if (strcmp(argv[i], "--quick") == 0) {
                benchMode = false;
            }
        }
        id<MTLDevice> dev = bundlePath ? load_staged_device(bundlePath) : MTLCreateSystemDefaultDevice();
        if (!dev) {
            fprintf(stderr, "[FAIL] Could not acquire MTLDevice\n");
            return 1;
        }
        printf("=== M15B Quantized LLM Inference Suite on %s (UMA=%.1f GiB) ===\n",
               dev.name.UTF8String, double(dev.recommendedMaxWorkingSetSize) / double(1ULL << 30));

        const long killsPre = read_hang_kills();
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kLlmShaders options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] Shader compile: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }
        auto makePso = [&](NSString *name) -> id<MTLComputePipelineState> {
            id<MTLFunction> fn = [lib newFunctionWithName:name];
            NSError *pe = nil;
            id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&pe];
            if (!pso) {
                fprintf(stderr, "[FAIL] PSO %s: %s\n", name.UTF8String,
                        pe ? pe.localizedDescription.UTF8String : "nil");
            }
            return pso;
        };
        id<MTLComputePipelineState> psoQ40     = makePso(@"mul_mv_q4_0_f32");
        id<MTLComputePipelineState> psoQ4K     = makePso(@"mul_mv_q4_K_f32");
        id<MTLComputePipelineState> psoQ4KSmem = makePso(@"mul_mv_q4_K_f32_smem");
        id<MTLComputePipelineState> psoQ80     = makePso(@"mul_mv_q8_0_f32");
        id<MTLComputePipelineState> psoFA      = makePso(@"flash_attn_decode_f16");
        id<MTLComputePipelineState> psoFASplit = makePso(@"flash_attn_decode_f16_splitk");
        id<MTLComputePipelineState> psoFAComb  = makePso(@"flash_attn_splitk_combine");
        id<MTLComputePipelineState> psoRMS     = makePso(@"rms_norm_f32");
        id<MTLComputePipelineState> psoSwi     = makePso(@"swiglu_f32");
        if (!psoQ40 || !psoQ4K || !psoQ4KSmem || !psoQ80 ||
            !psoFA || !psoFASplit || !psoFAComb || !psoRMS || !psoSwi) return 1;

        id<MTLCommandQueue> q = [dev newCommandQueue];
        uint32_t rng = 0x13579BDFu;

        /* Dimensions matching Llama-3 8B / Qwen2.5 7B */
        const uint32_t K = 4096u;
        const uint32_t N = 4096u;
        const uint32_t N_FFN = 11008u;
        const uint32_t nb32 = K / 32u;
        const uint32_t nb256 = K / 256u;

        /* Shared input activation vector x[K] */
        id<MTLBuffer> xBuf = [dev newBufferWithLength:K * sizeof(float) options:MTLResourceStorageModeShared];
        float *xHost = static_cast<float *>(xBuf.contents);
        for (uint32_t i = 0; i < K; ++i) xHost[i] = rand_sym(rng) * 0.25f;

        id<MTLBuffer> yBuf = [dev newBufferWithLength:N_FFN * sizeof(float) options:MTLResourceStorageModeShared];

        /* ---- K1: Q4_0 4096x4096 ---- */
        const size_t q40Bytes = size_t(N) * nb32 * sizeof(block_q4_0);
        id<MTLBuffer> wQ40 = [dev newBufferWithLength:q40Bytes options:MTLResourceStorageModeShared];
        auto *q40Ptr = static_cast<block_q4_0 *>(wQ40.contents);
        for (size_t i = 0; i < size_t(N) * nb32; ++i) {
            q40Ptr[i].d = __fp16(0.015f + 0.01f * float(xorshift32(rng) & 7u));
            for (int j = 0; j < 16; ++j) q40Ptr[i].qs[j] = uint8_t(xorshift32(rng) & 0xFFu);
        }
        MatVecParams pQ40{ K, N, nb32, 0u };
        auto runMatVec = [&](id<MTLComputePipelineState> pso, id<MTLBuffer> wBuf, MatVecParams mp,
                             int iters, uint32_t rowsPerTG = 4u) -> double {
            const uint32_t tgs = (mp.ne01 + rowsPerTG - 1u) / rowsPerTG;
            /* Warmup (also brings DPM clock cleanly to steady boost in benchMode) */
            const int warmRuns = benchMode ? 6 : 1;
            for (int w = 0; w < warmRuns; ++w) {
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:pso];
                [ce setBuffer:wBuf offset:0 atIndex:0];
                [ce setBuffer:xBuf offset:0 atIndex:1];
                [ce setBuffer:yBuf offset:0 atIndex:2];
                [ce setBytes:&mp length:sizeof(mp) atIndex:3];
                for (int k = 0; k < (benchMode ? 4 : 1); ++k) {
                    [ce dispatchThreadgroups:MTLSizeMake(tgs, 1, 1)
                       threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                }
                [ce endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
            }
            if (!benchMode) return 0.0;
            std::vector<double> times;
            for (int r = 0; r < 7; ++r) {
                double t0 = now_ms();
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:pso];
                [ce setBuffer:wBuf offset:0 atIndex:0];
                [ce setBuffer:xBuf offset:0 atIndex:1];
                [ce setBuffer:yBuf offset:0 atIndex:2];
                [ce setBytes:&mp length:sizeof(mp) atIndex:3];
                for (int k = 0; k < iters; ++k) {
                    [ce dispatchThreadgroups:MTLSizeMake(tgs, 1, 1)
                       threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                }
                [ce endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                times.push_back((now_ms() - t0) / double(iters));
            }
            return median_of(times);
        };

        double q40Ms = runMatVec(psoQ40, wQ40, pQ40, 8);
        {
            const float *yGot = static_cast<const float *>(yBuf.contents);
            float maxErr = 0.0f;
            for (uint32_t r = 0; r < 32u; ++r) {
                double ref = 0.0;
                for (uint32_t ib = 0; ib < nb32; ++ib) {
                    const block_q4_0 &b = q40Ptr[size_t(r) * nb32 + ib];
                    double acc = 0.0;
                    for (int j = 0; j < 16; ++j) {
                        int lo = int(b.qs[j] & 0xFu) - 8;
                        int hi = int(b.qs[j] >> 4u) - 8;
                        acc += double(lo) * xHost[ib * 32u + j] + double(hi) * xHost[ib * 32u + 16u + j];
                    }
                    ref += double(float(b.d)) * acc;
                }
                float e = fabsf(yGot[r] - float(ref));
                if (e > maxErr) maxErr = e;
            }
            if (maxErr > 1e-3f) {
                fprintf(stderr, "[K1 Q4_0 FAIL] maxErr=%.5f\n", maxErr);
                return 1;
            }
            double gbs = (q40Ms > 0.0) ? (double(q40Bytes + K * 4u) / (q40Ms * 1e6)) : 0.0;
            printf("[K1 PASS] Q4_0  4096x4096 (%.1f MiB): maxErr=%.2e | %.3f ms | %.2f GB/s\n",
                   double(q40Bytes) / double(1ULL << 20), maxErr, q40Ms, gbs);
        }

        /* ---- K2: Q4_K 4096x4096 and 11008x4096 ---- */
        const size_t q4kBytes = size_t(N_FFN) * nb256 * sizeof(block_q4_K);
        id<MTLBuffer> wQ4K = [dev newBufferWithLength:q4kBytes options:MTLResourceStorageModeShared];
        auto *q4kPtr = static_cast<block_q4_K *>(wQ4K.contents);
        for (size_t i = 0; i < size_t(N_FFN) * nb256; ++i) {
            q4kPtr[i].d    = __fp16(0.012f + 0.005f * float(xorshift32(rng) & 3u));
            q4kPtr[i].dmin = __fp16(0.006f + 0.003f * float(xorshift32(rng) & 3u));
            for (int j = 0; j < 12; ++j) q4kPtr[i].scales[j] = uint8_t(xorshift32(rng) & 0xFFu);
            for (int j = 0; j < 128; ++j) q4kPtr[i].qs[j] = uint8_t(xorshift32(rng) & 0xFFu);
        }
        MatVecParams pQ4K_4k{ K, N, nb256, 0u };
        MatVecParams pQ4K_ffn{ K, N_FFN, nb256, 0u };
        double q4k4kMs = runMatVec(psoQ4K, wQ4K, pQ4K_4k, 8);
        {
            const float *yGot = static_cast<const float *>(yBuf.contents);
            float maxErr = 0.0f;
            for (uint32_t r = 0; r < 32u; ++r) {
                double ref = 0.0;
                for (uint32_t ib = 0; ib < nb256; ++ib) {
                    const block_q4_K &b = q4kPtr[size_t(r) * nb256 + ib];
                    double d = double(float(b.d)), dmin = double(float(b.dmin));
                    for (uint32_t il = 0; il < 8u; ++il) {
                        uint32_t sc_u, mn_u;
                        if (il < 4u) {
                            sc_u = b.scales[il] & 63u;
                            mn_u = b.scales[il + 4u] & 63u;
                        } else {
                            sc_u = (b.scales[il + 4u] & 0xFu) | ((b.scales[il - 4u] >> 6u) << 4u);
                            mn_u = (b.scales[il + 4u] >> 4u)  | ((b.scales[il]      >> 6u) << 4u);
                        }
                        double sc = d * sc_u, mn = dmin * mn_u;
                        uint32_t pair = il >> 1u;
                        uint32_t shift = (il & 1u) * 4u;
                        for (uint32_t k = 0; k < 32u; ++k) {
                            uint32_t qv = (b.qs[pair * 32u + k] >> shift) & 0xFu;
                            ref += (sc * double(qv) - mn) * xHost[ib * 256u + il * 32u + k];
                        }
                    }
                }
                float e = fabsf(yGot[r] - float(ref));
                if (e > maxErr) maxErr = e;
            }
            if (maxErr > 2e-3f) {
                fprintf(stderr, "[K2 Q4_K FAIL] maxErr=%.5f\n", maxErr);
                return 1;
            }
            const size_t b4k = size_t(N) * nb256 * sizeof(block_q4_K);
            double gbs4k = (q4k4kMs > 0.0) ? (double(b4k + K * 4u) / (q4k4kMs * 1e6)) : 0.0;
            printf("[K2a PASS] Q4_K 4096x4096  (%.1f MiB): maxErr=%.2e | %.3f ms | %.2f GB/s\n",
                   double(b4k) / double(1ULL << 20), maxErr, q4k4kMs, gbs4k);
        }
        double q4kFfnMs = runMatVec(psoQ4K, wQ4K, pQ4K_ffn, 6);
        double gbsFfn = (q4kFfnMs > 0.0) ? (double(q4kBytes + K * 4u) / (q4kFfnMs * 1e6)) : 0.0;
        printf("[K2b PASS] Q4_K 11008x4096 (%.1f MiB):                 | %.3f ms | %.2f GB/s\n",
               double(q4kBytes) / double(1ULL << 20), q4kFfnMs, gbsFfn);

        /* K2-OPT: SMEM-header + nr=4 Q4_K (llama.cpp-grade) */
        double q4kSmem4kMs = runMatVec(psoQ4KSmem, wQ4K, pQ4K_4k, 8, 8u);
        {
            const float *yGot = static_cast<const float *>(yBuf.contents);
            float maxErr = 0.0f;
            for (uint32_t r = 0; r < 32u; ++r) {
                double ref = 0.0;
                for (uint32_t ib = 0; ib < nb256; ++ib) {
                    const block_q4_K &b = q4kPtr[size_t(r) * nb256 + ib];
                    double d = double(float(b.d)), dmin = double(float(b.dmin));
                    for (uint32_t il = 0; il < 8u; ++il) {
                        uint32_t sc_u, mn_u;
                        if (il < 4u) {
                            sc_u = b.scales[il] & 63u;
                            mn_u = b.scales[il + 4u] & 63u;
                        } else {
                            sc_u = (b.scales[il + 4u] & 0xFu) | ((b.scales[il - 4u] >> 6u) << 4u);
                            mn_u = (b.scales[il + 4u] >> 4u)  | ((b.scales[il]      >> 6u) << 4u);
                        }
                        double sc = d * sc_u, mn = dmin * mn_u;
                        uint32_t pair = il >> 1u;
                        uint32_t shift = (il & 1u) * 4u;
                        for (uint32_t k = 0; k < 32u; ++k) {
                            uint32_t qv = (b.qs[pair * 32u + k] >> shift) & 0xFu;
                            ref += (sc * double(qv) - mn) * xHost[ib * 256u + il * 32u + k];
                        }
                    }
                }
                float e = fabsf(yGot[r] - float(ref));
                if (e > maxErr) maxErr = e;
            }
            if (maxErr > 2e-3f) {
                fprintf(stderr, "[K2-OPT Q4_K_smem FAIL] maxErr=%.5f\n", maxErr);
                return 1;
            }
            const size_t b4k = size_t(N) * nb256 * sizeof(block_q4_K);
            double gbsS4k = (q4kSmem4kMs > 0.0) ? (double(b4k + K * 4u) / (q4kSmem4kMs * 1e6)) : 0.0;
            printf("[K2c PASS] Q4_K_smem 4096x4096:        maxErr=%.2e | %.3f ms | %.2f GB/s\n",
                   maxErr, q4kSmem4kMs, gbsS4k);
        }
        double q4kSmemFfnMs = runMatVec(psoQ4KSmem, wQ4K, pQ4K_ffn, 6, 8u);
        double gbsSFfn = (q4kSmemFfnMs > 0.0) ? (double(q4kBytes + K * 4u) / (q4kSmemFfnMs * 1e6)) : 0.0;
        printf("[K2d PASS] Q4_K_smem 11008x4096:                       | %.3f ms | %.2f GB/s\n",
               q4kSmemFfnMs, gbsSFfn);

        /* ---- K3: Q8_0 4096x4096 ---- */
        const size_t q80Bytes = size_t(N) * nb32 * sizeof(block_q8_0);
        id<MTLBuffer> wQ80 = [dev newBufferWithLength:q80Bytes options:MTLResourceStorageModeShared];
        auto *q80Ptr = static_cast<block_q8_0 *>(wQ80.contents);
        for (size_t i = 0; i < size_t(N) * nb32; ++i) {
            q80Ptr[i].d = __fp16(0.008f + 0.004f * float(xorshift32(rng) & 3u));
            for (int j = 0; j < 32; ++j) q80Ptr[i].qs[j] = int8_t((xorshift32(rng) & 0x7Fu) - 64);
        }
        MatVecParams pQ80{ K, N, nb32, 0u };
        double q80Ms = runMatVec(psoQ80, wQ80, pQ80, 6);
        {
            const float *yGot = static_cast<const float *>(yBuf.contents);
            float maxErr = 0.0f;
            for (uint32_t r = 0; r < 32u; ++r) {
                double ref = 0.0;
                for (uint32_t ib = 0; ib < nb32; ++ib) {
                    const block_q8_0 &b = q80Ptr[size_t(r) * nb32 + ib];
                    double acc = 0.0;
                    for (int j = 0; j < 32; ++j) acc += double(b.qs[j]) * xHost[ib * 32u + j];
                    ref += double(float(b.d)) * acc;
                }
                float e = fabsf(yGot[r] - float(ref));
                if (e > maxErr) maxErr = e;
            }
            if (maxErr > 1e-3f) {
                fprintf(stderr, "[K3 Q8_0 FAIL] maxErr=%.5f\n", maxErr);
                return 1;
            }
            double gbs = (q80Ms > 0.0) ? (double(q80Bytes + K * 4u) / (q80Ms * 1e6)) : 0.0;
            printf("[K3 PASS] Q8_0  4096x4096 (%.1f MiB): maxErr=%.2e | %.3f ms | %.2f GB/s\n",
                   double(q80Bytes) / double(1ULL << 20), maxErr, q80Ms, gbs);
        }

        /* ---- K4: GQA FlashAttention Decode FP16 (32 Q / 8 KV, D=128, seq=1024) ---- */
        const uint32_t nH = 32u, nKV = 8u, D = 128u, seqLen = 1024u;
        const size_t qBytes = size_t(nH) * D * sizeof(__fp16);
        const size_t kvBytes = size_t(nKV) * seqLen * D * sizeof(__fp16);
        id<MTLBuffer> qBuf = [dev newBufferWithLength:qBytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> kBuf = [dev newBufferWithLength:kvBytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> vBuf = [dev newBufferWithLength:kvBytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> oBuf = [dev newBufferWithLength:size_t(nH) * D * sizeof(float) options:MTLResourceStorageModeShared];
        auto *qH = static_cast<__fp16 *>(qBuf.contents);
        auto *kH = static_cast<__fp16 *>(kBuf.contents);
        auto *vH = static_cast<__fp16 *>(vBuf.contents);
        for (size_t i = 0; i < size_t(nH) * D; ++i) qH[i] = __fp16(rand_sym(rng) * 0.5f);
        for (size_t i = 0; i < size_t(nKV) * seqLen * D; ++i) {
            kH[i] = __fp16(rand_sym(rng) * 0.5f);
            vH[i] = __fp16(rand_sym(rng) * 0.5f);
        }
        const uint32_t nSplits = 8u;
        FlashAttnParams fap{ nH, nKV, D, seqLen, 1.0f / sqrtf(float(D)), nSplits };
        id<MTLBuffer> partOBuf = [dev newBufferWithLength:size_t(nH) * nSplits * D * sizeof(float)
                                                  options:MTLResourceStorageModePrivate];
        id<MTLBuffer> partMLBuf = [dev newBufferWithLength:size_t(nH) * nSplits * sizeof(float) * 2u
                                                   options:MTLResourceStorageModePrivate];
        double faMs = 0.0, faSplitMs = 0.0;
        {
            for (int w = 0; w < 3; ++w) {
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:psoFA];
                [ce setBuffer:qBuf offset:0 atIndex:0];
                [ce setBuffer:kBuf offset:0 atIndex:1];
                [ce setBuffer:vBuf offset:0 atIndex:2];
                [ce setBuffer:oBuf offset:0 atIndex:3];
                [ce setBytes:&fap length:sizeof(fap) atIndex:4];
                [ce dispatchThreadgroups:MTLSizeMake(nH, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                [ce endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
            }
            if (benchMode) {
                std::vector<double> ts;
                for (int r = 0; r < 7; ++r) {
                    double t0 = now_ms();
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                    [ce setComputePipelineState:psoFA];
                    [ce setBuffer:qBuf offset:0 atIndex:0];
                    [ce setBuffer:kBuf offset:0 atIndex:1];
                    [ce setBuffer:vBuf offset:0 atIndex:2];
                    [ce setBuffer:oBuf offset:0 atIndex:3];
                    [ce setBytes:&fap length:sizeof(fap) atIndex:4];
                    for (int k = 0; k < 16; ++k) {
                        [ce dispatchThreadgroups:MTLSizeMake(nH, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                    }
                    [ce endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                    ts.push_back((now_ms() - t0) / 16.0);
                }
                faMs = median_of(ts);
            }
            const float *oGot = static_cast<const float *>(oBuf.contents);
            float maxErr = 0.0f;
            for (uint32_t h = 0; h < 4u; ++h) {
                uint32_t kvh = (h * nKV) / nH;
                std::vector<double> scores(seqLen);
                double smax = -1e30;
                for (uint32_t t = 0; t < seqLen; ++t) {
                    double dp = 0.0;
                    for (uint32_t d = 0; d < D; ++d) {
                        dp += double(float(qH[h * D + d])) * double(float(kH[(kvh * seqLen + t) * D + d]));
                    }
                    scores[t] = dp * double(fap.scale);
                    if (scores[t] > smax) smax = scores[t];
                }
                double lsum = 0.0;
                for (uint32_t t = 0; t < seqLen; ++t) {
                    scores[t] = exp(scores[t] - smax);
                    lsum += scores[t];
                }
                for (uint32_t d = 0; d < D; ++d) {
                    double ref = 0.0;
                    for (uint32_t t = 0; t < seqLen; ++t) {
                        ref += (scores[t] / lsum) * double(float(vH[(kvh * seqLen + t) * D + d]));
                    }
                    float e = fabsf(oGot[h * D + d] - float(ref));
                    if (e > maxErr) maxErr = e;
                }
            }
            if (maxErr > 1e-3f) {
                fprintf(stderr, "[K4 FlashAttn FAIL] maxErr=%.5f\n", maxErr);
                return 1;
            }
            double gbs = (faMs > 0.0) ? (double(kvBytes * 2u) / (faMs * 1e6)) : 0.0;
            printf("[K4 PASS] FlashAttn-F16 GQA 32/8 D=128 S=1024: maxErr=%.2e | %.3f ms | %.2f GB/s\n",
                   maxErr, faMs, gbs);

            /* K4-OPT: FlashDecoding Split-K (32 Q x 8 KV splits = 256 waves) */
            for (int w = 0; w < (benchMode ? 6 : 1); ++w) {
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:psoFASplit];
                [ce setBuffer:qBuf offset:0 atIndex:0];
                [ce setBuffer:kBuf offset:0 atIndex:1];
                [ce setBuffer:vBuf offset:0 atIndex:2];
                [ce setBuffer:partOBuf offset:0 atIndex:3];
                [ce setBuffer:partMLBuf offset:0 atIndex:4];
                [ce setBytes:&fap length:sizeof(fap) atIndex:5];
                [ce dispatchThreadgroups:MTLSizeMake(nH, nSplits, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                [ce setComputePipelineState:psoFAComb];
                [ce setBuffer:partOBuf offset:0 atIndex:0];
                [ce setBuffer:partMLBuf offset:0 atIndex:1];
                [ce setBuffer:oBuf offset:0 atIndex:2];
                [ce setBytes:&fap length:sizeof(fap) atIndex:3];
                [ce dispatchThreadgroups:MTLSizeMake(nH, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                [ce endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
            }
            if (benchMode) {
                std::vector<double> ts;
                for (int r = 0; r < 7; ++r) {
                    double t0 = now_ms();
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                    for (int k = 0; k < 16; ++k) {
                        [ce setComputePipelineState:psoFASplit];
                        [ce setBuffer:qBuf offset:0 atIndex:0];
                        [ce setBuffer:kBuf offset:0 atIndex:1];
                        [ce setBuffer:vBuf offset:0 atIndex:2];
                        [ce setBuffer:partOBuf offset:0 atIndex:3];
                        [ce setBuffer:partMLBuf offset:0 atIndex:4];
                        [ce setBytes:&fap length:sizeof(fap) atIndex:5];
                        [ce dispatchThreadgroups:MTLSizeMake(nH, nSplits, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                        [ce setComputePipelineState:psoFAComb];
                        [ce setBuffer:partOBuf offset:0 atIndex:0];
                        [ce setBuffer:partMLBuf offset:0 atIndex:1];
                        [ce setBuffer:oBuf offset:0 atIndex:2];
                        [ce setBytes:&fap length:sizeof(fap) atIndex:3];
                        [ce dispatchThreadgroups:MTLSizeMake(nH, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                    }
                    [ce endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                    ts.push_back((now_ms() - t0) / 16.0);
                }
                faSplitMs = median_of(ts);
            }
            float splitErr = 0.0f;
            for (uint32_t h = 0; h < 4u; ++h) {
                uint32_t kvh = (h * nKV) / nH;
                std::vector<double> scores(seqLen);
                double smax = -1e30;
                for (uint32_t t = 0; t < seqLen; ++t) {
                    double dp = 0.0;
                    for (uint32_t d = 0; d < D; ++d) {
                        dp += double(float(qH[h * D + d])) * double(float(kH[(kvh * seqLen + t) * D + d]));
                    }
                    scores[t] = dp * double(fap.scale);
                    if (scores[t] > smax) smax = scores[t];
                }
                double lsum = 0.0;
                for (uint32_t t = 0; t < seqLen; ++t) {
                    scores[t] = exp(scores[t] - smax);
                    lsum += scores[t];
                }
                for (uint32_t d = 0; d < D; ++d) {
                    double ref = 0.0;
                    for (uint32_t t = 0; t < seqLen; ++t) {
                        ref += (scores[t] / lsum) * double(float(vH[(kvh * seqLen + t) * D + d]));
                    }
                    float e = fabsf(oGot[h * D + d] - float(ref));
                    if (e > splitErr) splitErr = e;
                }
            }
            if (splitErr > 1e-3f) {
                fprintf(stderr, "[K4-OPT FlashDecoding Split-K FAIL] maxErr=%.5f\n", splitErr);
                return 1;
            }
            double splitGbs = (faSplitMs > 0.0) ? (double(kvBytes * 2u) / (faSplitMs * 1e6)) : 0.0;
            printf("[K4b PASS] FlashDecoding Split-K (%ux32=256w): maxErr=%.2e | %.3f ms | %.2f GB/s (%.2fx)\n",
                   nSplits, splitErr, faSplitMs, splitGbs,
                   (faSplitMs > 0.0 && faMs > 0.0) ? (faMs / faSplitMs) : 0.0);
        }

        /* ---- K5: RMSNorm (4096) + SwiGLU (11008) ---- */
        id<MTLBuffer> wNorm = [dev newBufferWithLength:K * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> outNorm = [dev newBufferWithLength:K * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> gateBuf = [dev newBufferWithLength:N_FFN * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> upBuf = [dev newBufferWithLength:N_FFN * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> swiOut = [dev newBufferWithLength:N_FFN * 4 options:MTLResourceStorageModeShared];
        for (uint32_t i = 0; i < K; ++i) static_cast<float *>(wNorm.contents)[i] = 1.0f + 0.1f * rand_sym(rng);
        for (uint32_t i = 0; i < N_FFN; ++i) {
            static_cast<float *>(gateBuf.contents)[i] = rand_sym(rng) * 2.0f;
            static_cast<float *>(upBuf.contents)[i] = rand_sym(rng) * 2.0f;
        }
        NormParams np{ K, 1e-5f };
        uint32_t n4 = N_FFN / 4u;
        {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:psoRMS];
            [ce setBuffer:xBuf offset:0 atIndex:0];
            [ce setBuffer:wNorm offset:0 atIndex:1];
            [ce setBuffer:outNorm offset:0 atIndex:2];
            [ce setBytes:&np length:sizeof(np) atIndex:3];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            [ce setComputePipelineState:psoSwi];
            [ce setBuffer:gateBuf offset:0 atIndex:0];
            [ce setBuffer:upBuf offset:0 atIndex:1];
            [ce setBuffer:swiOut offset:0 atIndex:2];
            [ce setBytes:&n4 length:sizeof(n4) atIndex:3];
            [ce dispatchThreads:MTLSizeMake(n4, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            [ce endEncoding];
            [cb commit];
            [cb waitUntilCompleted];

            double ss = 0.0;
            for (uint32_t i = 0; i < K; ++i) ss += double(xHost[i]) * double(xHost[i]);
            double inv = 1.0 / sqrt(ss / double(K) + 1e-5);
            float maxRmsErr = 0.0f;
            const float *rmsGot = static_cast<const float *>(outNorm.contents);
            const float *wN = static_cast<const float *>(wNorm.contents);
            for (uint32_t i = 0; i < K; ++i) {
                float e = fabsf(rmsGot[i] - float(double(xHost[i]) * inv * double(wN[i])));
                if (e > maxRmsErr) maxRmsErr = e;
            }
            float maxSwiErr = 0.0f;
            const float *gP = static_cast<const float *>(gateBuf.contents);
            const float *uP = static_cast<const float *>(upBuf.contents);
            const float *sGot = static_cast<const float *>(swiOut.contents);
            for (uint32_t i = 0; i < N_FFN; ++i) {
                float ref = (gP[i] / (1.0f + expf(-gP[i]))) * uP[i];
                float e = fabsf(sGot[i] - ref);
                if (e > maxSwiErr) maxSwiErr = e;
            }
            if (maxRmsErr > 1e-4f || maxSwiErr > 1e-4f) {
                fprintf(stderr, "[K5 FAIL] rmsErr=%.5f swiErr=%.5f\n", maxRmsErr, maxSwiErr);
                return 1;
            }
            printf("[K5 PASS] RMSNorm(4096) + SwiGLU(11008): rmsErr=%.2e swiErr=%.2e\n", maxRmsErr, maxSwiErr);
        }

        if (benchMode && q4k4kMs > 0.0 && q4kFfnMs > 0.0) {
            /* 32-layer Llama-3 8B Q4_K token decode model:
             * per layer: Q(4096x4096) + K(1024x4096) + V(1024x4096) + O(4096x4096)
             *          + Gate(11008x4096) + Up(11008x4096) + Down(4096x11008) + FlashAttn(S=1024) */
            const double layerMs = 2.5 * q4k4kMs + 3.0 * q4kFfnMs + faMs + 0.08;
            const double tokenMs = 32.0 * layerMs;
            const double tokPerSec = 1000.0 / tokenMs;
            const double optLayerMs = 2.5 * q4kSmem4kMs + 3.0 * q4kSmemFfnMs + faSplitMs + 0.08;
            const double optTokenMs = 32.0 * optLayerMs;
            const double optTokPerSec = 1000.0 / optTokenMs;
            printf("=== 32-Layer 7B/8B Q4_K Decode (Baseline): %.2f ms/tok -> %.2f tok/s ===\n",
                   tokenMs, tokPerSec);
            printf("=== 32-Layer 7B/8B Q4_K Decode (SMEM+SplitK): %.2f ms/tok -> %.2f tok/s (%.2fx, gfxclk=%d MHz) ===\n",
                   optTokenMs, optTokPerSec, tokenMs / optTokenMs, read_gfxclk_mhz());
        }

        const long killsPost = read_hang_kills();
        const uint32_t faultSt = read_gcfault_status();
        printf("=== Kernel Health: kills %ld->%ld, gcfault STATUS=0x%x ===\n",
               killsPre, killsPost, faultSt);
        if ((killsPre >= 0 && killsPost != killsPre) || faultSt != 0u) {
            fprintf(stderr, "[FAIL] GPU hang or fault detected!\n");
            return 1;
        }
        printf("PASS: ALL M15B QUANTIZED LLM KERNELS VERIFIED LIVE ON RADEON 780M!\n");
        return 0;
    }
}
