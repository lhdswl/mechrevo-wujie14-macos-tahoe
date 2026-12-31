/*
 * test_m15a_metal3_gaps.mm — Live Radeon 780M verification for NinpiaMetal v58 (M15A):
 *   T1: Dynamically indexed texture/image arrays + get_num_samples() in Compute & Fragment.
 *   T2: Hardware Barycentric Coordinates ([[barycentric_coord]] & center_no_perspective).
 *   T3: Custom Sampler Border Color (Apple SPI borderColorSPI=3 + customBorderColorValue_0..3)
 *       in both Fragment and Compute shaders.
 *   T4: Dynamic Runtime MTLVisibleFunctionTable (zero-recompile mutation in Compute, Fragment,
 *       and Tier-2 Argument Buffer).
 *   T5: Hardware GPU Timestamp Counters (MTLCounterSampleBuffer, sampleTimestamps,
 *       Compute/Render/Blit pass attachments & sampleCountersInBuffer, Blit resolveCounters
 *       to Shared and Private buffers).
 */

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <objc/message.h>

#include <sys/sysctl.h>
#include <unistd.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

@interface NSObject (NinpiaM15AHelperSPI)
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
- (BOOL)supportsCustomBorderColor;
- (BOOL)isCustomBorderColorSupported;
- (BOOL)areBarycentricCoordsSupported;
- (void)setBorderColorSPI:(NSUInteger)val;
- (void)setCustomBorderColorValue_0:(uint32_t)v;
- (void)setCustomBorderColorValue_1:(uint32_t)v;
- (void)setCustomBorderColorValue_2:(uint32_t)v;
- (void)setCustomBorderColorValue_3:(uint32_t)v;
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
    id dev = [[cls alloc] initWithAcceleratorPort:svc];
    IOObjectRelease(svc);
    return (id<MTLDevice>)dev;
}

static uint32_t f32_bits(float v) {
    uint32_t u = 0u;
    memcpy(&u, &v, sizeof(u));
    return u;
}

static NSString *const kM15AShaders = @R"METAL(
#include <metal_stdlib>
using namespace metal;

/* ---- T1: Dynamically indexed texture/image arrays + get_num_samples ---- */
kernel void t1_dyn_img_array_cs(
    array<texture2d<float, access::read_write>, 4> rwImgs [[texture(0)]],
    array<texture2d<float, access::sample>, 4>     sTexs  [[texture(4)]],
    texture2d_ms<float>                            msTex  [[texture(8)]],
    device uint                                   *outNs  [[buffer(0)]],
    uint2                                          gid    [[thread_position_in_grid]])
{
    if (gid.x >= 16u || gid.y >= 16u) return;
    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);
    uint slot = (gid.x + gid.y * 3u) & 3u;
    uint srcSlot = (slot + 1u) & 3u;
    float4 cur = rwImgs[slot].read(gid);
    float2 uv = (float2(gid) + 0.5f) / 16.0f;
    float4 smp = sTexs[srcSlot].sample(s, uv);
    rwImgs[slot].write(cur + smp * 0.5f + float4(float(slot) * 0.1f, 0.0f, 0.0f, 0.0f), gid);
    if (gid.x == 0u && gid.y == 0u) {
        outNs[0] = msTex.get_num_samples();
    }
}

struct FullTriOut {
    float4 pos [[position]];
    float2 uv;
};

vertex FullTriOut vs_full_tri(uint vid [[vertex_id]]) {
    float2 p[3] = { float2(-1.0f, -1.0f), float2(3.0f, -1.0f), float2(-1.0f, 3.0f) };
    FullTriOut o;
    o.pos = float4(p[vid], 0.0f, 1.0f);
    o.uv = p[vid] * 0.5f + 0.5f;
    return o;
}

fragment float4 t1_dyn_img_array_fs(
    FullTriOut                                 in      [[stage_in]],
    array<texture2d<float, access::sample>, 4> texArr  [[texture(0)]],
    array<texture2d<float, access::write>, 2>  outImgs [[texture(4)]])
{
    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);
    uint2 px = uint2(in.pos.xy);
    uint slot = (px.x + px.y) & 3u;
    float4 c = texArr[slot].sample(s, in.uv);
    outImgs[px.x & 1u].write(float4(c.rgb, float(slot) * 0.25f), px);
    return c;
}

/* ---- T2: Hardware Barycentric Coordinates ---- */
struct BaryVertOut {
    float4 pos [[position]];
};

vertex BaryVertOut t2_bary_vs(uint vid [[vertex_id]]) {
    /* Non-uniform w (1.0, 2.0, 4.0) so perspective != linear barycentrics. */
    float4 clip[3] = {
        float4(-1.0f, -1.0f, 0.0f, 1.0f),
        float4( 2.0f, -2.0f, 0.0f, 2.0f),
        float4(-4.0f,  4.0f, 0.0f, 4.0f),
    };
    BaryVertOut o;
    o.pos = clip[vid];
    return o;
}

struct BaryFragOut {
    float4 persp   [[color(0)]];
    float4 nopersp [[color(1)]];
};

fragment BaryFragOut t2_bary_fs(
    float3 bary        [[barycentric_coord]],
    float3 baryNoPersp [[barycentric_coord, center_no_perspective]])
{
    BaryFragOut o;
    o.persp   = float4(bary, 1.0f);
    o.nopersp = float4(baryNoPersp, 1.0f);
    return o;
}

/* ---- T6: DCC RT -> Mipmapped Texture (t2t_2da) Round-Trip Regression ---- */
fragment float4 t6_dcc_grad_fs(FullTriOut in [[stage_in]])
{
    uint x = uint(in.pos.x);
    uint y = uint(in.pos.y);
    return float4(float((x * 3u + y) & 255u) / 255.0f,
                  float((x + y * 5u) & 255u) / 255.0f,
                  float(((x ^ y) * 7u) & 255u) / 255.0f,
                  1.0f);
}

/* ---- T3: Custom Sampler Border Color ---- */
fragment float4 t3_border_fs(
    FullTriOut       in   [[stage_in]],
    texture2d<float> tex  [[texture(0)]],
    sampler          smp0 [[sampler(0)]],
    sampler          smp1 [[sampler(1)]])
{
    uint px = uint(in.pos.x);
    if (px < 16u) {
        return tex.sample(smp0, float2(-0.5f, -0.5f));
    } else if (px < 32u) {
        return tex.sample(smp1, float2(1.5f, 1.5f));
    } else {
        return tex.sample(smp0, float2(0.5f, 0.5f));
    }
}

kernel void t3_border_cs(
    texture2d<float, access::sample> tex  [[texture(0)]],
    sampler                          smp0 [[sampler(0)]],
    sampler                          smp1 [[sampler(1)]],
    device float4                   *out  [[buffer(0)]],
    uint                             tid  [[thread_position_in_grid]])
{
    if (tid == 0u)      out[0] = tex.sample(smp0, float2(-0.5f, -0.5f));
    else if (tid == 1u) out[1] = tex.sample(smp1, float2(1.5f, 1.5f));
    else if (tid == 2u) out[2] = tex.sample(smp0, float2(0.5f, 0.5f));
}

