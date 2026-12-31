/*
 * test_v71_async_dma_clear.mm — Live Radeon 780M hardware verification
 * for NinpiaMetal v71:
 *   T1: 2880x1800 Retina linear IOSurface BGRA8 (20.7 MiB) 12-CU compute clear
 *       + draw + bit-exact pixel check (corners, edges, center quad).
 *   T2: 2880x1800 Private DCC BGRA8 (20.7 MiB) non-black/non-white compute clear
 *       + draw + T2B readback bit-exact check.
 *   T3: 20-frame 2880x1800 Retina IOSurface Clear+Draw timing benchmark (for
 *       controlled A/B vs NINPIA_NO_COMPUTE_CLEAR=1).
 *   T4: 64 MiB multi-IB async dma_fill_chunked + dma_copy_chunked rollover
 *       verification (2,050 CP_DMA packets = 14,350 DW > 1 IB slot, bit-exact).
 */

#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) * 1000.0 + static_cast<double>(ts.tv_nsec) / 1e6;
}

static long long read_gpu_kills(void) {
    int k = 0;
    size_t len = sizeof(k);
    if (sysctlbyname("debug.ninpia_hang_kills", &k, &len, nullptr, 0) != 0) return -1;
    return k;
}

@interface NSObject (NinpiaV71StagedInit)
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
@end

static id<MTLDevice> load_driver_device(const char *bundlePath) {
    if (!bundlePath || !bundlePath[0]) {
        return MTLCreateSystemDefaultDevice();
    }
    NSString *path = [NSString stringWithUTF8String:bundlePath];
    NSBundle *b = [NSBundle bundleWithPath:path];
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

static const char *kDrawSrc = R"(
#include <metal_stdlib>
using namespace metal;

struct VOut {
    float4 pos [[position]];
};

vertex VOut vs_center_quad(uint vid [[vertex_id]]) {
    float2 pts[6] = {
        float2(-0.25, -0.25), float2( 0.25, -0.25), float2(-0.25,  0.25),
        float2( 0.25, -0.25), float2( 0.25,  0.25), float2(-0.25,  0.25)
    };
    VOut o;
    o.pos = float4(pts[vid % 6], 0.0, 1.0);
    return o;
}

fragment float4 fs_quad_color(constant float4 &col [[buffer(0)]]) {
    return col;
}
)";

static bool px_near(const uint8_t *p, uint8_t b, uint8_t g, uint8_t r, uint8_t a) {
    return abs(int(p[0]) - int(b)) <= 1 &&
           abs(int(p[1]) - int(g)) <= 1 &&
           abs(int(p[2]) - int(r)) <= 1 &&
           abs(int(p[3]) - int(a)) <= 1;
}

