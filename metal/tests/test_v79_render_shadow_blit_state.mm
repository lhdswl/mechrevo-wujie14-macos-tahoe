/*
 * test_v79_render_shadow_blit_state.mm
 *
 * Permanent live Radeon 780M hardware regression test for NinpiaMetal v79:
 *   T1: Exact WindowServer seq=2674 reproducer — single coalesced render IB
 *       mixing clear_u (>=64 KiB) -> inline odd-pitch shadow IOSurface upload
 *       (b2t_4, 32x312 bpr=128 & 16x16 bpr=64) -> clear_u (2880x1560) ->
 *       Depth32Float fill_u32 -> shadow_up -> clear_u -> 4x MSAA resolve ->
 *       clear_u. Verifies exact pixel readback, kills delta == 0, fault == 0x0.
 *   T2: NinpiaFastDrawTag heap-poisoning stress — poisons malloc bins with 0xAA
 *       and runs 200 alternating drawPrimitives: and drawIndexedPrimitives:
 *       calls, asserting zero EINVAL aborts and exact pixel output.
 *   T3: Coalesced CB burst mixing clear_u + shadow_up + shadow_rb writeback
 *       to odd-pitch IOSurface, verifying CPU IOSurface pixels + kills == 0.
 */

#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

@protocol NinpiaDevInitSPI
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
@end

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <sys/sysctl.h>
#include <vector>

static uint64_t read_hang_kills(void) {
    char buf[512] = {};
    size_t sz = sizeof(buf) - 1;
    if (sysctlbyname("debug.ninpia_hang_stat", buf, &sz, nullptr, 0) != 0) return 0;
    const char *p = strstr(buf, "kills=");
    return p ? strtoull(p + 6, nullptr, 10) : 0;
}

static uint32_t read_gcfault_status(void) {
    char buf[512] = {};
    size_t sz = sizeof(buf) - 1;
    if (sysctlbyname("debug.ninpia_gcfault_stat", buf, &sz, nullptr, 0) != 0) return 0;
    const char *p = strstr(buf, "STATUS 0x");
    return p ? static_cast<uint32_t>(strtoul(p + 9, nullptr, 16)) : 0u;
}

static IOSurfaceRef create_odd_pitch_iosurface(uint32_t w, uint32_t h, uint32_t bpr, uint32_t fillBgra) {
    NSDictionary *props = @{
        (__bridge NSString *)kIOSurfaceWidth: @(w),
        (__bridge NSString *)kIOSurfaceHeight: @(h),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @(4),
        (__bridge NSString *)kIOSurfaceBytesPerRow: @(bpr),
        (__bridge NSString *)kIOSurfaceAllocSize: @(static_cast<uint64_t>(bpr) * h),
        (__bridge NSString *)kIOSurfacePixelFormat: @(kCVPixelFormatType_32BGRA),
    };
    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (!surf) return nullptr;
    if (IOSurfaceLock(surf, 0, nullptr) == kIOReturnSuccess) {
        uint8_t *base = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(surf));
        for (uint32_t y = 0; y < h; ++y) {
            uint32_t *row = reinterpret_cast<uint32_t *>(base + static_cast<size_t>(y) * bpr);
            for (uint32_t x = 0; x < w; ++x) row[x] = fillBgra;
        }
        IOSurfaceUnlock(surf, 0, nullptr);
    }
    return surf;
}

static void bump_iosurface_fill(IOSurfaceRef surf, uint32_t w, uint32_t h, uint32_t bpr, uint32_t fillBgra) {
    if (IOSurfaceLock(surf, 0, nullptr) == kIOReturnSuccess) {
        uint8_t *base = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(surf));
        for (uint32_t y = 0; y < h; ++y) {
            uint32_t *row = reinterpret_cast<uint32_t *>(base + static_cast<size_t>(y) * bpr);
            for (uint32_t x = 0; x < w; ++x) row[x] = fillBgra;
        }
        uint32_t seed = 0;
        IOSurfaceUnlock(surf, 0, &seed);
    }
}