/* ---- T4: Dynamic Runtime MTLVisibleFunctionTable ---- */
[[visible]] float vft_op_add(float a, float b) { return a + b; }
[[visible]] float vft_op_mul(float a, float b) { return a * b; }
[[visible]] float vft_op_sub(float a, float b) { return a - b; }

kernel void t4_vft_cs(
    visible_function_table<float(float, float)> tbl [[buffer(0)]],
    device const float2                        *inp [[buffer(1)]],
    device float                               *out [[buffer(2)]],
    uint                                        tid [[thread_position_in_grid]])
{
    if (tid >= 12u) return;
    float2 v = inp[tid];
    out[tid] = tbl[tid % 3u](v.x, v.y);
}

struct VftArgBuf {
    visible_function_table<float(float, float)> tbl [[id(0)]];
    device float                               *out [[id(1)]];
};

kernel void t4_vft_argbuf_cs(
    device const VftArgBuf &args [[buffer(0)]],
    device const float2    *inp  [[buffer(1)]],
    uint                    tid  [[thread_position_in_grid]])
{
    if (tid >= 12u) return;
    float2 v = inp[tid];
    args.out[tid] = args.tbl[tid % 3u](v.x, v.y);
}

fragment float4 t4_vft_fs(
    FullTriOut                                  in  [[stage_in]],
    visible_function_table<float(float, float)> tbl [[buffer(0)]])
{
    uint px = uint(in.pos.x);
    uint idx = px % 3u;
    float r = tbl[idx](6.0f, 2.0f);
    return float4(r * 0.05f, float(idx) * 0.25f, 0.5f, 1.0f);
}

/* ---- T5: Heavy compute workload for hardware GPU timestamp measurement ---- */
kernel void t5_heavy_cs(
    device float *buf [[buffer(0)]],
    uint          tid [[thread_position_in_grid]])
{
    float x = float(tid & 255u) * 0.01f + 1.0f;
    for (uint i = 0u; i < 256u; ++i) {
        x = fma(x, 1.0001f, 0.0003f);
        x = x - floor(x);
    }
    buf[tid] = x;
}
)METAL";

static bool near_f(float a, float b, float eps) {
    return fabsf(a - b) <= eps;
}

static bool run_t1(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    NSError *err = nil;
    id<MTLFunction> csFn = [lib newFunctionWithName:@"t1_dyn_img_array_cs"];
    id<MTLComputePipelineState> csPso = [dev newComputePipelineStateWithFunction:csFn error:&err];
    if (!csPso) {
        fprintf(stderr, "[T1 FAIL] CS PSO: %s\n", err ? err.localizedDescription.UTF8String : "nil");
        return false;
    }

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                  width:16
                                                                                 height:16
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;

    NSMutableArray<id<MTLTexture>> *rwTexs = [NSMutableArray array];
    NSMutableArray<id<MTLTexture>> *sTexs = [NSMutableArray array];
    for (uint32_t s = 0u; s < 4u; ++s) {
        id<MTLTexture> rw = [dev newTextureWithDescriptor:td];
        id<MTLTexture> st = [dev newTextureWithDescriptor:td];
        std::vector<float> rwData(16u * 16u * 4u);
        std::vector<float> stData(16u * 16u * 4u);
        for (size_t i = 0; i < 256; ++i) {
            rwData[i * 4 + 0] = 1.0f + float(s);
            rwData[i * 4 + 1] = 2.0f;
            rwData[i * 4 + 2] = 3.0f;
            rwData[i * 4 + 3] = 1.0f;
            stData[i * 4 + 0] = 0.2f * float(s + 1u);
            stData[i * 4 + 1] = 0.4f * float(s + 1u);
            stData[i * 4 + 2] = 0.6f * float(s + 1u);
            stData[i * 4 + 3] = 1.0f;
        }
        [rw replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:rwData.data() bytesPerRow:16 * 16];
        [st replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:stData.data() bytesPerRow:16 * 16];
        [rwTexs addObject:rw];
        [sTexs addObject:st];
    }

    MTLTextureDescriptor *msDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:16
                                                                                     height:16
                                                                                  mipmapped:NO];
    msDesc.textureType = MTLTextureType2DMultisample;
    msDesc.sampleCount = 4;
    msDesc.storageMode = MTLStorageModePrivate;
    msDesc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> msTex = [dev newTextureWithDescriptor:msDesc];
    id<MTLBuffer> nsBuf = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
    memset(nsBuf.contents, 0, 64);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:csPso];
    for (NSUInteger s = 0; s < 4; ++s) {
        [ce setTexture:rwTexs[s] atIndex:s];
        [ce setTexture:sTexs[s] atIndex:4 + s];
    }
    [ce setTexture:msTex atIndex:8];
    [ce setBuffer:nsBuf offset:0 atIndex:0];
    [ce dispatchThreads:MTLSizeMake(16, 16, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [ce endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "[T1 FAIL] CS CB error: %s\n",
                cb.error ? cb.error.localizedDescription.UTF8String : "unknown");
        return false;
    }

    uint32_t gotSamples = static_cast<uint32_t *>(nsBuf.contents)[0];
    if (gotSamples != 4u) {
        fprintf(stderr, "[T1 FAIL] msTex.get_num_samples() got %u expected 4\n", gotSamples);
        return false;
    }
    for (uint32_t s = 0u; s < 4u; ++s) {
        std::vector<float> got(16u * 16u * 4u);
        [rwTexs[s] getBytes:got.data() bytesPerRow:16 * 16 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0];
        for (uint32_t y = 0; y < 16; ++y) {
            for (uint32_t x = 0; x < 16; ++x) {
                uint32_t slot = (x + y * 3u) & 3u;
                float expR = 1.0f + float(s);
                float expG = 2.0f;
                float expB = 3.0f;
                if (slot == s) {
                    uint32_t srcSlot = (slot + 1u) & 3u;
                    expR += 0.5f * (0.2f * float(srcSlot + 1u)) + float(slot) * 0.1f;
                    expG += 0.5f * (0.4f * float(srcSlot + 1u));
                    expB += 0.5f * (0.6f * float(srcSlot + 1u));
                }
                size_t idx = (y * 16u + x) * 4u;
                if (!near_f(got[idx + 0], expR, 1e-3f) ||
                    !near_f(got[idx + 1], expG, 1e-3f) ||
                    !near_f(got[idx + 2], expB, 1e-3f)) {
                    fprintf(stderr, "[T1 FAIL] CS tex[%u] (%u,%u) got=(%.3f,%.3f,%.3f) exp=(%.3f,%.3f,%.3f)\n",
                            s, x, y, got[idx], got[idx + 1], got[idx + 2], expR, expG, expB);
                    return false;
                }
            }
        }
    }

    /* Fragment dynamically indexed texture array + storage image array */
    MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_full_tri"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"t1_dyn_img_array_fs"];
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!rpso) {
        fprintf(stderr, "[T1 FAIL] FS PSO: %s\n", err ? err.localizedDescription.UTF8String : "nil");
        return false;
    }

    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
    id<MTLTexture> out0 = [dev newTextureWithDescriptor:td];
    id<MTLTexture> out1 = [dev newTextureWithDescriptor:td];
    std::vector<float> zeros(16u * 16u * 4u, 0.0f);
    [out0 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:zeros.data() bytesPerRow:16 * 16];
    [out1 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:zeros.data() bytesPerRow:16 * 16];

    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = rt;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:pass];
    [re setRenderPipelineState:rpso];
    for (NSUInteger s = 0; s < 4; ++s) [re setFragmentTexture:sTexs[s] atIndex:s];
    [re setFragmentTexture:out0 atIndex:4];
    [re setFragmentTexture:out1 atIndex:5];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "[T1 FAIL] FS CB error: %s\n",
                cb.error ? cb.error.localizedDescription.UTF8String : "unknown");
        return false;
    }

    std::vector<float> rtData(16u * 16u * 4u), o0Data(16u * 16u * 4u), o1Data(16u * 16u * 4u);
    [rt getBytes:rtData.data() bytesPerRow:16 * 16 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0];
    [out0 getBytes:o0Data.data() bytesPerRow:16 * 16 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0];
    [out1 getBytes:o1Data.data() bytesPerRow:16 * 16 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0];
    for (uint32_t y = 0; y < 16; ++y) {
        for (uint32_t x = 0; x < 16; ++x) {
            uint32_t slot = (x + y) & 3u;
            float expR = 0.2f * float(slot + 1u);
            size_t idx = (y * 16u + x) * 4u;
            const auto &o = (x & 1u) ? o1Data : o0Data;
            if (!near_f(rtData[idx], expR, 1e-3f) ||
                !near_f(o[idx], expR, 1e-3f) ||
                !near_f(o[idx + 3], float(slot) * 0.25f, 1e-3f)) {
                fprintf(stderr, "[T1 FAIL] FS (%u,%u) rtR=%.3f imgR=%.3f imgA=%.3f expR=%.3f\n",
                        x, y, rtData[idx], o[idx], o[idx + 3], expR);
                return false;
            }
        }
    }
    printf("[T1 PASS] Dynamic texture/image arrays (CS + FS) & get_num_samples()=4 verified!\n");
    return true;
}

