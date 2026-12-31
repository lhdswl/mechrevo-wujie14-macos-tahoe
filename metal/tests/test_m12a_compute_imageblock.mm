/*
 * test_m12a_compute_imageblock.mm — Live-hardware verification for Milestone M12A:
 *   QuartzCore Liquid Glass Compute Imageblock (layout_explicit & layout_implicit),
 *   dynamic mip slice writes (GFX11 image_store_mip), and simd_shuffle_and_fill_{down,up}.
 *
 * Tests (all verified pixel/lane-exact on live Radeon 780M vs CPU reference):
 *   1. Explicit compute imageblock + static threadgroup memory coexistence +
 *      non-zero struct field slice offset + setImageblockWidth:height: +
 *      imageblockMemoryLengthForDimensions: + get_width/height/num_samples
 *   2. Explicit imageblock slice write to dynamic non-zero mip levels (lod=1, lod=2)
 *      on a tiled mipmapped RGBA16F texture (QuartzCore variable_blur pattern)
 *   3. Implicit multi-field compute imageblock ([[color(0)]] half4 + [[color(1)]] float2)
 *      via air.{load,store}.implicit_imageblock.*
 *   4. simd_shuffle_and_fill_down & simd_shuffle_and_fill_up (modulo=32 & modulo=8)
 *      (QuartzCore tile_simd_blur_* pattern)
 *   5. Real macOS Tahoe QuartzCore.framework/default.metallib compute & tile
 *      imageblock pipeline compilation + imageblockMemoryLengthForDimensions check
 */

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>

#include <sys/sysctl.h>

#include <array>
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

static float f16_to_f32(uint16_t u) {
    __fp16 h = 0;
    memcpy(&h, &u, 2);
    return static_cast<float>(h);
}

static NSString *const kImageblockSource = @R"(
#include <metal_stdlib>
using namespace metal;

struct ExplicitPix {
    half4 color;
    float4 aux;
};

struct MipPix {
    half4 data;
};

struct TwoColors {
    half4 c0 [[color(0)]];
    float2 c1 [[color(1)]];
};

// 1. Explicit imageblock + static threadgroup memory coexistence + dual slice write
kernel void ib_explicit_dual(
    imageblock<ExplicitPix, imageblock_layout_explicit> ib,
    ushort2 tid [[thread_position_in_threadgroup]],
    ushort2 tgPos [[threadgroup_position_in_grid]],
    texture2d<half, access::write> outColor [[texture(0)]],
    texture2d<float, access::write> outAux [[texture(1)]],
    device uint *outDims [[buffer(0)]])
{
    threadgroup float weights[4];
    if (tid.x < 4 && tid.y == 0) {
        weights[tid.x] = 0.25f * float(tid.x + 1); // 0.25, 0.50, 0.75, 1.00
    }
    ushort ibW = ib.get_width();
    ushort ibH = ib.get_height();
    ushort ibS = ib.get_num_samples();
    if (tid.x == 0 && tid.y == 0 && tgPos.x == 0 && tgPos.y == 0) {
        outDims[0] = uint(ibW);
        outDims[1] = uint(ibH);
        outDims[2] = uint(ibS);
    }
    uint gx = uint(tgPos.x) * uint(ibW) + uint(tid.x);
    uint gy = uint(tgPos.y) * uint(ibH) + uint(tid.y);
    threadgroup_imageblock ExplicitPix *p = ib.data(tid);
    p->color = half4(half(gx), half(gy), half(gx + gy), half(2.0h));
    p->aux   = float4(float(gx) * 0.5f, float(gy) * 0.25f, float(ibW), float(ibH));
    threadgroup_barrier(mem_flags::mem_threadgroup_imageblock | mem_flags::mem_threadgroup);

    ushort2 nb = ushort2((tid.x + 1) % ibW, (tid.y + 1) % ibH);
    half4 nc = ib.data(nb)->color;
    float4 na = ib.data(nb)->aux;
    half4 resC = half4(float4(p->color) * weights[1] + float4(nc) * weights[0]);
    float4 resA = p->aux * weights[3] + na * weights[2];
    threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);
    p->color = resC;
    p->aux   = resA;
    threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);

    if (tid.x == 0 && tid.y == 0) {
        ushort2 dst = ushort2(tgPos.x * ibW, tgPos.y * ibH);
        outColor.write(ib.slice(p->color), dst, 0);
        outAux.write(ib.slice(p->aux), dst, 0);
    }
}