static uint32_t read_tex_pixel(id<MTLTexture> tex, uint32_t x, uint32_t y) {
    uint32_t px = 0u;
    [tex getBytes:&px bytesPerRow:4 fromRegion:MTLRegionMake2D(x, y, 1, 1) mipmapLevel:0];
    return px;
}

static bool bgra_near(uint32_t got, uint8_t eb, uint8_t eg, uint8_t er, uint8_t ea, int tol = 2) {
    int b = static_cast<int>(got & 0xFFu);
    int g = static_cast<int>((got >> 8) & 0xFFu);
    int r = static_cast<int>((got >> 16) & 0xFFu);
    int a = static_cast<int>((got >> 24) & 0xFFu);
    return std::abs(b - static_cast<int>(eb)) <= tol &&
           std::abs(g - static_cast<int>(eg)) <= tol &&
           std::abs(r - static_cast<int>(er)) <= tol &&
           std::abs(a - static_cast<int>(ea)) <= tol;
}

static NSString *const kShaderSrc = @R"(
#include <metal_stdlib>
using namespace metal;

struct VOut {
    float4 pos [[position]];
    float2 uv;
};

vertex VOut vs_tri(uint vid [[vertex_id]]) {
    float2 p[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };
    VOut o;
    o.pos = float4(p[vid % 3], 0.0, 1.0);
    o.uv = float2(0.5, 0.5);
    return o;
}

fragment float4 fs_sample2(VOut in [[stage_in]],
                           texture2d<float> t0 [[texture(0)]],
                           texture2d<float> t1 [[texture(1)]]) {
    constexpr sampler s(filter::nearest, address::clamp_to_edge);
    float4 c0 = t0.sample(s, in.uv);
    float4 c1 = t1.sample(s, in.uv);
    return 0.5 * (c0 + c1);
}

fragment float4 fs_solid(VOut in [[stage_in]],
                         constant float4 &col [[buffer(0)]]) {
    return col;
}
)";