static bool run_t2(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    id devSpi = (id)dev;
    if (!dev.supportsShaderBarycentricCoordinates || ![devSpi areBarycentricCoordsSupported]) {
        fprintf(stderr, "[T2 FAIL] device capability flags false\n");
        return false;
    }
    NSError *err = nil;
    MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
    rpd.vertexFunction = [lib newFunctionWithName:@"t2_bary_vs"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"t2_bary_fs"];
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    rpd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA32Float;
    id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!rpso) {
        fprintf(stderr, "[T2 FAIL] PSO: %s\n", err ? err.localizedDescription.UTF8String : "nil");
        return false;
    }

    const uint32_t W = 64u, H = 64u;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                  width:W
                                                                                 height:H
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> rtPersp = [dev newTextureWithDescriptor:td];
    id<MTLTexture> rtLinear = [dev newTextureWithDescriptor:td];

    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    for (int i = 0; i < 2; ++i) {
        pass.colorAttachments[i].texture = (i == 0) ? rtPersp : rtLinear;
        pass.colorAttachments[i].loadAction = MTLLoadActionClear;
        pass.colorAttachments[i].storeAction = MTLStoreActionStore;
        pass.colorAttachments[i].clearColor = MTLClearColorMake(0, 0, 0, 0);
    }

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:pass];
    [re setRenderPipelineState:rpso];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "[T2 FAIL] CB error: %s\n",
                cb.error ? cb.error.localizedDescription.UTF8String : "unknown");
        return false;
    }

    std::vector<float> pData(W * H * 4u), lData(W * H * 4u);
    [rtPersp getBytes:pData.data() bytesPerRow:W * 16 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
    [rtLinear getBytes:lData.data() bytesPerRow:W * 16 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];

    uint32_t covered = 0u;
    float maxDiffPerspLinear = 0.0f;
    float maxAnalyticErr = 0.0f;
    float maxV0 = 0.0f, maxV1 = 0.0f, maxV2 = 0.0f;
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            size_t i = (y * W + x) * 4u;
            if (pData[i + 3] < 0.5f) continue;
            covered++;
            float p0 = pData[i + 0], p1 = pData[i + 1], p2 = pData[i + 2];
            float l0 = lData[i + 0], l1 = lData[i + 1], l2 = lData[i + 2];
            if (!near_f(p0 + p1 + p2, 1.0f, 5e-3f) || !near_f(l0 + l1 + l2, 1.0f, 5e-3f)) {
                fprintf(stderr, "[T2 FAIL] sum!=1 at (%u,%u): p=(%.4f,%.4f,%.4f) l=(%.4f,%.4f,%.4f)\n",
                        x, y, p0, p1, p2, l0, l1, l2);
                return false;
            }
            if (p0 > maxV0) maxV0 = p0;
            if (p1 > maxV1) maxV1 = p1;
            if (p2 > maxV2) maxV2 = p2;
            float diff = fabsf(p0 - l0);
            if (diff > maxDiffPerspLinear) maxDiffPerspLinear = diff;

            /* Analytic relation between linear (l0,l1,l2) and perspective (p0,p1,p2) with w=(1,2,4):
             * p_k = (l_k / w_k) / sum(l_j / w_j). */
            float denom = l0 / 1.0f + l1 / 2.0f + l2 / 4.0f;
            if (denom > 1e-5f) {
                float ep0 = (l0 / 1.0f) / denom;
                float ep1 = (l1 / 2.0f) / denom;
                float ep2 = (l2 / 4.0f) / denom;
                float e = fmaxf(fabsf(p0 - ep0), fmaxf(fabsf(p1 - ep1), fabsf(p2 - ep2)));
                if (e > maxAnalyticErr) maxAnalyticErr = e;
            }
        }
    }
    if (covered < 1500u || maxV0 < 0.90f || maxV1 < 0.90f || maxV2 < 0.90f ||
        maxDiffPerspLinear < 0.15f || maxAnalyticErr > 0.01f) {
        fprintf(stderr, "[T2 FAIL] covered=%u maxV=(%.3f,%.3f,%.3f) maxDiffPL=%.4f maxAnalyticErr=%.4f\n",
                covered, maxV0, maxV1, maxV2, maxDiffPerspLinear, maxAnalyticErr);
        return false;
    }
    printf("[T2 PASS] Hardware [[barycentric_coord]] + center_no_perspective verified "
           "(covered=%u, maxV=(%.3f,%.3f,%.3f), |persp-linear|=%.3f, analyticErr=%.5f)!\n",
           covered, maxV0, maxV1, maxV2, maxDiffPerspLinear, maxAnalyticErr);
    return true;
}

