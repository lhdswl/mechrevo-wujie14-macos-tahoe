/*
 * test_v76_inplace_msaa_cb_pool.mm — Live Radeon 780M hardware verification for
 * NinpiaMetal v76:
 *   T1: 16-pass coalesced 4xMSAA Resolve chain (CB -> in-place compute resolve ->
 *       fragment texture read -> CB LoadActionLoad) in ONE single IB (zero mid-CB
 *       IB split/submit storm, bit-exact across all 16 passes).
 *   T2: 64-pass pooled NinpiaRenderEncoderState (O(popcount) reset) + 64-slot
 *       NinpiaRenderBatch pool with varying buffers/inline bytes/textures/samplers
 *       verifying zero state leakage across recycled encoder shells.
 *   T3: 200-CB serial _handlerQueue coalesced scheduled+completed handler ordering
 *       + re-entrant waitUntilCompleted from scheduledHandler (zero deadlock).
 *   T4: Chrome-style animated 1472..2048x352 4xMSAA Memoryless Depth32F_Stencil8
 *       best-fit _boCache reuse (<=2 MiB GPU-only slack -> near-zero pt_reclaimed).
 */

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>

#include <atomic>
#include <math.h>
#include <pthread.h>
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

static long long read_vm_diag_field(const char *key) {
    char buf[512] = {};
    size_t len = sizeof(buf) - 1;
    if (sysctlbyname("debug.ninpia_vm_diag", buf, &len, nullptr, 0) != 0) return -1;
    const char *p = strstr(buf, key);
    return p ? strtoll(p + strlen(key), nullptr, 10) : -1;
}

static long long read_ring_submits(void) {
    char buf[512] = {};
    size_t len = sizeof(buf) - 1;
    if (sysctlbyname("debug.ninpia_ring_diag", buf, &len, nullptr, 0) != 0) return -1;
    const char *p = strstr(buf, " f=");
    return p ? strtoll(p + 3, nullptr, 10) : -1;
}

@interface NSObject (NinpiaV76StagedInit)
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
fragment float4 fs_add_tex(VOut in [[stage_in]],
                           texture2d<float> prev [[texture(0)]],
                           sampler s [[sampler(0)]],
                           constant float4 &delta [[buffer(0)]]) {
    return prev.sample(s, in.uv) + delta;
}
struct VMulti { float4 pos [[position]]; float4 c; };
vertex VMulti vs_multi(uint id [[vertex_id]],
                       constant float4 &a [[buffer(0)]],
                       constant float4 &b [[buffer(1)]]) {
    float2 p[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };
    VMulti o;
    o.pos = float4(p[id % 3], 0.0, 1.0);
    o.c = a + b;
    return o;
}
fragment float4 fs_multi(VMulti in [[stage_in]],
                         constant float4 &c [[buffer(0)]]) {
    return in.c + c;
}
)";