static id<MTLDevice> load_device(const char *argPath) {
    const char *bundlePath = (argPath && argPath[0]) ? argPath : getenv("NINPIA_TEST_BUNDLE");
    if (!bundlePath || !bundlePath[0]) {
        return MTLCreateSystemDefaultDevice();
    }
    NSBundle *b = [NSBundle bundleWithPath:[NSString stringWithUTF8String:bundlePath]];
    if (!b || ![b load]) {
        fprintf(stderr, "FAIL: cannot load bundle %s\n", bundlePath);
        return nil;
    }
    Class cls = [b principalClass] ?: NSClassFromString(@"NinpiaMTLDevice");
    if (!cls) cls = NSClassFromString(@"NinpiaMTLDevice");
    if (!cls) return nil;
    io_iterator_t it = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOAccelerator"), &it) != KERN_SUCCESS ||
        it == IO_OBJECT_NULL) {
        return nil;
    }
    id<MTLDevice> dev = nil;
    io_service_t svc = IO_OBJECT_NULL;
    while ((svc = IOIteratorNext(it)) != IO_OBJECT_NULL) {
        dev = [[cls alloc] initWithAcceleratorPort:svc];
        IOObjectRelease(svc);
        if (dev) break;
    }
    IOObjectRelease(it);
    return dev;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        id<MTLDevice> dev = load_device(argc > 1 ? argv[1] : nullptr);
        if (!dev) {
            fprintf(stderr, "FAIL: no Metal device\n");
            return 1;
        }
        printf("Device: %s\n", dev.name.UTF8String);

        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kShaderSrc options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "FAIL: compile shaders: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }
        id<MTLFunction> vs = [lib newFunctionWithName:@"vs_tri"];
        id<MTLFunction> fsSample2 = [lib newFunctionWithName:@"fs_sample2"];
        id<MTLFunction> fsSolid = [lib newFunctionWithName:@"fs_solid"];

        MTLRenderPipelineDescriptor *pDesc = [MTLRenderPipelineDescriptor new];
        pDesc.vertexFunction = vs;
        pDesc.fragmentFunction = fsSample2;
        pDesc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> psoSample2 = [dev newRenderPipelineStateWithDescriptor:pDesc error:&err];
        if (!psoSample2) {
            fprintf(stderr, "FAIL: psoSample2: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }

        MTLRenderPipelineDescriptor *pSolidDesc = [MTLRenderPipelineDescriptor new];
        pSolidDesc.vertexFunction = vs;
        pSolidDesc.fragmentFunction = fsSolid;
        pSolidDesc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> psoSolid = [dev newRenderPipelineStateWithDescriptor:pSolidDesc error:&err];

        MTLRenderPipelineDescriptor *pMsaaDesc = [MTLRenderPipelineDescriptor new];
        pMsaaDesc.vertexFunction = vs;
        pMsaaDesc.fragmentFunction = fsSolid;
        pMsaaDesc.rasterSampleCount = 4;
        pMsaaDesc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        pMsaaDesc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> psoMsaa = [dev newRenderPipelineStateWithDescriptor:pMsaaDesc error:&err];
        if (!psoSolid || !psoMsaa) {
            fprintf(stderr, "FAIL: psoSolid/psoMsaa: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }

        id<MTLCommandQueue> queue = [dev newCommandQueue];
        const uint64_t kills0 = read_hang_kills();
        int failed = 0;

        /* ------------------------------------------------------------------
         * T1: Exact WindowServer seq=2674 reproducer
         *   RP1: clear_u on 2880x64 (non-zero clear color)
         *   RP2: samples two odd-pitch shadow IOSurfaces (32x312 bpr=128 & 16x16 bpr=64)
         *        -> inline shadow_up (b2t_4) inside open render IB!
         *   RP3: clear_u on 2880x1560 (non-zero clear color — in v77/v78 this
         *        falsely matched rs.blit_state == clear_u and ran b2t_4 on NULL buffer(1)!)
         *   RP4: Depth32Float clear (fill_u32) + 4x MSAA clear + in-place resolve
         *   RP5: clear_u on 512x512 after resolve + shadow_up
         * ------------------------------------------------------------------ */
        {
            MTLTextureDescriptor *td0 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                           width:2880 height:64 mipmapped:NO];
            td0.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            td0.storageMode = MTLStorageModeShared;
            id<MTLTexture> rt0 = [dev newTextureWithDescriptor:td0];

            MTLTextureDescriptor *td1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                           width:64 height:64 mipmapped:NO];
            td1.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            td1.storageMode = MTLStorageModeShared;
            id<MTLTexture> rt1 = [dev newTextureWithDescriptor:td1];

            MTLTextureDescriptor *td2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                           width:2880 height:1560 mipmapped:NO];
            td2.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            td2.storageMode = MTLStorageModeShared;
            id<MTLTexture> rt2 = [dev newTextureWithDescriptor:td2];

            MTLTextureDescriptor *tdMs = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                            width:256 height:256 mipmapped:NO];
            tdMs.textureType = MTLTextureType2DMultisample;
            tdMs.sampleCount = 4;
            tdMs.usage = MTLTextureUsageRenderTarget;
            tdMs.storageMode = MTLStorageModePrivate;
            id<MTLTexture> rtMsaa = [dev newTextureWithDescriptor:tdMs];

            MTLTextureDescriptor *tdDep = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                             width:256 height:256 mipmapped:NO];
            tdDep.textureType = MTLTextureType2DMultisample;
            tdDep.sampleCount = 4;
            tdDep.usage = MTLTextureUsageRenderTarget;
            tdDep.storageMode = MTLStorageModePrivate;
            id<MTLTexture> rtDepth = [dev newTextureWithDescriptor:tdDep];

            MTLTextureDescriptor *tdRes = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                             width:256 height:256 mipmapped:NO];
            tdRes.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            tdRes.storageMode = MTLStorageModeShared;
            id<MTLTexture> rtRes = [dev newTextureWithDescriptor:tdRes];

            MTLTextureDescriptor *td5 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                           width:512 height:512 mipmapped:NO];
            td5.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            td5.storageMode = MTLStorageModeShared;
            id<MTLTexture> rt5 = [dev newTextureWithDescriptor:td5];

            /* Odd-pitch IOSurfaces matching WindowServer seq=2674: 32x312 (bpr=128) & 16x16 (bpr=64) */
            IOSurfaceRef surfA = create_odd_pitch_iosurface(32, 312, 128, 0xFF204080u); /* B=0x80 G=0x40 R=0x20 A=0xFF */
            IOSurfaceRef surfB = create_odd_pitch_iosurface(16, 16, 64, 0xFF608040u);   /* B=0x40 G=0x80 R=0x60 A=0xFF */
            if (!surfA || !surfB) {
                fprintf(stderr, "FAIL T1: IOSurfaceCreate failed\n");
                return 1;
            }
            MTLTextureDescriptor *sDescA = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                              width:32 height:312 mipmapped:NO];
            sDescA.usage = MTLTextureUsageShaderRead;
            MTLTextureDescriptor *sDescB = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                              width:16 height:16 mipmapped:NO];
            sDescB.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> texA = [dev newTextureWithDescriptor:sDescA iosurface:surfA plane:0];
            id<MTLTexture> texB = [dev newTextureWithDescriptor:sDescB iosurface:surfB plane:0];

            bool t1Ok = true;
            for (int iter = 0; iter < 8; ++iter) {
                /* Mutate IOSurface seeds every iteration so inline b2t_4 shadow_up executes inside render IB! */
                const uint32_t bgraA = (iter & 1) ? 0xFF4060A0u : 0xFF204080u;
                const uint32_t bgraB = (iter & 1) ? 0xFF80A020u : 0xFF608040u;
                bump_iosurface_fill(surfA, 32, 312, 128, bgraA);
                bump_iosurface_fill(surfB, 16, 16, 64, bgraB);

                id<MTLCommandBuffer> cb = [queue commandBuffer];

                /* RP1: clear_u on 2880x64 -> sets rs.blit_state = clear_u */
                {
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = rt0;
                    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.50, 0.75, 1.0);
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    [enc endEncoding];
                }

                /* RP2: inline shadow_up (b2t_4) for surfA + surfB, then sample both into rt1 */
                {
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = rt1;
                    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
                    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    [enc setRenderPipelineState:psoSample2];
                    [enc setFragmentTexture:texA atIndex:0];
                    [enc setFragmentTexture:texB atIndex:1];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [enc endEncoding];
                }

                /* RP3: clear_u on 2880x1560 (EXACT WindowServer seq=2674 @3830 crash point!) */
                {
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = rt2;
                    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.60, 0.40, 0.20, 1.0);
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    [enc endEncoding];
                }

                /* RP4: Depth32Float fill_u32 + 4x MSAA fill_u32 + solid draw + in-place resolve */
                {
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = rtMsaa;
                    rpd.colorAttachments[0].resolveTexture = rtRes;
                    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rpd.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
                    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 1.0);
                    rpd.depthAttachment.texture = rtDepth;
                    rpd.depthAttachment.loadAction = MTLLoadActionClear;
                    rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
                    rpd.depthAttachment.clearDepth = 1.0;
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    [enc setRenderPipelineState:psoMsaa];
                    float col[4] = { 0.8f, 0.2f, 0.4f, 1.0f };
                    [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [enc endEncoding];
                }

                /* RP5: clear_u on 512x512 right after MSAA resolve */
                {
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = rt5;
                    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.125, 0.875, 0.375, 1.0);
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    [enc endEncoding];
                }

                [cb commit];
                [cb waitUntilCompleted];
                if (cb.status != MTLCommandBufferStatusCompleted) {
                    fprintf(stderr, "FAIL T1 iter=%d: status=%lu err=%s\n",
                            iter, (unsigned long)cb.status,
                            cb.error ? cb.error.localizedDescription.UTF8String : "(nil)");
                    t1Ok = false;
                    break;
                }

                const uint32_t px0 = read_tex_pixel(rt0, 1440, 32);
                const uint32_t px1 = read_tex_pixel(rt1, 32, 32);
                const uint32_t px2a = read_tex_pixel(rt2, 0, 0);
                const uint32_t px2b = read_tex_pixel(rt2, 1440, 780);
                const uint32_t px2c = read_tex_pixel(rt2, 2879, 1559);
                const uint32_t pxRes = read_tex_pixel(rtRes, 128, 128);
                const uint32_t px5 = read_tex_pixel(rt5, 256, 256);

                const uint8_t exp1B = static_cast<uint8_t>((((bgraA & 0xFFu) + (bgraB & 0xFFu)) / 2u));
                const uint8_t exp1G = static_cast<uint8_t>(((((bgraA >> 8) & 0xFFu) + ((bgraB >> 8) & 0xFFu)) / 2u));
                const uint8_t exp1R = static_cast<uint8_t>(((((bgraA >> 16) & 0xFFu) + ((bgraB >> 16) & 0xFFu)) / 2u));

                if (!bgra_near(px0, 191, 128, 64, 255) ||
                    !bgra_near(px1, exp1B, exp1G, exp1R, 255, 3) ||
                    !bgra_near(px2a, 51, 102, 153, 255) ||
                    !bgra_near(px2b, 51, 102, 153, 255) ||
                    !bgra_near(px2c, 51, 102, 153, 255) ||
                    !bgra_near(pxRes, 102, 51, 204, 255) ||
                    !bgra_near(px5, 96, 223, 32, 255)) {
                    fprintf(stderr,
                            "FAIL T1 iter=%d pixel mismatch: rt0=0x%08x rt1=0x%08x rt2=(0x%08x,0x%08x,0x%08x) res=0x%08x rt5=0x%08x\n",
                            iter, px0, px1, px2a, px2b, px2c, pxRes, px5);
                    t1Ok = false;
                    break;
                }
            }
            CFRelease(surfA);
            CFRelease(surfB);
            printf("[%s] T1: WindowServer seq=2674 reproducer (clear_u -> inline shadow_up b2t_4 -> 2880x1560 clear_u -> MSAA resolve -> clear_u, 8 iters)\n",
                   t1Ok ? "PASS" : "FAIL");
            if (!t1Ok) failed++;
        }

        /* ------------------------------------------------------------------
         * T2: NinpiaFastDrawTag heap-poisoning stress (0xAA poisoned malloc bins)
         * ------------------------------------------------------------------ */
        {
            std::vector<void *> poison;
            poison.reserve(512);
            for (int i = 0; i < 512; ++i) {
                size_t sz = 256u + static_cast<size_t>((i % 32) * 128u);
                void *p = malloc(sz);
                if (p) {
                    memset(p, 0xAA, sz);
                    poison.push_back(p);
                }
            }
            for (void *p : poison) free(p);

            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:64 height:64 mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModeShared;
            id<MTLTexture> rt = [dev newTextureWithDescriptor:td];

            const uint16_t idxData[3] = { 0, 1, 2 };
            id<MTLBuffer> ibuf = [dev newBufferWithBytes:idxData length:sizeof(idxData) options:MTLResourceStorageModeShared];

            bool t2Ok = true;
            for (int cbi = 0; cbi < 16 && t2Ok; ++cbi) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = rt;
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setRenderPipelineState:psoSolid];
                float col[4] = { 0.25f, 0.75f, 0.50f, 1.0f };
                [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
                for (int d = 0; d < 24; ++d) {
                    if (d & 1) {
                        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                                        indexCount:3
                                         indexType:MTLIndexTypeUInt16
                                       indexBuffer:ibuf
                                 indexBufferOffset:0
                                     instanceCount:1
                                        baseVertex:0
                                      baseInstance:0];
                    } else {
                        [enc drawPrimitives:MTLPrimitiveTypeTriangle
                                vertexStart:0
                                vertexCount:3
                              instanceCount:1
                               baseInstance:0];
                    }
                }
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                if (cb.status != MTLCommandBufferStatusCompleted) {
                    fprintf(stderr, "FAIL T2 cbi=%d: status=%lu err=%s\n",
                            cbi, (unsigned long)cb.status,
                            cb.error ? cb.error.localizedDescription.UTF8String : "(nil)");
                    t2Ok = false;
                }
            }
            const uint32_t px = read_tex_pixel(rt, 32, 32);
            if (t2Ok && !bgra_near(px, 128, 191, 64, 255)) {
                fprintf(stderr, "FAIL T2: pixel=0x%08x\n", px);
                t2Ok = false;
            }
            printf("[%s] T2: NinpiaFastDrawTag 0xAA heap-poisoned 384 alternating indexed/non-indexed draws\n",
                   t2Ok ? "PASS" : "FAIL");
            if (!t2Ok) failed++;
        }

        /* ------------------------------------------------------------------
         * T3: Coalesced CB burst with clear_u + odd-pitch shadow IOSurface
         *     write (shadow_rb) + read (shadow_up)
         * ------------------------------------------------------------------ */
        {
            IOSurfaceRef surfOut = create_odd_pitch_iosurface(48, 48, 192, 0xFF000000u); /* bpr=192 -> shadow */
            MTLTextureDescriptor *outDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                               width:48 height:48 mipmapped:NO];
            outDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> texOut = [dev newTextureWithDescriptor:outDesc iosurface:surfOut plane:0];

            MTLTextureDescriptor *bigDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                               width:512 height:512 mipmapped:NO];
            bigDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            bigDesc.storageMode = MTLStorageModeShared;
            id<MTLTexture> bigRt = [dev newTextureWithDescriptor:bigDesc];

            id<MTLCommandBuffer> cbs[6];
            for (int i = 0; i < 6; ++i) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                /* Clear big RT via clear_u */
                {
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = bigRt;
                    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1 * (i + 1), 0.5, 0.8, 1.0);
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    [enc endEncoding];
                }
                /* Draw solid into odd-pitch shadow IOSurface (requires shadow_rb writeback!) */
                {
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = texOut;
                    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    [enc setRenderPipelineState:psoSolid];
                    float col[4] = { 0.9f, 0.3f, 0.1f, 1.0f };
                    [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [enc endEncoding];
                }
                [cb commit];
                cbs[i] = cb;
            }
            bool t3Ok = true;
            for (int i = 0; i < 6; ++i) {
                [cbs[i] waitUntilCompleted];
                if (cbs[i].status != MTLCommandBufferStatusCompleted) {
                    fprintf(stderr, "FAIL T3 cb[%d] status=%lu\n", i, (unsigned long)cbs[i].status);
                    t3Ok = false;
                }
            }
            uint32_t cpuPx = 0u;
            if (IOSurfaceLock(surfOut, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess) {
                const uint8_t *base = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(surfOut));
                cpuPx = reinterpret_cast<const uint32_t *>(base + 24u * 192u)[24];
                IOSurfaceUnlock(surfOut, kIOSurfaceLockReadOnly, nullptr);
            }
            if (t3Ok && !bgra_near(cpuPx, 26, 77, 230, 255)) {
                fprintf(stderr, "FAIL T3: odd-pitch shadow IOSurface CPU readback=0x%08x (want ~0xFFE64D1A)\n", cpuPx);
                t3Ok = false;
            }
            CFRelease(surfOut);
            printf("[%s] T3: Coalesced 6-CB burst clear_u + odd-pitch shadow_rb writeback (cpuPx=0x%08x)\n",
                   t3Ok ? "PASS" : "FAIL", cpuPx);
            if (!t3Ok) failed++;
        }

        const uint64_t kills1 = read_hang_kills();
        const uint32_t faultSt = read_gcfault_status();
        const bool hwOk = (kills1 == kills0 && faultSt == 0u);
        printf("[%s] T4: GPU health kills=%llu->%llu (delta=%llu) GFXHUB_FAULT=0x%08x\n",
               hwOk ? "PASS" : "FAIL",
               (unsigned long long)kills0, (unsigned long long)kills1,
               (unsigned long long)(kills1 - kills0), faultSt);
        if (!hwOk) failed++;

        printf("=== test_v79_render_shadow_blit_state: %s (failed=%d) ===\n",
               failed == 0 ? "ALL PASS" : "FAILED", failed);
        return failed == 0 ? 0 : 1;
    }
}