struct MipParams {
    ushort2 dstOrigin;
    ushort  dstLod;
    ushort  tag;
};

// 2. Explicit imageblock slice write to dynamic non-zero mip level (QuartzCore pattern)
kernel void ib_explicit_mip_write(
    imageblock<MipPix, imageblock_layout_explicit> ib,
    ushort2 tid [[thread_position_in_threadgroup]],
    texture2d<half, access::write> outTex [[texture(0)]],
    constant MipParams &params [[buffer(0)]])
{
    threadgroup_imageblock MipPix *p = ib.data(tid);
    p->data = half4(half(tid.x + 1), half(tid.y + 1), half(params.dstLod), half(params.tag));
    threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);
    if (tid.x == 0 && tid.y == 0) {
        outTex.write(ib.slice(p->data), params.dstOrigin, params.dstLod);
    }
}

// 3. Implicit multi-field imageblock ([[color(0)]] + [[color(1)]])
kernel void ib_implicit_multi(
    imageblock<TwoColors, imageblock_layout_implicit> ib,
    ushort2 tid [[thread_position_in_threadgroup]],
    device float4 *outC0 [[buffer(0)]],
    device float2 *outC1 [[buffer(1)]])
{
    TwoColors px;
    px.c0 = half4(half(tid.x * 2 + 1), half(tid.y * 3 + 2), half(tid.x + tid.y), half(0.5h));
    px.c1 = float2(float(tid.x) * 1.25f + 10.0f, float(tid.y) * 2.5f + 20.0f);
    ib.write(px, tid);
    threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);

    ushort2 peer = ushort2(tid.x ^ 1, tid.y ^ 1);
    TwoColors rd = ib.read(peer);
    uint idx = uint(tid.y) * uint(ib.get_width()) + uint(tid.x);
    outC0[idx] = float4(rd.c0);
    outC1[idx] = rd.c1;
}

// 4. simd_shuffle_and_fill_down & simd_shuffle_and_fill_up (modulo=32 & modulo=8)
kernel void test_simd_shuffle_and_fill(
    device float4 *outDown32 [[buffer(0)]],
    device float4 *outUp32   [[buffer(1)]],
    device float4 *outDown8  [[buffer(2)]],
    device float4 *outUp8    [[buffer(3)]],
    ushort lane [[thread_index_in_simdgroup]],
    ushort sgSize [[threads_per_simdgroup]])
{
    half4 data = half4(half(lane), half(lane + 100), half(lane * 2), half(1.0h));
    half4 fill = half4(half(lane + 500), half(lane + 600), half(lane + 700), half(2.0h));

    // Down mod=32 delta=5
    half4 d32 = simd_shuffle_and_fill_down(data, fill, 5, sgSize);
    // Up mod=32 delta=5
    half4 u32 = simd_shuffle_and_fill_up(data, fill, 5, sgSize);
    // Down mod=8 delta=3
    half4 d8  = simd_shuffle_and_fill_down(data, fill, 3, 8);
    // Up mod=8 delta=3
    half4 u8  = simd_shuffle_and_fill_up(data, fill, 3, 8);

    outDown32[lane] = float4(d32);
    outUp32[lane]   = float4(u32);
    outDown8[lane]  = float4(d8);
    outUp8[lane]    = float4(u8);
}
)";

struct MipParamsHost {
    uint16_t dstOrigin[2];
    uint16_t dstLod;
    uint16_t tag;
};