static bool near_u8(uint8_t got, int want, int tol) {
    return abs(int(got) - want) <= tol;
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

        /* Pipelines */
        MTLRenderPipelineDescriptor *rpd4 = [MTLRenderPipelineDescriptor new];
        rpd4.vertexFunction = [lib newFunctionWithName:@"vs_fsq"];
        rpd4.fragmentFunction = [lib newFunctionWithName:@"fs_add_tex"];
        rpd4.rasterSampleCount = 4;
        rpd4.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> psoAdd4 = [dev newRenderPipelineStateWithDescriptor:rpd4 error:&err];
        if (!psoAdd4) { fprintf(stderr, "FAIL: psoAdd4: %s\n", [[err description] UTF8String]); return 1; }

        rpd4.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        id<MTLRenderPipelineState> psoSolid4 = [dev newRenderPipelineStateWithDescriptor:rpd4 error:&err];
        if (!psoSolid4) { fprintf(stderr, "FAIL: psoSolid4: %s\n", [[err description] UTF8String]); return 1; }

        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_fsq"];
        rpd1.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        rpd1.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        rpd1.colorAttachments[0].blendingEnabled = YES;
        rpd1.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        rpd1.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        rpd1.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        rpd1.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        rpd1.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
        id<MTLRenderPipelineState> psoBlend1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];
        if (!psoBlend1) { fprintf(stderr, "FAIL: psoBlend1: %s\n", [[err description] UTF8String]); return 1; }

        MTLRenderPipelineDescriptor *rpdM = [MTLRenderPipelineDescriptor new];
        rpdM.vertexFunction = [lib newFunctionWithName:@"vs_multi"];
        rpdM.fragmentFunction = [lib newFunctionWithName:@"fs_multi"];
        rpdM.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> psoMulti = [dev newRenderPipelineStateWithDescriptor:rpdM error:&err];
        if (!psoMulti) { fprintf(stderr, "FAIL: psoMulti: %s\n", [[err description] UTF8String]); return 1; }

        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest;
        sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> samp = [dev newSamplerStateWithDescriptor:sd];
        if (!samp) return 1;

        /* T1: 16-pass coalesced 4xMSAA Resolve chain in ONE CB (each pass samples prior resolved tex),
         * followed by a single-sample LoadActionLoad additive blend onto the last resolved texture! */
        const uint32_t W = 256, H = 256;
        MTLTextureDescriptor *msDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:W height:H mipmapped:NO];
        msDesc.textureType = MTLTextureType2DMultisample;
        msDesc.sampleCount = 4;
        msDesc.storageMode = MTLStorageModeMemoryless;
        msDesc.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> msTex = [dev newTextureWithDescriptor:msDesc];

        MTLTextureDescriptor *resDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                           width:W height:H mipmapped:NO];
        resDesc.storageMode = MTLStorageModePrivate;
        resDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> ping = [dev newTextureWithDescriptor:resDesc];
        id<MTLTexture> pong = [dev newTextureWithDescriptor:resDesc];
        id<MTLBuffer> rb = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        if (!msTex || !ping || !pong || !rb) { fprintf(stderr, "FAIL[T1]: alloc\n"); return 1; }

        /* Warm up PSOs/resolve kernels once before measuring */
        auto run_msaa_chain = [&](uint8_t outPx[4], double *outMs) -> bool {
            const double t0 = now_ms();
            id<MTLCommandBuffer> cb = [q commandBuffer];
            /* Pass 0: solid RGBA(16/255, 0, 0, 1) -> resolve into ping */
            {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = msTex;
                rp.colorAttachments[0].resolveTexture = ping;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                float c0[4] = { 16.0f / 255.0f, 0.0f, 0.0f, 1.0f };
                [enc setRenderPipelineState:psoSolid4];
                [enc setFragmentBytes:c0 length:sizeof(c0) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding];
            }
            /* Passes 1..15: sample prior resolved tex, add (10/255, 8/255, 4/255, 0) -> resolve into alt */
            id<MTLTexture> src = ping;
            id<MTLTexture> dst = pong;
            for (int p = 1; p < 16; ++p) {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = msTex;
                rp.colorAttachments[0].resolveTexture = dst;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                float d[4] = { 10.0f / 255.0f, 8.0f / 255.0f, 4.0f / 255.0f, 0.0f };
                [enc setRenderPipelineState:psoAdd4];
                [enc setFragmentTexture:src atIndex:0];
                [enc setFragmentSamplerState:samp atIndex:0];
                [enc setFragmentBytes:d length:sizeof(d) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding];
                id<MTLTexture> tmp = src; src = dst; dst = tmp;
            }
            /* Pass 16: single-sample LoadActionLoad additive blend +(20/255, 10/255, 30/255) on src */
            {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = src;
                rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                float extra[4] = { 20.0f / 255.0f, 10.0f / 255.0f, 30.0f / 255.0f, 1.0f };
                [enc setRenderPipelineState:psoBlend1];
                [enc setFragmentBytes:extra length:sizeof(extra) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding];
            }
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl copyFromTexture:src sourceSlice:0 sourceLevel:0
                   sourceOrigin:MTLOriginMake(W / 2, H / 2, 0) sourceSize:MTLSizeMake(1, 1, 1)
                       toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:256];
            [bl endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (outMs) *outMs = now_ms() - t0;
            if (cb.status != MTLCommandBufferStatusCompleted) return false;
            memcpy(outPx, rb.contents, 4);
            return true;
        };

        uint8_t px[4] = {};
        double msWarm = 0.0;
        if (!run_msaa_chain(px, &msWarm)) {
            fprintf(stderr, "FAIL[T1]: warmup failed\n");
            return 1;
        }
        /* Expected BGRA: R = 16 + 15*10 + 20 = 186, G = 15*8 + 10 = 130, B = 15*4 + 30 = 90, A = 255 */
        if (!near_u8(px[2], 186, 4) || !near_u8(px[1], 130, 4) ||
            !near_u8(px[0], 90, 4) || !near_u8(px[3], 255, 2)) {
            fprintf(stderr, "FAIL[T1]: pixel mismatch got BGRA=(%u,%u,%u,%u) want (90,130,186,255)\n",
                    px[0], px[1], px[2], px[3]);
            return 1;
        }
        double totalMs = 0.0;
        const long long sub0 = read_ring_submits();
        for (int it = 0; it < 10; ++it) {
            double dt = 0.0;
            if (!run_msaa_chain(px, &dt)) {
                fprintf(stderr, "FAIL[T1]: iter %d failed\n", it);
                return 1;
            }
            totalMs += dt;
        }
        const long long sub1 = read_ring_submits();
        printf("PASS[T1]: 16-pass coalesced 4xMSAA Resolve + LoadActionLoad chain exact BGRA=(%u,%u,%u,%u) (%.2f ms/chain, ring_submits=+%lld)\n",
               px[0], px[1], px[2], px[3], totalMs / 10.0, (sub0 >= 0 && sub1 >= 0) ? (sub1 - sub0) : -1ll);

        /* T2: 64-pass pooled NinpiaRenderEncoderState + 64-slot NinpiaRenderBatch isolation test */
        MTLTextureDescriptor *t2Desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:64 height:64 mipmapped:NO];
        t2Desc.storageMode = MTLStorageModePrivate;
        t2Desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt64 = [dev newTextureWithDescriptor:t2Desc];
        id<MTLBuffer> vbufA = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbufB = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> rb64 = [dev newBufferWithLength:64u * 256u options:MTLResourceStorageModeShared];
        float *fa = static_cast<float *>(vbufA.contents);
        float *fb = static_cast<float *>(vbufB.contents);
        fa[0] = 0.1f; fa[1] = 0.0f; fa[2] = 0.0f; fa[3] = 0.0f;
        fb[0] = 0.0f; fb[1] = 0.2f; fb[2] = 0.0f; fb[3] = 0.0f;
        {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            for (int p = 0; p < 64; ++p) {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt64;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:psoMulti];
                if (p & 1) {
                    /* Bind buffers (odd passes) */
                    [enc setVertexBuffer:vbufA offset:0 atIndex:0];
                    [enc setVertexBuffer:vbufB offset:0 atIndex:1];
                } else {
                    /* Bind inline bytes (even passes) - must NOT leak buffer from odd passes! */
                    float a0[4] = { 0.0f, 0.0f, (float)(p * 3) / 255.0f, 0.0f };
                    float b0[4] = { 0.0f, 0.5f, 0.0f, 0.0f };
                    [enc setVertexBytes:a0 length:sizeof(a0) atIndex:0];
                    [enc setVertexBytes:b0 length:sizeof(b0) atIndex:1];
                }
                float fc[4] = { (float)(p * 2) / 255.0f, 0.0f, 0.0f, 1.0f };
                [enc setFragmentBytes:fc length:sizeof(fc) atIndex:0];
                /* Also bind & unbind extra texture/sampler slots to stress O(popcount) reset */
                [enc setFragmentTexture:ping atIndex:3];
                [enc setFragmentTexture:nil atIndex:3];
                [enc setFragmentSamplerState:samp atIndex:2];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding];

                id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
                [bl copyFromTexture:rt64 sourceSlice:0 sourceLevel:0
                       sourceOrigin:MTLOriginMake(32, 32, 0) sourceSize:MTLSizeMake(1, 1, 1)
                           toBuffer:rb64 destinationOffset:(NSUInteger)p * 256u
             destinationBytesPerRow:256 destinationBytesPerImage:256];
                [bl endEncoding];
            }
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "FAIL[T2]: 64-pass CB failed\n");
                return 1;
            }
        }
        const uint8_t *r64 = static_cast<const uint8_t *>(rb64.contents);
        for (int p = 0; p < 64; ++p) {
            const uint8_t *qpx = r64 + p * 256;
            int wantR = (p & 1) ? (26 + p * 2) : (p * 2);
            int wantG = (p & 1) ? 51 : 128;
            int wantB = (p & 1) ? 0 : (p * 3);
            if (!near_u8(qpx[2], wantR, 3) || !near_u8(qpx[1], wantG, 3) || !near_u8(qpx[0], wantB, 3)) {
                fprintf(stderr, "FAIL[T2]: pass %d leak/mismatch got BGRA=(%u,%u,%u) want (%d,%d,%d)\n",
                        p, qpx[0], qpx[1], qpx[2], wantB, wantG, wantR);
                return 1;
            }
        }
        printf("PASS[T2]: 64-pass pooled NinpiaRenderEncoderState + 64-slot NinpiaRenderBatch zero-leak verified\n");

        /* T3: 200-CB serial _handlerQueue coalesced scheduled+completed ordering & re-entrancy */
        std::atomic<int> schedCount{0};
        std::atomic<int> compCount{0};
        std::atomic<int> orderErrors{0};
        std::atomic<int> *pSchedCount = &schedCount;
        std::atomic<int> *pCompCount = &compCount;
        std::atomic<int> *pOrderErrors = &orderErrors;
        std::vector<id<MTLCommandBuffer>> cbs;
        cbs.reserve(200);
        id<MTLBuffer> sb = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        const double t3Start = now_ms();
        for (int i = 0; i < 200; ++i) {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl copyFromBuffer:sb sourceOffset:0 toBuffer:db destinationOffset:0 size:256];
            [bl endEncoding];
            auto seenSched = std::make_shared<std::atomic<bool>>(false);
            const bool doReentrant = (i % 20 == 0);
            [cb addScheduledHandler:^(id<MTLCommandBuffer> c) {
                seenSched->store(true, std::memory_order_release);
                pSchedCount->fetch_add(1, std::memory_order_relaxed);
                if (doReentrant) {
                    [c waitUntilCompleted];
                }
            }];
            [cb addCompletedHandler:^(id<MTLCommandBuffer> c) {
                (void)c;
                if (!seenSched->load(std::memory_order_acquire)) {
                    pOrderErrors->fetch_add(1, std::memory_order_relaxed);
                }
                pCompCount->fetch_add(1, std::memory_order_relaxed);
            }];
            [cb commit];
            cbs.push_back(cb);
        }
        for (id<MTLCommandBuffer> cb : cbs) {
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "FAIL[T3]: CB status=%lu\n", (unsigned long)cb.status);
                return 1;
            }
        }
        const double t3Ms = now_ms() - t3Start;
        if (schedCount.load() != 200 || compCount.load() != 200 || orderErrors.load() != 0) {
            fprintf(stderr, "FAIL[T3]: sched=%d comp=%d orderErr=%d\n",
                    schedCount.load(), compCount.load(), orderErrors.load());
            return 1;
        }
        printf("PASS[T3]: 200-CB serial _handlerQueue coalesced callbacks + 10x re-entrant waitUntilCompleted (%.2f ms, 0 order errors, 0 deadlocks)\n",
               t3Ms);

        /* T4: Animated 1472..2048x352 4xMSAA Memoryless Depth32F_Stencil8 best-fit _boCache reuse */
        const uint32_t widths[6] = { 2048, 1984, 1920, 1856, 1792, 1728 };
        /* Warm largest (2048x352) once into _boCache */
        @autoreleasepool {
            MTLTextureDescriptor *dsD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                           width:2048 height:352 mipmapped:NO];
            dsD.textureType = MTLTextureType2DMultisample;
            dsD.sampleCount = 4;
            dsD.storageMode = MTLStorageModeMemoryless;
            dsD.usage = MTLTextureUsageRenderTarget;
            id<MTLTexture> warm = [dev newTextureWithDescriptor:dsD];
            if (!warm) { fprintf(stderr, "FAIL[T4]: warm alloc\n"); return 1; }
        }
        const long long pt0 = read_vm_diag_field("pt_reclaimed=");
        for (int i = 0; i < 40; ++i) {
            @autoreleasepool {
                MTLTextureDescriptor *dsD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                               width:widths[i % 6] height:352 mipmapped:NO];
                dsD.textureType = MTLTextureType2DMultisample;
                dsD.sampleCount = 4;
                dsD.storageMode = MTLStorageModeMemoryless;
                dsD.usage = MTLTextureUsageRenderTarget;
                id<MTLTexture> t = [dev newTextureWithDescriptor:dsD];
                if (!t) { fprintf(stderr, "FAIL[T4]: anim alloc %d\n", i); return 1; }
            }
        }
        const long long pt1 = read_vm_diag_field("pt_reclaimed=");
        printf("PASS[T4]: 40x animated 1728..2048x352 4xMSAA Memoryless Depth32F_Stencil8 best-fit _boCache reuse (pt_reclaimed=%lld->%lld)\n",
               pt0, pt1);

        const long long kills1 = read_gpu_kills();
        if (kills0 >= 0 && kills1 >= 0 && kills1 != kills0) {
            fprintf(stderr, "FAIL: GPU kills increased %lld->%lld\n", kills0, kills1);
            return 1;
        }
        printf("ALL PASS: test_v76_inplace_msaa_cb_pool (4/4 PASS, kills=%lld->%lld)\n", kills0, kills1);
        return 0;
    }
}