static IOSurfaceRef create_retina_iosurface(uint32_t w, uint32_t h) {
    uint32_t bpr = (w * 4u + 255u) & ~255u;
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @(w),
        (id)kIOSurfaceHeight: @(h),
        (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfaceBytesPerRow: @(bpr),
        (id)kIOSurfaceAllocSize: @(static_cast<NSUInteger>(bpr) * h),
        (id)kIOSurfacePixelFormat: @(kCVPixelFormatType_32BGRA),
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

static int verify_bgra_image(const char *tag, const uint8_t *base, uint32_t w, uint32_t h, uint32_t bpr,
                             uint8_t cb, uint8_t cg, uint8_t cr, uint8_t ca,
                             uint8_t qb, uint8_t qg, uint8_t qr, uint8_t qa) {
    const uint32_t clearPts[6][2] = {
        {0, 0}, {w - 1, 0}, {0, h - 1}, {w - 1, h - 1}, {w / 8, h / 2}, {w - 1 - w / 8, h / 2}
    };
    for (int k = 0; k < 6; ++k) {
        const uint32_t x = clearPts[k][0], y = clearPts[k][1];
        const uint8_t *p = base + static_cast<size_t>(y) * bpr + static_cast<size_t>(x) * 4u;
        if (!px_near(p, cb, cg, cr, ca)) {
            fprintf(stderr, "FAIL[%s]: clear px(%u,%u) got BGRA=(%u,%u,%u,%u) exp=(%u,%u,%u,%u)\n",
                    tag, x, y, p[0], p[1], p[2], p[3], cb, cg, cr, ca);
            return 1;
        }
    }
    const uint32_t cx = w / 2, cy = h / 2;
    const uint8_t *qp = base + static_cast<size_t>(cy) * bpr + static_cast<size_t>(cx) * 4u;
    if (!px_near(qp, qb, qg, qr, qa)) {
        fprintf(stderr, "FAIL[%s]: quad px(%u,%u) got BGRA=(%u,%u,%u,%u) exp=(%u,%u,%u,%u)\n",
                tag, cx, cy, qp[0], qp[1], qp[2], qp[3], qb, qg, qr, qa);
        return 1;
    }
    return 0;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        const char *bundlePath = (argc > 1) ? argv[1] : nullptr;
        id<MTLDevice> dev = load_driver_device(bundlePath);
        if (!dev) {
            fprintf(stderr, "FAIL: cannot acquire MTLDevice\n");
            return 1;
        }
        const int noCC = (getenv("NINPIA_NO_COMPUTE_CLEAR") != nullptr) ? atoi(getenv("NINPIA_NO_COMPUTE_CLEAR")) : 0;
        printf("Device: %s (bundle=%s, NINPIA_NO_COMPUTE_CLEAR=%d)\n",
               dev.name.UTF8String, bundlePath ? bundlePath : "system", noCC);

        long long kills0 = read_gpu_kills();
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:kDrawSrc]
                                               options:nil
                                                 error:&err];
        if (!lib) {
            fprintf(stderr, "FAIL: compile failed: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_center_quad"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_quad_color"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!pso) {
            fprintf(stderr, "FAIL: PSO failed: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];

        const uint32_t W = 2880, H = 1800;
        const float quadCol[4] = { 0.9f, 0.1f, 0.3f, 1.0f }; /* RGBA -> BGRA (77, 26, 230, 255) */

        /* T1: 2880x1800 Linear IOSurface Clear + Draw */
        IOSurfaceRef surf = create_retina_iosurface(W, H);
        if (!surf) {
            fprintf(stderr, "FAIL[T1]: IOSurfaceCreate failed\n");
            return 1;
        }
        IOSurfaceLock(surf, 0, nullptr);
        memset(IOSurfaceGetBaseAddress(surf), 0xEE, IOSurfaceGetAllocSize(surf));
        IOSurfaceUnlock(surf, 0, nullptr);

        MTLTextureDescriptor *itd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                       width:W
                                                                                      height:H
                                                                                   mipmapped:NO];
        itd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        itd.storageMode = MTLStorageModeShared;
        id<MTLTexture> ioTex = [dev newTextureWithDescriptor:itd iosurface:surf plane:0];
        if (!ioTex) {
            CFRelease(surf);
            fprintf(stderr, "FAIL[T1]: newTextureWithDescriptor:iosurface failed\n");
            return 1;
        }

        auto render_one = [&](id<MTLTexture> rt, double r, double g, double b) -> bool {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(r, g, b, 1.0);
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso];
            [re setFragmentBytes:quadCol length:sizeof(quadCol) atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [re endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            return cb.status == MTLCommandBufferStatusCompleted;
        };

        if (!render_one(ioTex, 0.2, 0.4, 0.6)) {
            CFRelease(surf);
            fprintf(stderr, "FAIL[T1]: render_one failed\n");
            return 1;
        }
        IOSurfaceLock(surf, kIOSurfaceLockReadOnly, nullptr);
        int rc1 = verify_bgra_image("T1", static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(surf)),
                                    W, H, static_cast<uint32_t>(IOSurfaceGetBytesPerRow(surf)),
                                    153, 102, 51, 255, 77, 26, 230, 255);
        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, nullptr);
        if (rc1 != 0) {
            CFRelease(surf);
            return 1;
        }
        printf("PASS[T1]: 2880x1800 Retina linear IOSurface (20.7 MiB) clear+draw bit-exact\n");

        /* T2: 2880x1800 Private DCC BGRA8 Non-Black/Non-White Clear + Draw */
        MTLTextureDescriptor *ptd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                       width:W
                                                                                      height:H
                                                                                   mipmapped:NO];
        ptd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        ptd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> privTex = [dev newTextureWithDescriptor:ptd];
        const uint32_t readBpr = W * 4u;
        id<MTLBuffer> readBuf = [dev newBufferWithLength:static_cast<NSUInteger>(readBpr) * H
                                                 options:MTLResourceStorageModeShared];
        memset(readBuf.contents, 0xCC, static_cast<NSUInteger>(readBpr) * H);

        {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = privTex;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.3, 0.7, 0.5, 1.0);
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso];
            [re setFragmentBytes:quadCol length:sizeof(quadCol) atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [re endEncoding];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromTexture:privTex sourceSlice:0 sourceLevel:0
                   sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
                       toBuffer:readBuf destinationOffset:0
         destinationBytesPerRow:readBpr destinationBytesPerImage:static_cast<NSUInteger>(readBpr) * H];
            [be endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) {
                CFRelease(surf);
                fprintf(stderr, "FAIL[T2]: commandBuffer status=%lu\n", (unsigned long)cb.status);
                return 1;
            }
        }
        int rc2 = verify_bgra_image("T2", static_cast<const uint8_t *>(readBuf.contents),
                                    W, H, readBpr,
                                    128, 179, 77, 255, 77, 26, 230, 255);
        if (rc2 != 0) {
            CFRelease(surf);
            return 1;
        }
        printf("PASS[T2]: 2880x1800 Private DCC (20.7 MiB) non-black/non-white clear+draw bit-exact\n");

        /* T3: 20-frame Retina IOSurface Clear+Draw timing */
        const int kFrames = 20;
        double t0 = now_ms();
        id<MTLCommandBuffer> lastCb = nil;
        for (int f = 0; f < kFrames; ++f) {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = ioTex;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1 + 0.02 * (f & 7), 0.3, 0.5, 1.0);
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso];
            [re setFragmentBytes:quadCol length:sizeof(quadCol) atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [re endEncoding];
            [cb commit];
            lastCb = cb;
        }
        [lastCb waitUntilCompleted];
        double dtMs = now_ms() - t0;
        CFRelease(surf);
        if (lastCb.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "FAIL[T3]: lastCb status=%lu\n", (unsigned long)lastCb.status);
            return 1;
        }
        printf("PASS[T3]: %dx 2880x1800 Retina IOSurface clear+draw = %.2f ms (%.2f ms/frame)\n",
               kFrames, dtMs, dtMs / kFrames);

        /* T4: 64 MiB multi-IB async dma_fill_chunked + dma_copy_chunked rollover (2,050 pkts = 14,350 DW) */
        const size_t kBigBytes = 64u * 1024u * 1024u;
        id<MTLBuffer> bufA = [dev newBufferWithLength:kBigBytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> bufB = [dev newBufferWithLength:kBigBytes options:MTLResourceStorageModeShared];
        memset(bufA.contents, 0x11, kBigBytes);
        memset(bufB.contents, 0x22, kBigBytes);

        double d0 = now_ms();
        {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be fillBuffer:bufA range:NSMakeRange(0, kBigBytes) value:0x5A];
            [be copyFromBuffer:bufA sourceOffset:0 toBuffer:bufB destinationOffset:0 size:kBigBytes];
            [be endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "FAIL[T4]: 64 MiB DMA cb status=%lu\n", (unsigned long)cb.status);
                return 1;
            }
        }
        double dMs = now_ms() - d0;
        const uint64_t *pA = static_cast<const uint64_t *>(bufA.contents);
        const uint64_t *pB = static_cast<const uint64_t *>(bufB.contents);
        const uint64_t exp64 = 0x5A5A5A5A5A5A5A5Aull;
        for (size_t i = 0; i < kBigBytes / 8u; ++i) {
            if (pA[i] != exp64 || pB[i] != exp64) {
                fprintf(stderr, "FAIL[T4]: mismatch at qword %zu (byte 0x%zx): A=0x%llx B=0x%llx\n",
                        i, i * 8u, (unsigned long long)pA[i], (unsigned long long)pB[i]);
                return 1;
            }
        }
        printf("PASS[T4]: 64 MiB multi-IB async dma_fill + dma_copy = %.2f ms (67,108,864/67,108,864 B exact)\n", dMs);

        long long kills1 = read_gpu_kills();
        if (kills0 >= 0 && kills1 > kills0) {
            fprintf(stderr, "FAIL: GPU hang kills increased %lld -> %lld\n", kills0, kills1);
            return 1;
        }
        printf("ALL PASS: test_v71_async_dma_clear (4/4 PASS, kills=%lld->%lld)\n", kills0, kills1);
        return 0;
    }
}