static id<MTLSamplerState> make_custom_border_sampler(id<MTLDevice> dev,
                                                      float r, float g, float b, float a) {
    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
    sd.sAddressMode = MTLSamplerAddressModeClampToBorderColor;
    sd.tAddressMode = MTLSamplerAddressModeClampToBorderColor;
    sd.rAddressMode = MTLSamplerAddressModeClampToBorderColor;
    sd.minFilter = MTLSamplerMinMagFilterNearest;
    sd.magFilter = MTLSamplerMinMagFilterNearest;
    sd.normalizedCoordinates = YES;
    [sd setBorderColorSPI:3u];
    [sd setCustomBorderColorValue_0:f32_bits(r)];
    [sd setCustomBorderColorValue_1:f32_bits(g)];
    [sd setCustomBorderColorValue_2:f32_bits(b)];
    [sd setCustomBorderColorValue_3:f32_bits(a)];
    return [dev newSamplerStateWithDescriptor:sd];
}

static bool run_t3(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    id devSpi = (id)dev;
    if (![devSpi supportsCustomBorderColor] || ![devSpi isCustomBorderColorSupported]) {
        fprintf(stderr, "[T3 FAIL] custom border color capability flags false\n");
        return false;
    }
    id<MTLSamplerState> smp0 = make_custom_border_sampler(dev, 0.25f, 0.50f, 0.75f, 1.00f);
    id<MTLSamplerState> smp1 = make_custom_border_sampler(dev, 0.90f, 0.10f, 0.30f, 0.80f);
    if (!smp0 || !smp1) {
        fprintf(stderr, "[T3 FAIL] failed creating custom border samplers\n");
        return false;
    }

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                  width:4
                                                                                 height:4
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
    std::vector<float> fill(4u * 4u * 4u);
    for (size_t i = 0; i < 16; ++i) {
        fill[i * 4 + 0] = 0.0f;
        fill[i * 4 + 1] = 1.0f;
        fill[i * 4 + 2] = 0.0f;
        fill[i * 4 + 3] = 1.0f;
    }
    [tex replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:fill.data() bytesPerRow:4 * 16];

    /* Test in Fragment Shader (TA_BC_BASE_ADDR) */
    NSError *err = nil;
    MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_full_tri"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"t3_border_fs"];
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!rpso) {
        fprintf(stderr, "[T3 FAIL] FS PSO: %s\n", err ? err.localizedDescription.UTF8String : "nil");
        return false;
    }
    MTLTextureDescriptor *rtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                   width:48
                                                                                  height:16
                                                                               mipmapped:NO];
    rtd.storageMode = MTLStorageModeShared;
    rtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:rtd];

    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = rt;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;

    /* Also test in Compute Shader (TA_CS_BC_BASE_ADDR) */
    id<MTLComputePipelineState> cpso =
        [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"t3_border_cs"] error:&err];
    if (!cpso) {
        fprintf(stderr, "[T3 FAIL] CS PSO: %s\n", err ? err.localizedDescription.UTF8String : "nil");
        return false;
    }
    id<MTLBuffer> csOut = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
    memset(csOut.contents, 0, 64);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:pass];
    [re setRenderPipelineState:rpso];
    [re setFragmentTexture:tex atIndex:0];
    [re setFragmentSamplerState:smp0 atIndex:0];
    [re setFragmentSamplerState:smp1 atIndex:1];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];

    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:cpso];
    [ce setTexture:tex atIndex:0];
    [ce setSamplerState:smp0 atIndex:0];
    [ce setSamplerState:smp1 atIndex:1];
    [ce setBuffer:csOut offset:0 atIndex:0];
    [ce dispatchThreads:MTLSizeMake(3, 1, 1) threadsPerThreadgroup:MTLSizeMake(3, 1, 1)];
    [ce endEncoding];

    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "[T3 FAIL] CB error: %s\n",
                cb.error ? cb.error.localizedDescription.UTF8String : "unknown");
        return false;
    }

    std::vector<float> rtData(48u * 16u * 4u);
    [rt getBytes:rtData.data() bytesPerRow:48 * 16 fromRegion:MTLRegionMake2D(0, 0, 48, 16) mipmapLevel:0];
    auto checkRGBA = [](const char *tag, const float *got, float r, float g, float b, float a) -> bool {
        if (!near_f(got[0], r, 2e-3f) || !near_f(got[1], g, 2e-3f) ||
            !near_f(got[2], b, 2e-3f) || !near_f(got[3], a, 2e-3f)) {
            fprintf(stderr, "[T3 FAIL] %s got=(%.3f,%.3f,%.3f,%.3f) exp=(%.3f,%.3f,%.3f,%.3f)\n",
                    tag, got[0], got[1], got[2], got[3], r, g, b, a);
            return false;
        }
        return true;
    };
    const float *fs0 = &rtData[(8u * 48u + 4u) * 4u];
    const float *fs1 = &rtData[(8u * 48u + 24u) * 4u];
    const float *fsIn = &rtData[(8u * 48u + 40u) * 4u];
    const float *csP = static_cast<const float *>(csOut.contents);
    if (!checkRGBA("FS border0", fs0, 0.25f, 0.50f, 0.75f, 1.00f) ||
        !checkRGBA("FS border1", fs1, 0.90f, 0.10f, 0.30f, 0.80f) ||
        !checkRGBA("FS inside",  fsIn, 0.00f, 1.00f, 0.00f, 1.00f) ||
        !checkRGBA("CS border0", csP + 0, 0.25f, 0.50f, 0.75f, 1.00f) ||
        !checkRGBA("CS border1", csP + 4, 0.90f, 0.10f, 0.30f, 0.80f) ||
        !checkRGBA("CS inside",  csP + 8, 0.00f, 1.00f, 0.00f, 1.00f)) {
        return false;
    }
    printf("[T3 PASS] Custom Sampler Border Color verified in Fragment (TA_BC_BASE_ADDR) & Compute (TA_CS_BC_BASE_ADDR)!\n");
    return true;
}