static id<MTLComputePipelineState> make_pso(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) {
        fprintf(stderr, "[FAIL] missing function %s\n", name.UTF8String);
        return nil;
    }
    NSError *err = nil;
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!pso) {
        fprintf(stderr, "[FAIL] PSO %s failed: %s\n", name.UTF8String,
                err ? err.localizedDescription.UTF8String : "nil");
    }
    return pso;
}

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = (argc > 1 && argv[1][0])
                                     ? argv[1]
                                     : "build/NinpiaNativeMTLDriver.bundle";
        id<MTLDevice> dev = load_staged_device(bundlePath);
        if (!dev) {
            fprintf(stderr, "[FAIL] could not load staged driver %s\n", bundlePath);
            return 1;
        }
        printf("[test_m12a] device=%s\n", dev.name.UTF8String);

        const std::string hangBefore = read_sysctl_str("debug.ninpia_hang_stat");
        const long killsBefore = parse_hang_kills(hangBefore);

        MTLCompileOptions *opts = [MTLCompileOptions new];
        opts.languageVersion = MTLLanguageVersion3_1;
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kImageblockSource options:opts error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] MSL compile failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) {
            fprintf(stderr, "[FAIL] newCommandQueue failed\n");
            return 1;
        }

        // ------------------------------------------------------------------
        // Test 1: Explicit compute imageblock + static TG + dual slice write
        // ------------------------------------------------------------------
        {
            id<MTLComputePipelineState> pso = make_pso(dev, lib, @"ib_explicit_dual");
            if (!pso) return 1;
            const NSUInteger memLen = [pso imageblockMemoryLengthForDimensions:MTLSizeMake(16, 16, 1)];
            if (memLen != 16u * 16u * 32u) {
                fprintf(stderr, "[FAIL] T1 imageblockMemoryLengthForDimensions(16x16) = %lu, expected 8192\n",
                        static_cast<unsigned long>(memLen));
                return 1;
            }
            const uint32_t W = 32, H = 32, TW = 16, TH = 16;
            MTLTextureDescriptor *tdC = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                           width:W height:H mipmapped:NO];
            tdC.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
            tdC.storageMode = MTLStorageModePrivate;
            id<MTLTexture> texColor = [dev newTextureWithDescriptor:tdC];

            MTLTextureDescriptor *tdA = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                           width:W height:H mipmapped:NO];
            tdA.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
            tdA.storageMode = MTLStorageModePrivate;
            id<MTLTexture> texAux = [dev newTextureWithDescriptor:tdA];

            id<MTLBuffer> bufDims = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
            memset(bufDims.contents, 0, 16);
            id<MTLBuffer> readColor = [dev newBufferWithLength:W * H * 8 options:MTLResourceStorageModeShared];
            id<MTLBuffer> readAux   = [dev newBufferWithLength:W * H * 16 options:MTLResourceStorageModeShared];

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:pso];
            [enc setImageblockWidth:TW height:TH];
            [enc setTexture:texColor atIndex:0];
            [enc setTexture:texAux atIndex:1];
            [enc setBuffer:bufDims offset:0 atIndex:0];
            [enc dispatchThreadgroups:MTLSizeMake(W / TW, H / TH, 1)
                threadsPerThreadgroup:MTLSizeMake(TW, TH, 1)];
            [enc endEncoding];

            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromTexture:texColor sourceSlice:0 sourceLevel:0
                     sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
                         toBuffer:readColor destinationOffset:0 destinationBytesPerRow:W * 8 destinationBytesPerImage:W * H * 8];
            [blit copyFromTexture:texAux sourceSlice:0 sourceLevel:0
                     sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
                         toBuffer:readAux destinationOffset:0 destinationBytesPerRow:W * 16 destinationBytesPerImage:W * H * 16];
            [blit endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "[FAIL] T1 CB failed: %s\n",
                        cb.error ? cb.error.localizedDescription.UTF8String : "unknown");
                return 1;
            }

            const uint32_t *dims = static_cast<const uint32_t *>(bufDims.contents);
            if (dims[0] != TW || dims[1] != TH || dims[2] != 1u) {
                fprintf(stderr, "[FAIL] T1 get_width/height/samples = (%u,%u,%u), expected (%u,%u,1)\n",
                        dims[0], dims[1], dims[2], TW, TH);
                return 1;
            }

            const uint16_t *gotC = static_cast<const uint16_t *>(readColor.contents);
            const float *gotA = static_cast<const float *>(readAux.contents);
            float maxErrC = 0.0f, maxErrA = 0.0f;
            for (uint32_t y = 0; y < H; ++y) {
                for (uint32_t x = 0; x < W; ++x) {
                    const uint32_t tx = x % TW, ty = y % TH;
                    const uint32_t bx = (x / TW) * TW, by = (y / TH) * TH;
                    const uint32_t nx = bx + ((tx + 1) % TW);
                    const uint32_t ny = by + ((ty + 1) % TH);
                    const float pC[4] = { float(x), float(y), float(x + y), 2.0f };
                    const float nC[4] = { float(nx), float(ny), float(nx + ny), 2.0f };
                    const float pA[4] = { float(x) * 0.5f, float(y) * 0.25f, float(TW), float(TH) };
                    const float nA[4] = { float(nx) * 0.5f, float(ny) * 0.25f, float(TW), float(TH) };
                    const size_t idx = (static_cast<size_t>(y) * W + x) * 4u;
                    for (int c = 0; c < 4; ++c) {
                        const float expC = pC[c] * 0.50f + nC[c] * 0.25f;
                        const float expA = pA[c] * 1.00f + nA[c] * 0.75f;
                        maxErrC = std::max(maxErrC, std::fabs(f16_to_f32(gotC[idx + c]) - expC));
                        maxErrA = std::max(maxErrA, std::fabs(gotA[idx + c] - expA));
                    }
                }
            }
            if (maxErrC > 0.05f || maxErrA > 1e-4f) {
                fprintf(stderr, "[FAIL] T1 mismatch: maxErrC=%.5f maxErrA=%.6f\n", maxErrC, maxErrA);
                return 1;
            }
            printf("[PASS] T1 explicit dual-slice + static TG coexistence (memLen=%lu, dims=%ux%ux%u, maxErrC=%.5f maxErrA=%.6f)\n",
                   static_cast<unsigned long>(memLen), dims[0], dims[1], dims[2], maxErrC, maxErrA);
        }

        // ------------------------------------------------------------------
        // Test 2: Dynamic mip slice write (lod=1 & lod=2 on 64x64 RGBA16F)
        // ------------------------------------------------------------------
        {
            id<MTLComputePipelineState> pso = make_pso(dev, lib, @"ib_explicit_mip_write");
            if (!pso) return 1;
            const NSUInteger memLen = [pso imageblockMemoryLengthForDimensions:MTLSizeMake(16, 8, 1)];
            if (memLen != 16u * 8u * 8u) {
                fprintf(stderr, "[FAIL] T2 imageblockMemoryLengthForDimensions(16x8) = %lu, expected 1024\n",
                        static_cast<unsigned long>(memLen));
                return 1;
            }
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                          width:64 height:64 mipmapped:YES];
            td.mipmapLevelCount = 3;
            td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModePrivate;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];

            id<MTLBuffer> zeroBuf = [dev newBufferWithLength:64 * 64 * 8 options:MTLResourceStorageModeShared];
            memset(zeroBuf.contents, 0, zeroBuf.length);

            MipParamsHost p1{ { 8, 4 }, 1, 77 };
            MipParamsHost p2{ { 0, 0 }, 2, 99 };
            id<MTLBuffer> bP1 = [dev newBufferWithBytes:&p1 length:sizeof(p1) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bP2 = [dev newBufferWithBytes:&p2 length:sizeof(p2) options:MTLResourceStorageModeShared];

            id<MTLBuffer> readMip1 = [dev newBufferWithLength:32 * 32 * 8 options:MTLResourceStorageModeShared];
            id<MTLBuffer> readMip2 = [dev newBufferWithLength:16 * 16 * 8 options:MTLResourceStorageModeShared];

            id<MTLCommandBuffer> cb = [q commandBuffer];
            // Clear mip1 (32x32) and mip2 (16x16) to zero first
            id<MTLBlitCommandEncoder> clr = [cb blitCommandEncoder];
            [clr copyFromBuffer:zeroBuf sourceOffset:0 sourceBytesPerRow:32 * 8 sourceBytesPerImage:32 * 32 * 8
                     sourceSize:MTLSizeMake(32, 32, 1) toTexture:tex destinationSlice:0 destinationLevel:1
              destinationOrigin:MTLOriginMake(0, 0, 0)];
            [clr copyFromBuffer:zeroBuf sourceOffset:0 sourceBytesPerRow:16 * 8 sourceBytesPerImage:16 * 16 * 8
                     sourceSize:MTLSizeMake(16, 16, 1) toTexture:tex destinationSlice:0 destinationLevel:2
              destinationOrigin:MTLOriginMake(0, 0, 0)];
            [clr endEncoding];

            // Dispatch 1: write 16x8 tile to mip 1 at origin (8, 4)
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:pso];
            [enc setImageblockWidth:16 height:8];
            [enc setTexture:tex atIndex:0];
            [enc setBuffer:bP1 offset:0 atIndex:0];
            [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
            // Dispatch 2: write 8x8 tile to mip 2 at origin (0, 0)
            [enc setImageblockWidth:8 height:8];
            [enc setBuffer:bP2 offset:0 atIndex:0];
            [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [enc endEncoding];

            id<MTLBlitCommandEncoder> rd = [cb blitCommandEncoder];
            [rd copyFromTexture:tex sourceSlice:0 sourceLevel:1
                   sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(32, 32, 1)
                       toBuffer:readMip1 destinationOffset:0 destinationBytesPerRow:32 * 8 destinationBytesPerImage:32 * 32 * 8];
            [rd copyFromTexture:tex sourceSlice:0 sourceLevel:2
                   sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(16, 16, 1)
                       toBuffer:readMip2 destinationOffset:0 destinationBytesPerRow:16 * 8 destinationBytesPerImage:16 * 16 * 8];
            [rd endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "[FAIL] T2 CB failed\n");
                return 1;
            }

            const uint16_t *m1 = static_cast<const uint16_t *>(readMip1.contents);
            int bad1 = 0;
            for (uint32_t y = 0; y < 32; ++y) {
                for (uint32_t x = 0; x < 32; ++x) {
                    const bool inside = (x >= 8 && x < 24 && y >= 4 && y < 12);
                    const std::array<float, 4> exp = inside
                                             ? std::array<float, 4>{ float(x - 8 + 1), float(y - 4 + 1), 1.0f, 77.0f }
                                             : std::array<float, 4>{ 0.0f, 0.0f, 0.0f, 0.0f };
                    const size_t idx = (static_cast<size_t>(y) * 32 + x) * 4u;
                    for (int c = 0; c < 4; ++c) {
                        if (std::fabs(f16_to_f32(m1[idx + c]) - exp[c]) > 1e-3f) ++bad1;
                    }
                }
            }
            const uint16_t *m2 = static_cast<const uint16_t *>(readMip2.contents);
            int bad2 = 0;
            for (uint32_t y = 0; y < 16; ++y) {
                for (uint32_t x = 0; x < 16; ++x) {
                    const bool inside = (x < 8 && y < 8);
                    const std::array<float, 4> exp = inside
                                             ? std::array<float, 4>{ float(x + 1), float(y + 1), 2.0f, 99.0f }
                                             : std::array<float, 4>{ 0.0f, 0.0f, 0.0f, 0.0f };
                    const size_t idx = (static_cast<size_t>(y) * 16 + x) * 4u;
                    for (int c = 0; c < 4; ++c) {
                        if (std::fabs(f16_to_f32(m2[idx + c]) - exp[c]) > 1e-3f) ++bad2;
                    }
                }
            }
            if (bad1 || bad2) {
                fprintf(stderr, "[FAIL] T2 dynamic mip slice write mismatch: badMip1=%d badMip2=%d\n", bad1, bad2);
                return 1;
            }
            printf("[PASS] T2 explicit dynamic-mip slice write (mip1 16x8@(8,4) & mip2 8x8@(0,0), 0 mismatches)\n");
        }

        // ------------------------------------------------------------------
        // Test 3: Implicit multi-field imageblock ([[color(0)]] + [[color(1)]])
        // ------------------------------------------------------------------
        {
            id<MTLComputePipelineState> pso = make_pso(dev, lib, @"ib_implicit_multi");
            if (!pso) return 1;
            const NSUInteger memLen = [pso imageblockMemoryLengthForDimensions:MTLSizeMake(8, 8, 1)];
            if (memLen != 8u * 8u * 16u) {
                fprintf(stderr, "[FAIL] T3 imageblockMemoryLengthForDimensions(8x8) = %lu, expected 1024\n",
                        static_cast<unsigned long>(memLen));
                return 1;
            }
            id<MTLBuffer> outC0 = [dev newBufferWithLength:64 * 16 options:MTLResourceStorageModeShared];
            id<MTLBuffer> outC1 = [dev newBufferWithLength:64 * 8 options:MTLResourceStorageModeShared];
            memset(outC0.contents, 0, outC0.length);
            memset(outC1.contents, 0, outC1.length);

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:pso];
            [enc setImageblockWidth:8 height:8];
            [enc setBuffer:outC0 offset:0 atIndex:0];
            [enc setBuffer:outC1 offset:0 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "[FAIL] T3 CB failed\n");
                return 1;
            }

            const float *c0 = static_cast<const float *>(outC0.contents);
            const float *c1 = static_cast<const float *>(outC1.contents);
            int bad = 0;
            for (uint32_t y = 0; y < 8; ++y) {
                for (uint32_t x = 0; x < 8; ++x) {
                    const uint32_t px = x ^ 1u, py = y ^ 1u;
                    const uint32_t idx = y * 8u + x;
                    const float e0[4] = { float(px * 2 + 1), float(py * 3 + 2), float(px + py), 0.5f };
                    const float e1[2] = { float(px) * 1.25f + 10.0f, float(py) * 2.5f + 20.0f };
                    for (int c = 0; c < 4; ++c) {
                        if (std::fabs(c0[idx * 4 + c] - e0[c]) > 1e-3f) ++bad;
                    }
                    for (int c = 0; c < 2; ++c) {
                        if (std::fabs(c1[idx * 2 + c] - e1[c]) > 1e-5f) ++bad;
                    }
                }
            }
            if (bad) {
                fprintf(stderr, "[FAIL] T3 implicit multi-field mismatch: %d errors\n", bad);
                return 1;
            }
            printf("[PASS] T3 implicit multi-field imageblock (color(0) half4 + color(1) float2, memLen=%lu, 0 mismatches)\n",
                   static_cast<unsigned long>(memLen));
        }

        // ------------------------------------------------------------------
        // Test 4: simd_shuffle_and_fill_down & simd_shuffle_and_fill_up
        // ------------------------------------------------------------------
        {
            id<MTLComputePipelineState> pso = make_pso(dev, lib, @"test_simd_shuffle_and_fill");
            if (!pso) return 1;
            id<MTLBuffer> bD32 = [dev newBufferWithLength:32 * 16 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bU32 = [dev newBufferWithLength:32 * 16 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bD8  = [dev newBufferWithLength:32 * 16 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bU8  = [dev newBufferWithLength:32 * 16 options:MTLResourceStorageModeShared];

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:pso];
            [enc setBuffer:bD32 offset:0 atIndex:0];
            [enc setBuffer:bU32 offset:0 atIndex:1];
            [enc setBuffer:bD8  offset:0 atIndex:2];
            [enc setBuffer:bU8  offset:0 atIndex:3];
            [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "[FAIL] T4 CB failed\n");
                return 1;
            }

            auto check_sf = [&](const char *label, const float *got, bool isDown, uint32_t delta, uint32_t mod) -> bool {
                int bad = 0;
                for (uint32_t lane = 0; lane < 32; ++lane) {
                    const uint32_t mask = mod - 1u;
                    const uint32_t base = lane & ~mask;
                    const uint32_t pos = lane & mask;
                    const bool useFill = isDown ? (pos + delta >= mod) : (pos < delta);
                    const uint32_t src = base | ((isDown ? (pos + delta) : (pos - delta)) & mask);
                    const std::array<float, 4> exp = useFill
                                             ? std::array<float, 4>{ float(src + 500), float(src + 600), float(src + 700), 2.0f }
                                             : std::array<float, 4>{ float(src), float(src + 100), float(src * 2), 1.0f };
                    for (int c = 0; c < 4; ++c) {
                        if (std::fabs(got[lane * 4 + c] - exp[c]) > 1e-3f) {
                            if (bad < 4) {
                                fprintf(stderr, "[FAIL] T4 %s lane=%u ch=%d got=%.2f exp=%.2f\n",
                                        label, lane, c, got[lane * 4 + c], exp[c]);
                            }
                            ++bad;
                        }
                    }
                }
                return bad == 0;
            };

            if (!check_sf("down32", static_cast<const float *>(bD32.contents), true, 5, 32) ||
                !check_sf("up32",   static_cast<const float *>(bU32.contents), false, 5, 32) ||
                !check_sf("down8",  static_cast<const float *>(bD8.contents),  true, 3, 8) ||
                !check_sf("up8",    static_cast<const float *>(bU8.contents),  false, 3, 8)) {
                return 1;
            }
            printf("[PASS] T4 simd_shuffle_and_fill_{down,up} (mod=32 delta=5 & mod=8 delta=3, 0 mismatches)\n");
        }

        // ------------------------------------------------------------------
        // Test 5: Compile real QuartzCore default.metallib imageblock kernels
        // ------------------------------------------------------------------
        {
            NSURL *qcUrl = [NSURL fileURLWithPath:@"/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib"];
            NSError *qerr = nil;
            id<MTLLibrary> qcLib = [dev newLibraryWithURL:qcUrl error:&qerr];
            if (!qcLib) {
                fprintf(stderr, "[FAIL] T5 cannot load QuartzCore default.metallib: %s\n",
                        qerr ? qerr.localizedDescription.UTF8String : "nil");
                return 1;
            }
            NSArray<NSString *> *qcKernels = @[
                @"variable_blur_copy_base_mip_compute",
                @"variable_blur_downsample_compute",
                @"variable_blur_downsample_compute_agx2",
                @"tile_downsample_1",
                @"tile_downsample_8",
                @"tile_simd_blur_5",
                @"tile_simd_blur_27",
                @"tile_average_luma",
                @"tile_average_luma_quad",
            ];
            for (NSString *kn in qcKernels) {
                id<MTLComputePipelineState> pso = make_pso(dev, qcLib, kn);
                if (!pso) return 1;
                const NSUInteger ml = [pso imageblockMemoryLengthForDimensions:MTLSizeMake(16, 16, 1)];
                if (ml != 16u * 16u * 8u) {
                    fprintf(stderr, "[FAIL] T5 QuartzCore %s imageblockMemoryLength(16x16)=%lu, expected 2048\n",
                            kn.UTF8String, static_cast<unsigned long>(ml));
                    return 1;
                }
            }
            printf("[PASS] T5 QuartzCore real metallib (%lu compute+tile imageblock PSOs compiled, memLen(16x16)=2048 B)\n",
                   static_cast<unsigned long>(qcKernels.count));
        }

        const std::string hangAfter = read_sysctl_str("debug.ninpia_hang_stat");
        const long killsAfter = parse_hang_kills(hangAfter);
        const std::string faultAfter = read_sysctl_str("debug.ninpia_gcfault_stat");
        const uint32_t faultStatus = parse_gcfault_status(faultAfter);
        printf("[test_m12a] GPU health: kills=%ld->%ld fault=0x%08x\n",
               killsBefore, killsAfter, faultStatus);
        if (killsAfter != killsBefore || faultStatus != 0u) {
            fprintf(stderr, "[FAIL] GPU hang/fault detected during test_m12a!\n");
            return 1;
        }
        printf("PASS: test_m12a_compute_imageblock (5/5 live GPU & QuartzCore checks passed)\n");
        return 0;
    }
}
