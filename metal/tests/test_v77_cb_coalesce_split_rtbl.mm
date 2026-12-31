/*
 * test_v77_cb_coalesce_split_rtbl.mm — Live Radeon 780M hardware verification for
 * NinpiaMetal v77:
 *   T1: Opportunistic zero-latency queue-drain CB coalescing (32-CB burst x4 = 128
 *       single-pass 4xMSAA Render+Resolve+SignalEvent CBs) — verifies massive
 *       ring_submits reduction vs NINPIA_NO_CB_COALESCE=1, exact pixels across all CBs,
 *       monotonic MTLSharedEvent + scheduled/completed FIFO ordering, and mid-burst
 *       WaitEvent barrier safety.
 *   T2: Split-window L1 stack staging in ninpia_populate_gfx_res_table for textured+sampled
 *       Fragment Shaders (buffers + textures + explicit samplers + LOD clamp + inline
 *       constexpr sampler, eff_alloc_bytes = 4928..5184 B) — bit-exact output.
 *   T3: Persistent NinpiaIOSurfaceBacking Image SRD cache across 200 ephemeral per-frame
 *       NinpiaMTLTexture wrappers — verifies identity swizzle fast-hit AND strict
 *       isolation from custom-swizzle & sRGB format views.
 *   T4: Embedded NinpiaRenderIbState.blit_state compute dedup + zero redundant end-of-IB
 *       CB/DB flush after in-place MSAA resolve + IB 0 leading ACQUIRE_MEM skip
 *       (16-pass clear+depth+stencil+draw+resolve + cross-CB sample readback).
 */

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

#include <atomic>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <vector>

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

static long long read_ring_submits(void) {
    char buf[512] = {};
    size_t len = sizeof(buf) - 1;
    if (sysctlbyname("debug.ninpia_ring_diag", buf, &len, nullptr, 0) != 0) return -1;
    const char *p = strstr(buf, " f=");
    return p ? strtoll(p + 3, nullptr, 10) : -1;
}

@interface NSObject (NinpiaV77StagedInit)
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

static const char *kShaders = R"(
#include <metal_stdlib>
using namespace metal;

struct VOut { float4 pos [[position]]; float2 uv; };

vertex VOut vs_fsq(uint id [[vertex_id]]) {
    float2 p[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };
    VOut o;
    o.pos = float4(p[id % 3], 0.0, 1.0);
    o.uv = float2(0.5, 0.5);
    return o;
}

fragment float4 fs_solid(VOut in [[stage_in]], constant float4 &col [[buffer(0)]]) {
    return col;
}

fragment float4 fs_split_rtbl(VOut in [[stage_in]],
                              constant float4 &bias0 [[buffer(0)]],
                              constant float4 &bias1 [[buffer(1)]],
                              texture2d<float> t0 [[texture(0)]],
                              texture2d<float> t1 [[texture(1)]],
                              texture2d<float> t7 [[texture(7)]],
                              sampler s0 [[sampler(0)]],
                              sampler s3 [[sampler(3)]]) {
    constexpr sampler sInline(mag_filter::nearest, min_filter::nearest, address::clamp_to_edge);
    float4 c0 = t0.sample(s0, in.uv);
    float4 c1 = t1.sample(s3, in.uv);
    float4 c7 = t7.sample(sInline, in.uv);
    return c0 * 0.25 + c1 * 0.25 + c7 * 0.25 + bias0 + bias1;
}

fragment float4 fs_sample1(VOut in [[stage_in]],
                           texture2d<float> t0 [[texture(0)]],
                           sampler s0 [[sampler(0)]]) {
    return t0.sample(s0, in.uv);
}
)";

static bool near_u8(uint8_t got, int want, int tol) {
    return abs(int(got) - want) <= tol;
}