static bool run_t4(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    if (!dev.supportsFunctionPointers || !dev.supportsFunctionPointersFromRender) {
        fprintf(stderr, "[T4 FAIL] supportsFunctionPointers flags false\n");
        return false;
    }
    NSError *err = nil;
    id<MTLFunction> fAdd = [lib newFunctionWithName:@"vft_op_add"];
    id<MTLFunction> fMul = [lib newFunctionWithName:@"vft_op_mul"];
    id<MTLFunction> fSub = [lib newFunctionWithName:@"vft_op_sub"];
    MTLLinkedFunctions *lf = [MTLLinkedFunctions linkedFunctions];
    lf.functions = @[fAdd, fMul, fSub];

    MTLComputePipelineDescriptor *cpd = [[MTLComputePipelineDescriptor alloc] init];
    cpd.computeFunction = [lib newFunctionWithName:@"t4_vft_cs"];
    cpd.linkedFunctions = lf;
    id<MTLComputePipelineState> cpso =
        [dev newComputePipelineStateWithDescriptor:cpd options:MTLPipelineOptionNone reflection:nil error:&err];
    if (!cpso) {
        fprintf(stderr, "[T4 FAIL] CS VFT PSO: %s\n", err ? err.localizedDescription.UTF8String : "nil");
        return false;
    }

    MTLComputePipelineDescriptor *abCpd = [[MTLComputePipelineDescriptor alloc] init];
    abCpd.computeFunction = [lib newFunctionWithName:@"t4_vft_argbuf_cs"];
    abCpd.linkedFunctions = lf;
    id<MTLComputePipelineState> abPso =
        [dev newComputePipelineStateWithDescriptor:abCpd options:MTLPipelineOptionNone reflection:nil error:&err];
    if (!abPso) {
        fprintf(stderr, "[T4 FAIL] ArgBuf VFT PSO: %s\n", err ? err.localizedDescription.UTF8String : "nil");
        return false;
    }

    MTLVisibleFunctionTableDescriptor *vftd = [MTLVisibleFunctionTableDescriptor visibleFunctionTableDescriptor];
    vftd.functionCount = 3;
    id<MTLVisibleFunctionTable> vft = [cpso newVisibleFunctionTableWithDescriptor:vftd];
    id<MTLFunctionHandle> hAdd = [cpso functionHandleWithFunction:fAdd];
    id<MTLFunctionHandle> hMul = [cpso functionHandleWithFunction:fMul];
    id<MTLFunctionHandle> hSub = [cpso functionHandleWithFunction:fSub];
    if (!vft || !hAdd || !hMul || !hSub) {
        fprintf(stderr, "[T4 FAIL] VFT or functionHandle creation failed\n");
        return false;
    }

    id<MTLBuffer> inBuf = [dev newBufferWithLength:12 * 8 options:MTLResourceStorageModeShared];
    id<MTLBuffer> outBuf = [dev newBufferWithLength:12 * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> abOutBuf = [dev newBufferWithLength:12 * 4 options:MTLResourceStorageModeShared];
    float *inF = static_cast<float *>(inBuf.contents);
    for (uint32_t i = 0; i < 12; ++i) {
        inF[i * 2 + 0] = 10.0f + float(i);
        inF[i * 2 + 1] = 2.0f + float(i % 4u);
    }

    id<MTLArgumentEncoder> argEnc = [abCpd.computeFunction newArgumentEncoderWithBufferIndex:0];
    id<MTLBuffer> argBuf = [dev newBufferWithLength:std::max<NSUInteger>(argEnc.encodedLength, 64u)
                                            options:MTLResourceStorageModeShared];
    [argEnc setArgumentBuffer:argBuf offset:0];
    [argEnc setVisibleFunctionTable:vft atIndex:0];
    [argEnc setBuffer:abOutBuf offset:0 atIndex:1];

    /* Pass 1: [add, mul, sub] */
    [vft setFunction:hAdd atIndex:0];
    [vft setFunction:hMul atIndex:1];
    [vft setFunction:hSub atIndex:2];

    auto runComputeCheck = [&](int passIdx, int m0, int m1, int m2) -> bool {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso];
        [ce setVisibleFunctionTable:vft atBufferIndex:0];
        [ce setBuffer:inBuf offset:0 atIndex:1];
        [ce setBuffer:outBuf offset:0 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(12, 1, 1) threadsPerThreadgroup:MTLSizeMake(12, 1, 1)];
        [ce setComputePipelineState:abPso];
        [ce setBuffer:argBuf offset:0 atIndex:0];
        [ce setBuffer:inBuf offset:0 atIndex:1];
        [ce useResource:vft usage:MTLResourceUsageRead];
        [ce useResource:abOutBuf usage:MTLResourceUsageWrite];
        [ce dispatchThreads:MTLSizeMake(12, 1, 1) threadsPerThreadgroup:MTLSizeMake(12, 1, 1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "[T4 FAIL] CS pass %d error: %s\n", passIdx,
                    cb.error ? cb.error.localizedDescription.UTF8String : "unknown");
            return false;
        }
        const int modes[3] = { m0, m1, m2 };
        const float *got1 = static_cast<const float *>(outBuf.contents);
        const float *got2 = static_cast<const float *>(abOutBuf.contents);
        for (uint32_t i = 0; i < 12; ++i) {
            float a = inF[i * 2 + 0], b = inF[i * 2 + 1];
            int md = modes[i % 3u];
            float exp = (md == 0) ? (a + b) : (md == 1 ? (a * b) : (a - b));
            if (!near_f(got1[i], exp, 1e-4f) || !near_f(got2[i], exp, 1e-4f)) {
                fprintf(stderr, "[T4 FAIL] CS pass %d i=%u direct=%.3f argbuf=%.3f exp=%.3f\n",
                        passIdx, i, got1[i], got2[i], exp);
                return false;
            }
        }
        return true;
    };
    if (!runComputeCheck(1, 0, 1, 2)) return false;

    /* Pass 2: mutate VFT IN PLACE to [sub, add, mul] WITHOUT recompiling PSO! */
    [vft setFunction:hSub atIndex:0];
    [vft setFunction:hAdd atIndex:1];
    [vft setFunction:hMul atIndex:2];
    if (!runComputeCheck(2, 2, 0, 1)) return false;

    /* Fragment stage dynamic VFT (with runtime mutation without recompiling PSO!) */
    MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_full_tri"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"t4_vft_fs"];
    rpd.fragmentLinkedFunctions = lf;
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!rpso) {
        fprintf(stderr, "[T4 FAIL] FS VFT PSO: %s\n", err ? err.localizedDescription.UTF8String : "nil");
        return false;
    }
    id<MTLVisibleFunctionTable> rvft = [rpso newVisibleFunctionTableWithDescriptor:vftd stage:MTLRenderStageFragment];
    id<MTLFunctionHandle> rhAdd = [rpso functionHandleWithFunction:fAdd stage:MTLRenderStageFragment];
    id<MTLFunctionHandle> rhMul = [rpso functionHandleWithFunction:fMul stage:MTLRenderStageFragment];
    id<MTLFunctionHandle> rhSub = [rpso functionHandleWithFunction:fSub stage:MTLRenderStageFragment];

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                  width:12
                                                                                 height:4
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = rt;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;

    auto runFragCheck = [&](int passIdx, float e0, float e1, float e2) -> bool {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:pass];
        [re setRenderPipelineState:rpso];
        [re setFragmentVisibleFunctionTable:rvft atBufferIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "[T4 FAIL] FS pass %d error\n", passIdx);
            return false;
        }
        std::vector<float> px(12u * 4u * 4u);
        [rt getBytes:px.data() bytesPerRow:12 * 16 fromRegion:MTLRegionMake2D(0, 0, 12, 4) mipmapLevel:0];
        const float exps[3] = { e0 * 0.05f, e1 * 0.05f, e2 * 0.05f };
        for (uint32_t x = 0; x < 12; ++x) {
            float got = px[(2u * 12u + x) * 4u];
            if (!near_f(got, exps[x % 3u], 1e-3f)) {
                fprintf(stderr, "[T4 FAIL] FS pass %d x=%u got=%.4f exp=%.4f\n", passIdx, x, got, exps[x % 3u]);
                return false;
            }
        }
        return true;
    };
    [rvft setFunction:rhAdd atIndex:0];
    [rvft setFunction:rhMul atIndex:1];
    [rvft setFunction:rhSub atIndex:2];
    if (!runFragCheck(1, 8.0f, 12.0f, 4.0f)) return false;

    [rvft setFunction:rhMul atIndex:0];
    [rvft setFunction:rhSub atIndex:1];
    [rvft setFunction:rhAdd atIndex:2];
    if (!runFragCheck(2, 12.0f, 4.0f, 8.0f)) return false;

    printf("[T4 PASS] Dynamic MTLVisibleFunctionTable zero-recompile dispatch verified (CS + Tier-2 ArgBuf + FS)!\n");
    return true;
}

static bool run_t5(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    NSArray<id<MTLCounterSet>> *sets = dev.counterSets;
    id<MTLCounterSet> tsSet = nil;
    for (id<MTLCounterSet> s in sets) {
        if ([s.name isEqualToString:MTLCommonCounterSetTimestamp]) {
            tsSet = s;
            break;
        }
    }
    if (!tsSet ||
        ![dev supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary] ||
        ![dev supportsCounterSampling:MTLCounterSamplingPointAtDrawBoundary] ||
        ![dev supportsCounterSampling:MTLCounterSamplingPointAtDispatchBoundary] ||
        ![dev supportsCounterSampling:MTLCounterSamplingPointAtBlitBoundary]) {
        fprintf(stderr, "[T5 FAIL] counterSets or supportsCounterSampling missing\n");
        return false;
    }

    /* Regression guard (v59): invoke blit resolveCounters BEFORE sampleTimestamps: on a cold
     * device (matching Chromium Dawn startup) so _gpuSubmitLock can never self-deadlock. */
    {
        NSError *coldErr = nil;
        MTLCounterSampleBufferDescriptor *coldDesc = [[MTLCounterSampleBufferDescriptor alloc] init];
        coldDesc.counterSet = tsSet;
        coldDesc.sampleCount = 4;
        coldDesc.storageMode = MTLStorageModeShared;
        id<MTLCounterSampleBuffer> coldCsb = [dev newCounterSampleBufferWithDescriptor:coldDesc error:&coldErr];
        id<MTLBuffer> coldDst = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        if (!coldCsb || !coldDst) {
            fprintf(stderr, "[T5 FAIL] cold resolveCounters setup failed\n");
            return false;
        }
        id<MTLCommandBuffer> coldCb = [q commandBuffer];
        id<MTLBlitCommandEncoder> coldBl = [coldCb blitCommandEncoder];
        [coldBl sampleCountersInBuffer:coldCsb atSampleIndex:0 withBarrier:NO];
        [coldBl sampleCountersInBuffer:coldCsb atSampleIndex:1 withBarrier:YES];
        [coldBl resolveCounters:coldCsb inRange:NSMakeRange(0, 2) destinationBuffer:coldDst destinationOffset:0];
        [coldBl endEncoding];
        [coldCb commit];
        [coldCb waitUntilCompleted];
        const uint64_t *coldTs = static_cast<const uint64_t *>(coldDst.contents);
        if (coldCb.status != MTLCommandBufferStatusCompleted ||
            coldTs[0] == 0ull || coldTs[0] == MTLCounterErrorValue ||
            coldTs[1] == MTLCounterErrorValue || coldTs[1] < coldTs[0]) {
            fprintf(stderr, "[T5 FAIL] cold resolveCounters before sampleTimestamps failed (status=%lu ts0=%llu ts1=%llu)\n",
                    (unsigned long)coldCb.status,
                    (unsigned long long)coldTs[0], (unsigned long long)coldTs[1]);
            return false;
        }
    }

    MTLTimestamp cpu0 = 0, gpu0 = 0, cpu1 = 0, gpu1 = 0;
    [dev sampleTimestamps:&cpu0 gpuTimestamp:&gpu0];
    usleep(5000u);
    [dev sampleTimestamps:&cpu1 gpuTimestamp:&gpu1];
    if (gpu1 <= gpu0 || cpu1 <= cpu0) {
        fprintf(stderr, "[T5 FAIL] sampleTimestamps not monotonic: cpu=(%llu->%llu) gpu=(%llu->%llu)\n",
                (unsigned long long)cpu0, (unsigned long long)cpu1,
                (unsigned long long)gpu0, (unsigned long long)gpu1);
        return false;
    }
    double ratio = double(gpu1 - gpu0) / double(cpu1 - cpu0);
    if (ratio < 0.5 || ratio > 2.0) {
        fprintf(stderr, "[T5 FAIL] sampleTimestamps calibration ratio=%.3f out of [0.5, 2.0]\n", ratio);
        return false;
    }

    NSError *err = nil;
    MTLCounterSampleBufferDescriptor *csbd = [[MTLCounterSampleBufferDescriptor alloc] init];
    csbd.counterSet = tsSet;
    csbd.sampleCount = 16;
    csbd.storageMode = MTLStorageModeShared;
    csbd.label = @"M15A_Timestamps";
    id<MTLCounterSampleBuffer> csb = [dev newCounterSampleBufferWithDescriptor:csbd error:&err];
    if (!csb) {
        fprintf(stderr, "[T5 FAIL] newCounterSampleBuffer: %s\n", err ? err.localizedDescription.UTF8String : "nil");
        return false;
    }

    id<MTLComputePipelineState> heavyPso =
        [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"t5_heavy_cs"] error:&err];
    MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_full_tri"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"t3_border_fs"];
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!heavyPso || !rpso) {
        fprintf(stderr, "[T5 FAIL] PSO creation failed\n");
        return false;
    }

    id<MTLBuffer> workBuf = [dev newBufferWithLength:65536 * 4 options:MTLResourceStorageModePrivate];
    id<MTLBuffer> fillBuf = [dev newBufferWithLength:4 * 1024 * 1024 options:MTLResourceStorageModePrivate];
    id<MTLBuffer> resShared = [dev newBufferWithLength:16 * sizeof(MTLCounterResultTimestamp) options:MTLResourceStorageModeShared];
    id<MTLBuffer> resPriv = [dev newBufferWithLength:16 * sizeof(MTLCounterResultTimestamp) options:MTLResourceStorageModePrivate];
    id<MTLBuffer> resPrivReadback = [dev newBufferWithLength:16 * sizeof(MTLCounterResultTimestamp) options:MTLResourceStorageModeShared];

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                  width:64
                                                                                 height:64
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
    id<MTLSamplerState> smp = make_custom_border_sampler(dev, 0.1f, 0.2f, 0.3f, 1.0f);

    id<MTLCommandBuffer> cb = [q commandBuffer];

    /* Compute pass with pass attachments (0, 3) + explicit (1, 2) */
    MTLComputePassDescriptor *cpd = [MTLComputePassDescriptor computePassDescriptor];
    cpd.sampleBufferAttachments[0].sampleBuffer = csb;
    cpd.sampleBufferAttachments[0].startOfEncoderSampleIndex = 0;
    cpd.sampleBufferAttachments[0].endOfEncoderSampleIndex = 3;
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoderWithDescriptor:cpd];
    [ce sampleCountersInBuffer:csb atSampleIndex:1 withBarrier:NO];
    [ce setComputePipelineState:heavyPso];
    [ce setBuffer:workBuf offset:0 atIndex:0];
    [ce dispatchThreads:MTLSizeMake(65536, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
    [ce sampleCountersInBuffer:csb atSampleIndex:2 withBarrier:YES];
    [ce endEncoding];

    /* Render pass with pass attachments (4, 7) + explicit (5, 6) */
    MTLRenderPassDescriptor *rpass = [MTLRenderPassDescriptor renderPassDescriptor];
    rpass.colorAttachments[0].texture = rt;
    rpass.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpass.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpass.sampleBufferAttachments[0].sampleBuffer = csb;
    rpass.sampleBufferAttachments[0].startOfVertexSampleIndex = 4;
    rpass.sampleBufferAttachments[0].endOfFragmentSampleIndex = 7;
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpass];
    [re sampleCountersInBuffer:csb atSampleIndex:5 withBarrier:NO];
    [re setRenderPipelineState:rpso];
    [re setFragmentTexture:rt atIndex:0];
    [re setFragmentSamplerState:smp atIndex:0];
    [re setFragmentSamplerState:smp atIndex:1];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re sampleCountersInBuffer:csb atSampleIndex:6 withBarrier:YES];
    [re endEncoding];

    /* Blit pass with pass attachments (8, 11) + explicit (9, 10) + resolveCounters (Shared & Private) */
    MTLBlitPassDescriptor *bpd = [MTLBlitPassDescriptor blitPassDescriptor];
    bpd.sampleBufferAttachments[0].sampleBuffer = csb;
    bpd.sampleBufferAttachments[0].startOfEncoderSampleIndex = 8;
    bpd.sampleBufferAttachments[0].endOfEncoderSampleIndex = 11;
    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoderWithDescriptor:bpd];
    [be sampleCountersInBuffer:csb atSampleIndex:9 withBarrier:NO];
    [be fillBuffer:fillBuf range:NSMakeRange(0, 4 * 1024 * 1024) value:0x5A];
    [be sampleCountersInBuffer:csb atSampleIndex:10 withBarrier:YES];
    [be endEncoding];

    id<MTLBlitCommandEncoder> resBe = [cb blitCommandEncoder];
    [resBe resolveCounters:csb inRange:NSMakeRange(0, 16) destinationBuffer:resShared destinationOffset:0];
    [resBe resolveCounters:csb inRange:NSMakeRange(0, 16) destinationBuffer:resPriv destinationOffset:0];
    [resBe copyFromBuffer:resPriv sourceOffset:0 toBuffer:resPrivReadback destinationOffset:0
                     size:16 * sizeof(MTLCounterResultTimestamp)];
    [resBe endEncoding];

    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "[T5 FAIL] CB error: %s\n",
                cb.error ? cb.error.localizedDescription.UTF8String : "unknown");
        return false;
    }

    NSData *cpuResolved = [csb resolveCounterRange:NSMakeRange(0, 16)];
    if (!cpuResolved || cpuResolved.length != 16 * sizeof(MTLCounterResultTimestamp)) {
        fprintf(stderr, "[T5 FAIL] resolveCounterRange returned invalid length\n");
        return false;
    }
    if (memcmp(cpuResolved.bytes, resShared.contents, cpuResolved.length) != 0 ||
        memcmp(cpuResolved.bytes, resPrivReadback.contents, cpuResolved.length) != 0) {
        fprintf(stderr, "[T5 FAIL] CPU resolveCounterRange != Blit resolveCounters (Shared/Private)\n");
        return false;
    }

    const MTLCounterResultTimestamp *t =
        static_cast<const MTLCounterResultTimestamp *>(cpuResolved.bytes);
    for (int i = 0; i < 12; ++i) {
        if (t[i].timestamp == 0ull || t[i].timestamp == MTLCounterErrorValue) {
            fprintf(stderr, "[T5 FAIL] sampled slot %d invalid (%llu)\n",
                    i, (unsigned long long)t[i].timestamp);
            return false;
        }
    }
    for (int i = 12; i < 16; ++i) {
        if (t[i].timestamp != MTLCounterErrorValue) {
            fprintf(stderr, "[T5 FAIL] unsampled slot %d clobbered (%llu)\n",
                    i, (unsigned long long)t[i].timestamp);
            return false;
        }
    }
    if (!(t[0].timestamp <= t[1].timestamp && t[1].timestamp < t[2].timestamp && t[2].timestamp <= t[3].timestamp) ||
        !(t[4].timestamp <= t[5].timestamp && t[5].timestamp < t[6].timestamp && t[6].timestamp <= t[7].timestamp) ||
        !(t[8].timestamp <= t[9].timestamp && t[9].timestamp < t[10].timestamp && t[10].timestamp <= t[11].timestamp)) {
        fprintf(stderr, "[T5 FAIL] non-monotonic timestamps:\n"
                        "  CS:   %llu <= %llu < %llu <= %llu\n"
                        "  GFX:  %llu <= %llu < %llu <= %llu\n"
                        "  BLIT: %llu <= %llu < %llu <= %llu\n",
                (unsigned long long)t[0].timestamp, (unsigned long long)t[1].timestamp,
                (unsigned long long)t[2].timestamp, (unsigned long long)t[3].timestamp,
                (unsigned long long)t[4].timestamp, (unsigned long long)t[5].timestamp,
                (unsigned long long)t[6].timestamp, (unsigned long long)t[7].timestamp,
                (unsigned long long)t[8].timestamp, (unsigned long long)t[9].timestamp,
                (unsigned long long)t[10].timestamp, (unsigned long long)t[11].timestamp);
        return false;
    }
    const double csUs = double(t[2].timestamp - t[1].timestamp) / 1000.0;
    const double gfxUs = double(t[6].timestamp - t[5].timestamp) / 1000.0;
    const double blitUs = double(t[10].timestamp - t[9].timestamp) / 1000.0;
    if (csUs < 5.0 || csUs > 5e6) {
        fprintf(stderr, "[T5 FAIL] implausible heavy compute GPU duration %.2f us\n", csUs);
        return false;
    }
    printf("[T5 PASS] Hardware GPU Timestamps verified (calRatio=%.3f, CS=%.1f us, GFX=%.1f us, 4MB Blit=%.1f us, unsampled=ErrorValue)!\n",
           ratio, csUs, gfxUs, blitUs);
    return true;
}