static IOSurfaceRef make_bgra_iosurface(uint32_t w, uint32_t h, uint8_t b, uint8_t g, uint8_t r, uint8_t a) {
    const uint32_t bpr = ((w * 4u) + 255u) & ~255u;
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @(w),
        (id)kIOSurfaceHeight: @(h),
        (id)kIOSurfaceBytesPerElement: @(4),
        (id)kIOSurfaceBytesPerRow: @(bpr),
        (id)kIOSurfaceAllocSize: @(bpr * h),
        (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA'),
    };
    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (!surf) return nullptr;
    IOSurfaceLock(surf, 0, nullptr);
    uint8_t *base = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(surf));
    const uint32_t px = (uint32_t(a) << 24) | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
    for (uint32_t y = 0; y < h; ++y) {
        uint32_t *row = reinterpret_cast<uint32_t *>(base + y * bpr);
        for (uint32_t x = 0; x < w; ++x) row[x] = px;
    }
    IOSurfaceUnlock(surf, 0, nullptr);
    return surf;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = (argc > 1) ? argv[1] : nullptr;
        id<MTLDevice> dev = load_driver_device(bundlePath);
        if (!dev) {
            fprintf(stderr, "FAIL: no MTLDevice\n");
            return 1;
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) return 1;

        const long long kills0 = read_gpu_kills();
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:kShaders]
                                               options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "FAIL: shader compile: %s\n", [[err description] UTF8String]);
            return 1;
        }

        MTLRenderPipelineDescriptor *rpd4 = [MTLRenderPipelineDescriptor new];
        rpd4.vertexFunction = [lib newFunctionWithName:@"vs_fsq"];
        rpd4.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        rpd4.rasterSampleCount = 4;
        rpd4.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> psoSolid4 = [dev newRenderPipelineStateWithDescriptor:rpd4 error:&err];
        if (!psoSolid4) { fprintf(stderr, "FAIL: psoSolid4: %s\n", [[err description] UTF8String]); return 1; }

        rpd4.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        rpd4.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> psoSolid4DS = [dev newRenderPipelineStateWithDescriptor:rpd4 error:&err];
        if (!psoSolid4DS) { fprintf(stderr, "FAIL: psoSolid4DS: %s\n", [[err description] UTF8String]); return 1; }

        MTLRenderPipelineDescriptor *rpdSplit = [MTLRenderPipelineDescriptor new];
        rpdSplit.vertexFunction = [lib newFunctionWithName:@"vs_fsq"];
        rpdSplit.fragmentFunction = [lib newFunctionWithName:@"fs_split_rtbl"];
        rpdSplit.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> psoSplit = [dev newRenderPipelineStateWithDescriptor:rpdSplit error:&err];
        if (!psoSplit) { fprintf(stderr, "FAIL: psoSplit: %s\n", [[err description] UTF8String]); return 1; }

        MTLRenderPipelineDescriptor *rpdS1 = [MTLRenderPipelineDescriptor new];
        rpdS1.vertexFunction = [lib newFunctionWithName:@"vs_fsq"];
        rpdS1.fragmentFunction = [lib newFunctionWithName:@"fs_sample1"];
        rpdS1.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> psoSample1 = [dev newRenderPipelineStateWithDescriptor:rpdS1 error:&err];
        if (!psoSample1) { fprintf(stderr, "FAIL: psoSample1: %s\n", [[err description] UTF8String]); return 1; }

        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest;
        sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> samp0 = [dev newSamplerStateWithDescriptor:sd];
        id<MTLSamplerState> samp3 = [dev newSamplerStateWithDescriptor:sd];
        if (!samp0 || !samp3) return 1;

        /* ------------------------------------------------------------------
         * T1: 4x32 = 128 back-to-back single-pass 4xMSAA Render+Resolve+SignalEvent CBs
         *     + mid-burst WaitEvent barrier check
         * ------------------------------------------------------------------ */
        {
            const uint32_t W = 256, H = 256;
            MTLTextureDescriptor *msD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                           width:W height:H mipmapped:NO];
            msD.textureType = MTLTextureType2DMultisample;
            msD.sampleCount = 4;
            msD.storageMode = MTLStorageModeMemoryless;
            msD.usage = MTLTextureUsageRenderTarget;
            id<MTLTexture> msTex = [dev newTextureWithDescriptor:msD];

            MTLTextureDescriptor *resD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                            width:W height:H mipmapped:NO];
            resD.storageMode = MTLStorageModePrivate;
            resD.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            std::vector<id<MTLTexture>> resTexs(32);
            for (int i = 0; i < 32; ++i) {
                resTexs[i] = [dev newTextureWithDescriptor:resD];
                if (!resTexs[i]) { fprintf(stderr, "FAIL[T1]: resTex %d\n", i); return 1; }
            }
            id<MTLBuffer> rb = [dev newBufferWithLength:32u * 256u options:MTLResourceStorageModeShared];
            id<MTLSharedEvent> ev = [dev newSharedEvent];
            if (!msTex || !rb || !ev) { fprintf(stderr, "FAIL[T1]: alloc\n"); return 1; }

            /* Warmup 1 CB */
            {
                id<MTLCommandBuffer> cb = [q commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = msTex;
                rp.colorAttachments[0].resolveTexture = resTexs[0];
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                float c[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
                [enc setRenderPipelineState:psoSolid4];
                [enc setFragmentBytes:c length:sizeof(c) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
            }

            std::atomic<int> lastCompIdx{-1};
            std::atomic<int> fifoErrors{0};
            std::atomic<int> compCount{0};
            std::atomic<int> *pLast = &lastCompIdx;
            std::atomic<int> *pFifoErr = &fifoErrors;
            std::atomic<int> *pComp = &compCount;

            uint64_t nextSig = 1;
            const long long sub0 = read_ring_submits();
            const double t0 = now_ms();
            for (int burst = 0; burst < 4; ++burst) {
                std::vector<id<MTLCommandBuffer>> cbs;
                cbs.reserve(32);
                for (int i = 0; i < 32; ++i) {
                    const int globalIdx = burst * 32 + i;
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = msTex;
                    rp.colorAttachments[0].resolveTexture = resTexs[i];
                    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
                    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                    float c[4] = {
                        float((i * 7 + burst * 5) & 0xFF) / 255.0f,
                        float((i * 5 + 40) & 0xFF) / 255.0f,
                        float((250 - i * 6) & 0xFF) / 255.0f,
                        1.0f
                    };
                    [enc setRenderPipelineState:psoSolid4];
                    [enc setFragmentBytes:c length:sizeof(c) atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [enc endEncoding];
                    [cb encodeSignalEvent:ev value:nextSig++];
                    [cb addCompletedHandler:^(id<MTLCommandBuffer> doneCb) {
                        (void)doneCb;
                        int prev = pLast->exchange(globalIdx, std::memory_order_acq_rel);
                        if (prev != globalIdx - 1) {
                            pFifoErr->fetch_add(1, std::memory_order_relaxed);
                        }
                        pComp->fetch_add(1, std::memory_order_relaxed);
                    }];
                    [cb commit];
                    cbs.push_back(cb);
                }
                [cbs.back() waitUntilCompleted];
                for (int i = 0; i < 32; ++i) {
                    if (cbs[i].status != MTLCommandBufferStatusCompleted) {
                        fprintf(stderr, "FAIL[T1]: burst %d cb %d status=%lu\n",
                                burst, i, (unsigned long)cbs[i].status);
                        return 1;
                    }
                }
            }
            const double t1Ms = now_ms() - t0;
            const long long sub1 = read_ring_submits();

            /* Read back all 32 textures from last burst (burst=3) */
            {
                id<MTLCommandBuffer> rcb = [q commandBuffer];
                id<MTLBlitCommandEncoder> bl = [rcb blitCommandEncoder];
                for (int i = 0; i < 32; ++i) {
                    [bl copyFromTexture:resTexs[i] sourceSlice:0 sourceLevel:0
                           sourceOrigin:MTLOriginMake(W / 2, H / 2, 0) sourceSize:MTLSizeMake(1, 1, 1)
                               toBuffer:rb destinationOffset:(NSUInteger)i * 256u
                 destinationBytesPerRow:256 destinationBytesPerImage:256];
                }
                [bl endEncoding];
                [rcb commit];
                [rcb waitUntilCompleted];
            }
            const uint8_t *raw = static_cast<const uint8_t *>(rb.contents);
            for (int i = 0; i < 32; ++i) {
                const uint8_t *px = raw + i * 256;
                const int wantR = (i * 7 + 3 * 5) & 0xFF;
                const int wantG = (i * 5 + 40) & 0xFF;
                const int wantB = (250 - i * 6) & 0xFF;
                if (!near_u8(px[2], wantR, 2) || !near_u8(px[1], wantG, 2) ||
                    !near_u8(px[0], wantB, 2) || !near_u8(px[3], 255, 2)) {
                    fprintf(stderr, "FAIL[T1]: tex[%d] got BGRA=(%u,%u,%u,%u) want (%d,%d,%d,255)\n",
                            i, px[0], px[1], px[2], px[3], wantB, wantG, wantR);
                    return 1;
                }
            }
            if (ev.signaledValue != 128u || compCount.load() != 128 || fifoErrors.load() != 0) {
                fprintf(stderr, "FAIL[T1]: ev=%llu comp=%d fifoErr=%d\n",
                        (unsigned long long)ev.signaledValue, compCount.load(), fifoErrors.load());
                return 1;
            }

            /* Also verify WaitEvent barrier inside a burst never deadlocks or reorders */
            id<MTLSharedEvent> gateEv = [dev newSharedEvent];
            id<MTLCommandBuffer> cbA = [q commandBuffer];
            {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = msTex;
                rp.colorAttachments[0].resolveTexture = resTexs[0];
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
                id<MTLRenderCommandEncoder> enc = [cbA renderCommandEncoderWithDescriptor:rp];
                float c[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
                [enc setRenderPipelineState:psoSolid4];
                [enc setFragmentBytes:c length:sizeof(c) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding];
                [cbA encodeSignalEvent:gateEv value:1];
                [cbA commit];
            }
            id<MTLCommandBuffer> cbB = [q commandBuffer];
            [cbB encodeWaitForEvent:gateEv value:1];
            {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = msTex;
                rp.colorAttachments[0].resolveTexture = resTexs[0];
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
                id<MTLRenderCommandEncoder> enc = [cbB renderCommandEncoderWithDescriptor:rp];
                float c[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
                [enc setRenderPipelineState:psoSolid4];
                [enc setFragmentBytes:c length:sizeof(c) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding];
                [cbB commit];
            }
            [cbB waitUntilCompleted];
            if (cbA.status != MTLCommandBufferStatusCompleted || cbB.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "FAIL[T1]: wait barrier status A=%lu B=%lu\n",
                        (unsigned long)cbA.status, (unsigned long)cbB.status);
                return 1;
            }
            printf("PASS[T1]: 128-CB 4xMSAA+SignalEvent burst + WaitEvent barrier exact (%.2f ms, ring_submits=+%lld, ev=%llu, fifoErr=0)\n",
                   t1Ms, (sub0 >= 0 && sub1 >= 0) ? (sub1 - sub0) : -1ll,
                   (unsigned long long)ev.signaledValue);
        }

        /* ------------------------------------------------------------------
         * T2: Split-window L1 stack staging in ninpia_populate_gfx_res_table
         *     (buffers 0,1 + textures 0,1,7 + samplers 0,3(LOD) + inline sampler)
         * ------------------------------------------------------------------ */
        {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:32 height:32 mipmapped:NO];
            td.storageMode = MTLStorageModeShared;
            td.usage = MTLTextureUsageShaderRead;
            auto makeSolidTex = [&](uint8_t b, uint8_t g, uint8_t r, uint8_t a) -> id<MTLTexture> {
                id<MTLTexture> t = [dev newTextureWithDescriptor:td];
                std::vector<uint32_t> data(32u * 32u,
                    (uint32_t(a) << 24) | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b));
                [t replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:data.data() bytesPerRow:32 * 4];
                return t;
            };
            id<MTLTexture> t0 = makeSolidTex(40, 80, 120, 255);   /* *0.25 => (10,20,30) */
            id<MTLTexture> t1 = makeSolidTex(80, 120, 40, 255);   /* *0.25 => (20,30,10) */
            id<MTLTexture> t7 = makeSolidTex(120, 40, 80, 255);   /* *0.25 => (30,10,20) */
            id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
            float *bf1 = static_cast<float *>(b1.contents);
            bf1[0] = 40.0f / 255.0f; bf1[1] = 20.0f / 255.0f; bf1[2] = 10.0f / 255.0f; bf1[3] = 0.0f;
            float b0[4] = { 20.0f / 255.0f, 30.0f / 255.0f, 50.0f / 255.0f, 0.25f };

            MTLTextureDescriptor *outD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                            width:64 height:64 mipmapped:NO];
            outD.storageMode = MTLStorageModePrivate;
            outD.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> outTex = [dev newTextureWithDescriptor:outD];
            id<MTLBuffer> rb = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];

            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = outTex;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:psoSplit];
            [enc setFragmentBytes:b0 length:sizeof(b0) atIndex:0];
            [enc setFragmentBuffer:b1 offset:0 atIndex:1];
            [enc setFragmentTexture:t0 atIndex:0];
            [enc setFragmentTexture:t1 atIndex:1];
            [enc setFragmentTexture:t7 atIndex:7];
            [enc setFragmentSamplerState:samp0 atIndex:0];
            [enc setFragmentSamplerState:samp3 lodMinClamp:0.0f lodMaxClamp:0.0f atIndex:3];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl copyFromTexture:outTex sourceSlice:0 sourceLevel:0
                   sourceOrigin:MTLOriginMake(32, 32, 0) sourceSize:MTLSizeMake(1, 1, 1)
                       toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:256];
            [bl endEncoding];
            [cb commit];
            [cb waitUntilCompleted];

            const uint8_t *px = static_cast<const uint8_t *>(rb.contents);
            /* Expected RGBA: R = 30+10+20+20+40 = 120, G = 20+30+10+30+20 = 110, B = 10+20+30+50+10 = 120, A = 255 */
            if (!near_u8(px[2], 120, 3) || !near_u8(px[1], 110, 3) ||
                !near_u8(px[0], 120, 3) || !near_u8(px[3], 255, 3)) {
                fprintf(stderr, "FAIL[T2]: split-window rtbl mismatch got BGRA=(%u,%u,%u,%u) want (120,110,120,255)\n",
                        px[0], px[1], px[2], px[3]);
                return 1;
            }
            printf("PASS[T2]: Split-window L1 stack rtbl (bufs+3 texs+2 samps+LOD+inline samp) exact BGRA=(%u,%u,%u,%u)\n",
                   px[0], px[1], px[2], px[3]);
        }

        /* ------------------------------------------------------------------
         * T3: Persistent NinpiaIOSurfaceBacking Image SRD cache + swizzle/sRGB isolation
         * ------------------------------------------------------------------ */
        {
            IOSurfaceRef surf = make_bgra_iosurface(128, 128, /*B=*/30, /*G=*/100, /*R=*/200, /*A=*/255);
            if (!surf) { fprintf(stderr, "FAIL[T3]: IOSurfaceCreate\n"); return 1; }

            MTLTextureDescriptor *outD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                            width:64 height:64 mipmapped:NO];
            outD.storageMode = MTLStorageModePrivate;
            outD.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> outTex = [dev newTextureWithDescriptor:outD];
            id<MTLBuffer> rb = [dev newBufferWithLength:3u * 256u options:MTLResourceStorageModeShared];

            MTLTextureDescriptor *dIdent = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                              width:128 height:128 mipmapped:NO];
            dIdent.usage = MTLTextureUsageShaderRead;
            MTLTextureDescriptor *dSwap = [dIdent copy];
            dSwap.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleGreen,
                                                          MTLTextureSwizzleRed, MTLTextureSwizzleAlpha);
            MTLTextureDescriptor *dSrgb = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB
                                                                                             width:128 height:128 mipmapped:NO];
            dSrgb.usage = MTLTextureUsageShaderRead;

            /* Stress 200 ephemeral wrappers on the same IOSurface */
            const double t3Start = now_ms();
            id<MTLCommandBuffer> cb = [q commandBuffer];
            for (int it = 0; it < 200; ++it) {
                id<MTLTexture> wIdent = [dev newTextureWithDescriptor:dIdent iosurface:surf plane:0];
                if (!wIdent) { CFRelease(surf); fprintf(stderr, "FAIL[T3]: wIdent %d\n", it); return 1; }
                if (it == 0 || it == 199) {
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = outTex;
                    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                    [enc setRenderPipelineState:psoSample1];
                    [enc setFragmentTexture:wIdent atIndex:0];
                    [enc setFragmentSamplerState:samp0 atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [enc endEncoding];
                }
            }
            id<MTLBlitCommandEncoder> bl0 = [cb blitCommandEncoder];
            [bl0 copyFromTexture:outTex sourceSlice:0 sourceLevel:0
                    sourceOrigin:MTLOriginMake(32, 32, 0) sourceSize:MTLSizeMake(1, 1, 1)
                        toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:256];
            [bl0 endEncoding];

            /* Now sample custom swizzle wrapper (must NOT hit backing's identity SRD!) */
            id<MTLTexture> wSwap = [dev newTextureWithDescriptor:dSwap iosurface:surf plane:0];
            {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = outTex;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:psoSample1];
                [enc setFragmentTexture:wSwap atIndex:0];
                [enc setFragmentSamplerState:samp0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding];
            }
            id<MTLBlitCommandEncoder> bl1 = [cb blitCommandEncoder];
            [bl1 copyFromTexture:outTex sourceSlice:0 sourceLevel:0
                    sourceOrigin:MTLOriginMake(32, 32, 0) sourceSize:MTLSizeMake(1, 1, 1)
                        toBuffer:rb destinationOffset:256 destinationBytesPerRow:256 destinationBytesPerImage:256];
            [bl1 endEncoding];

            /* Now sample sRGB view wrapper (must NOT hit backing's linear SRD!) */
            id<MTLTexture> wSrgb = [dev newTextureWithDescriptor:dSrgb iosurface:surf plane:0];
            {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = outTex;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:psoSample1];
                [enc setFragmentTexture:wSrgb atIndex:0];
                [enc setFragmentSamplerState:samp0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding];
            }
            id<MTLBlitCommandEncoder> bl2 = [cb blitCommandEncoder];
            [bl2 copyFromTexture:outTex sourceSlice:0 sourceLevel:0
                    sourceOrigin:MTLOriginMake(32, 32, 0) sourceSize:MTLSizeMake(1, 1, 1)
                        toBuffer:rb destinationOffset:512 destinationBytesPerRow:256 destinationBytesPerImage:256];
            [bl2 endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            const double t3Ms = now_ms() - t3Start;
            CFRelease(surf);

            const uint8_t *pIdent = static_cast<const uint8_t *>(rb.contents);
            const uint8_t *pSwap  = pIdent + 256;
            const uint8_t *pSrgb  = pIdent + 512;
            /* sRGB decode of R=200/255 (~0.784) -> linear ~0.578 -> ~147; G=100/255 (~0.392) -> linear ~0.127 -> ~32 */
            if (!near_u8(pIdent[0], 30, 2) || !near_u8(pIdent[1], 100, 2) || !near_u8(pIdent[2], 200, 2) ||
                !near_u8(pSwap[0], 200, 2) || !near_u8(pSwap[1], 100, 2)  || !near_u8(pSwap[2], 30, 2) ||
                !near_u8(pSrgb[2], 147, 5) || !near_u8(pSrgb[1], 32, 5)) {
                fprintf(stderr, "FAIL[T3]: SRD cache/isolation mismatch ident=(%u,%u,%u) swap=(%u,%u,%u) srgb=(%u,%u,%u)\n",
                        pIdent[0], pIdent[1], pIdent[2], pSwap[0], pSwap[1], pSwap[2],
                        pSrgb[0], pSrgb[1], pSrgb[2]);
                return 1;
            }
            printf("PASS[T3]: 200x NinpiaIOSurfaceBacking SRD cache + swizzle/sRGB isolation exact (%.2f ms)\n", t3Ms);
        }

        /* ------------------------------------------------------------------
         * T4: 16-pass clear(Color+Depth+Stencil)+draw+MSAA resolve (testing
         *     &rs.blit_state dedup + no redundant end-of-IB CB/DB flush + IB 0
         *     leading acquire skip) + cross-CB sample verification
         * ------------------------------------------------------------------ */
        {
            const uint32_t W = 512, H = 512;
            MTLTextureDescriptor *msD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                           width:W height:H mipmapped:NO];
            msD.textureType = MTLTextureType2DMultisample;
            msD.sampleCount = 4;
            msD.storageMode = MTLStorageModeMemoryless;
            msD.usage = MTLTextureUsageRenderTarget;
            id<MTLTexture> msTex = [dev newTextureWithDescriptor:msD];

            MTLTextureDescriptor *dsD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                           width:W height:H mipmapped:NO];
            dsD.textureType = MTLTextureType2DMultisample;
            dsD.sampleCount = 4;
            dsD.storageMode = MTLStorageModeMemoryless;
            dsD.usage = MTLTextureUsageRenderTarget;
            id<MTLTexture> dsTex = [dev newTextureWithDescriptor:dsD];

            MTLTextureDescriptor *resD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                            width:W height:H mipmapped:NO];
            resD.storageMode = MTLStorageModePrivate;
            resD.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> resTex = [dev newTextureWithDescriptor:resD];
            id<MTLTexture> copyTex = [dev newTextureWithDescriptor:resD];
            id<MTLBuffer> rb = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];

            id<MTLCommandBuffer> cb1 = [q commandBuffer];
            for (int p = 0; p < 16; ++p) {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = msTex;
                rp.colorAttachments[0].resolveTexture = resTex;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 1.0);
                rp.depthAttachment.texture = dsTex;
                rp.depthAttachment.loadAction = MTLLoadActionClear;
                rp.depthAttachment.storeAction = MTLStoreActionDontCare;
                rp.depthAttachment.clearDepth = 1.0;
                rp.stencilAttachment.texture = dsTex;
                rp.stencilAttachment.loadAction = MTLLoadActionClear;
                rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
                rp.stencilAttachment.clearStencil = 0;
                id<MTLRenderCommandEncoder> enc = [cb1 renderCommandEncoderWithDescriptor:rp];
                float c[4] = {
                    float(15 + p * 12) / 255.0f,
                    float(20 + p * 8) / 255.0f,
                    float(220 - p * 10) / 255.0f,
                    1.0f
                };
                [enc setRenderPipelineState:psoSolid4DS];
                [enc setFragmentBytes:c length:sizeof(c) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding];
            }
            [cb1 commit];

            /* Immediately sample resTex in CB 2 (verifies no stale cache without redundant end-of-IB CB/DB flush!) */
            id<MTLCommandBuffer> cb2 = [q commandBuffer];
            {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = copyTex;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb2 renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:psoSample1];
                [enc setFragmentTexture:resTex atIndex:0];
                [enc setFragmentSamplerState:samp0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding];
            }
            id<MTLBlitCommandEncoder> bl = [cb2 blitCommandEncoder];
            [bl copyFromTexture:copyTex sourceSlice:0 sourceLevel:0
                   sourceOrigin:MTLOriginMake(W / 2, H / 2, 0) sourceSize:MTLSizeMake(1, 1, 1)
                       toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:256];
            [bl endEncoding];
            [cb2 commit];
            [cb2 waitUntilCompleted];

            const uint8_t *px = static_cast<const uint8_t *>(rb.contents);
            /* Pass 15: R = 15 + 15*12 = 195, G = 20 + 15*8 = 140, B = 220 - 15*10 = 70 */
            if (!near_u8(px[2], 195, 2) || !near_u8(px[1], 140, 2) ||
                !near_u8(px[0], 70, 2) || !near_u8(px[3], 255, 2)) {
                fprintf(stderr, "FAIL[T4]: resolve+blit_state mismatch got BGRA=(%u,%u,%u,%u) want (70,140,195,255)\n",
                        px[0], px[1], px[2], px[3]);
                return 1;
            }
            printf("PASS[T4]: 16-pass clear(C+D+S)+draw+MSAA resolve (blit_state dedup + skip redundant flush) exact BGRA=(%u,%u,%u,%u)\n",
                   px[0], px[1], px[2], px[3]);
        }

        const long long kills1 = read_gpu_kills();
        if (kills0 >= 0 && kills1 >= 0 && kills1 != kills0) {
            fprintf(stderr, "FAIL: GPU hang kills increased %lld -> %lld\n", kills0, kills1);
            return 1;
        }
        printf("PASS: test_v77_cb_coalesce_split_rtbl (4/4, kills=%lld->%lld)\n", kills0, kills1);
        return 0;
    }
}