static bool run_t6_dcc_mipmap_blit(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    /* Replicates Chrome Skia Graphite mipmap generation: render into a 256x256 BGRA8Unorm
     * DCC-enabled Private RT, copyFromTexture into mip level 1 (200x200) of a 400x400 9-mip
     * texture (t2t_2da), then copy back into a second 256x256 DCC RT and verify 100% bit-exact. */
    NSError *err = nil;
    MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_full_tri"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"t6_dcc_grad_fs"];
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!rpso) {
        fprintf(stderr, "[T6 FAIL] rpso creation failed: %s\n", err ? err.localizedDescription.UTF8String : "nil");
        return false;
    }

    MTLTextureDescriptor *dccDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                       width:256
                                                                                      height:256
                                                                                   mipmapped:NO];
    dccDesc.storageMode = MTLStorageModePrivate;
    dccDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> srcDcc = [dev newTextureWithDescriptor:dccDesc];
    id<MTLTexture> dstDcc = [dev newTextureWithDescriptor:dccDesc];

    MTLTextureDescriptor *mipDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                       width:400
                                                                                      height:400
                                                                                   mipmapped:YES];
    mipDesc.storageMode = MTLStorageModePrivate;
    mipDesc.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> dstMip = [dev newTextureWithDescriptor:mipDesc];
    if (!srcDcc || !dstDcc || !dstMip) {
        fprintf(stderr, "[T6 FAIL] texture allocation failed\n");
        return false;
    }

    const NSUInteger copyW = 200u, copyH = 200u, bpr = copyW * 4u, bufLen = bpr * copyH;
    id<MTLBuffer> refBuf = [dev newBufferWithLength:bufLen options:MTLResourceStorageModeShared];
    id<MTLBuffer> mipBuf = [dev newBufferWithLength:bufLen options:MTLResourceStorageModeShared];
    id<MTLBuffer> roundBuf = [dev newBufferWithLength:bufLen options:MTLResourceStorageModeShared];

    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rpass = [MTLRenderPassDescriptor renderPassDescriptor];
    rpass.colorAttachments[0].texture = srcDcc;
    rpass.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    rpass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpass];
    [re setRenderPipelineState:rpso];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];

    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
    /* Direct DCC 2D readback reference */
    [be copyFromTexture:srcDcc sourceSlice:0 sourceLevel:0
           sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(copyW, copyH, 1)
               toBuffer:refBuf destinationOffset:0 destinationBytesPerRow:bpr destinationBytesPerImage:bufLen];
    /* Chrome Skia Graphite failing op: DCC 256x256 lvl=0 -> 400x400 9-mip lvl=1 (t2t_2da) */
    [be copyFromTexture:srcDcc sourceSlice:0 sourceLevel:0
           sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(copyW, copyH, 1)
              toTexture:dstMip destinationSlice:0 destinationLevel:1
      destinationOrigin:MTLOriginMake(0, 0, 0)];
    /* Reverse op: 400x400 mip lvl=1 -> DCC 256x256 lvl=0 (t2t_2da DCC write) */
    [be copyFromTexture:dstMip sourceSlice:0 sourceLevel:1
           sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(copyW, copyH, 1)
              toTexture:dstDcc destinationSlice:0 destinationLevel:0
      destinationOrigin:MTLOriginMake(0, 0, 0)];
    [be copyFromTexture:dstMip sourceSlice:0 sourceLevel:1
           sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(copyW, copyH, 1)
               toBuffer:mipBuf destinationOffset:0 destinationBytesPerRow:bpr destinationBytesPerImage:bufLen];
    [be copyFromTexture:dstDcc sourceSlice:0 sourceLevel:0
           sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(copyW, copyH, 1)
               toBuffer:roundBuf destinationOffset:0 destinationBytesPerRow:bpr destinationBytesPerImage:bufLen];
    [be endEncoding];

    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "[T6 FAIL] CB status=%lu err=%s\n",
                (unsigned long)cb.status,
                cb.error ? cb.error.localizedDescription.UTF8String : "nil");
        return false;
    }

    const uint8_t *refP = static_cast<const uint8_t *>(refBuf.contents);
    const uint8_t *mipP = static_cast<const uint8_t *>(mipBuf.contents);
    const uint8_t *rndP = static_cast<const uint8_t *>(roundBuf.contents);
    uint32_t nonZero = 0u, badMip = 0u, badRnd = 0u;
    for (NSUInteger i = 0u; i < bufLen; i += 4u) {
        if (refP[i] || refP[i + 1] || refP[i + 2]) ++nonZero;
        if (memcmp(refP + i, mipP + i, 4u) != 0) ++badMip;
        if (memcmp(refP + i, rndP + i, 4u) != 0) ++badRnd;
    }
    if (nonZero < 10000u || badMip != 0u || badRnd != 0u) {
        fprintf(stderr, "[T6 FAIL] DCC->Mip->DCC pixel mismatch: nonZero=%u badMip=%u badRnd=%u (ref[0]=%02x%02x%02x%02x mip[0]=%02x%02x%02x%02x rnd[0]=%02x%02x%02x%02x)\n",
                nonZero, badMip, badRnd,
                refP[0], refP[1], refP[2], refP[3],
                mipP[0], mipP[1], mipP[2], mipP[3],
                rndP[0], rndP[1], rndP[2], rndP[3]);
        return false;
    }
    printf("[T6 PASS] DCC RT (256x256) <-> Mipmapped Tex (400x400 lvl=1) t2t_2da round-trip bit-exact (40000/40000 px)!\n");
    return true;
}

} /* namespace */

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = nullptr;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--bundle") == 0 && i + 1 < argc) {
                bundlePath = argv[++i];
            }
        }
        id<MTLDevice> dev = bundlePath ? load_staged_device(bundlePath) : MTLCreateSystemDefaultDevice();
        if (!dev) {
            fprintf(stderr, "[FAIL] Could not acquire MTLDevice\n");
            return 1;
        }
        printf("=== M15A Metal 3 5-Pillar Live Verification on %s ===\n", dev.name.UTF8String);

        std::string hangPre = read_sysctl_str("debug.ninpia_hang_stat");
        long killsPre = parse_hang_kills(hangPre);

        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kM15AShaders options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] Shader library compile failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) {
            fprintf(stderr, "[FAIL] newCommandQueue failed\n");
            return 1;
        }

        bool ok = true;
        ok = run_t1(dev, q, lib) && ok;
        ok = run_t2(dev, q, lib) && ok;
        ok = run_t3(dev, q, lib) && ok;
        ok = run_t4(dev, q, lib) && ok;
        ok = run_t5(dev, q, lib) && ok;
        ok = run_t6_dcc_mipmap_blit(dev, q, lib) && ok;

        std::string hangPost = read_sysctl_str("debug.ninpia_hang_stat");
        std::string faultPost = read_sysctl_str("debug.ninpia_gcfault_stat");
        long killsPost = parse_hang_kills(hangPost);
        uint32_t faultSt = parse_gcfault_status(faultPost);
        printf("=== Kernel Invariants: kills %ld->%ld, gcfault STATUS=0x%x ===\n",
               killsPre, killsPost, faultSt);
        if ((killsPre >= 0 && killsPost != killsPre) || faultSt != 0u) {
            fprintf(stderr, "[FAIL] GPU hang or fault detected!\n");
            return 1;
        }
        if (!ok) {
            fprintf(stderr, "FAIL: M15A verification failed\n");
            return 1;
        }
        printf("PASS: ALL 5 M15A METAL 3 PILLARS VERIFIED LIVE ON RADEON 780M!\n");
        return 0;
    }
}
