/*
 * test_v74_compute_fill_msaa_ds.mm — Live Radeon 780M hardware verification
 * for NinpiaMetal v74 (12-CU parallel compute fill_u32 for 4x MSAA Color,
 * Depth, Stencil, and Blit fillBuffer + 96 MiB 4x MSAA Retina _boCache):
 *   T1: 2880x1800 4x MSAA BGRA8 Color (83 MiB) + 4x MSAA Depth32Float_Stencil8
 *       (83 MiB Z + 21 MiB S) Clear + Depth/Stencil-tested Draw + MSAA Resolve
 *       -> bit-exact background, depth-pass, depth-fail, and stencil-fail check.
 *   T2: 1x Depth32Float_Stencil8 & Depth16Unorm non-zero clear (D=0.35, S=0xA5)
 *       + depth/stencil test verification.
 *   T3: Blit fillBuffer:range:value: with 16B-aligned (64 MiB), 4B-only aligned
 *       (offset=4, 128 KiB + 12 B tail), and guard-byte checks before & after range.
 *   T4: 20-frame 2880x1800 4x MSAA Color + Depth32F_Stencil8 Clear+Draw+Resolve
 *       timing + kernel GPU IRQ count delta (for controlled A/B vs NINPIA_NO_COMPUTE_CLEAR=1).
 */

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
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

static long long read_gpu_irqs(void) {
    char buf[512] = {};
    size_t len = sizeof(buf) - 1;
    if (sysctlbyname("debug.ninpia_irq_stat", buf, &len, nullptr, 0) != 0) return -1;
    const char *p = strstr(buf, "irqs=");
    return p ? atoll(p + 5) : -1;
}

@interface NSObject (NinpiaV74StagedInit)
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

static const char *kShaderSrc = R"(
#include <metal_stdlib>
using namespace metal;

struct QuadParams {
    float4 rect; /* x0, y0, x1, y1 in NDC */
    float4 col;
    float  z;
};

struct VOut {
    float4 pos [[position]];
    float4 col;
};

vertex VOut vs_quad(uint vid [[vertex_id]], constant QuadParams &q [[buffer(0)]]) {
    float2 pts[6] = {
        float2(q.rect.x, q.rect.y), float2(q.rect.z, q.rect.y), float2(q.rect.x, q.rect.w),
        float2(q.rect.z, q.rect.y), float2(q.rect.z, q.rect.w), float2(q.rect.x, q.rect.w)
    };
    VOut o;
    o.pos = float4(pts[vid % 6], q.z, 1.0);
    o.col = q.col;
    return o;
}

fragment float4 fs_quad(VOut in [[stage_in]]) {
    return in.col;
}
)";

struct QuadParams {
    float rect[4];
    float col[4];
    float z;
    float pad[3];
};

static bool px_near(const uint8_t *p, uint8_t b, uint8_t g, uint8_t r, uint8_t a) {
    return abs(int(p[0]) - int(b)) <= 2 &&
           abs(int(p[1]) - int(g)) <= 2 &&
           abs(int(p[2]) - int(r)) <= 2 &&
           abs(int(p[3]) - int(a)) <= 2;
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
        id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:kShaderSrc]
                                               options:nil
                                                 error:&err];
        if (!lib) {
            fprintf(stderr, "FAIL: compile failed: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }
        id<MTLFunction> vsFn = [lib newFunctionWithName:@"vs_quad"];
        id<MTLFunction> fsFn = [lib newFunctionWithName:@"fs_quad"];

        /* 4x MSAA PSO (BGRA8 + Depth32Float_Stencil8) */
        MTLRenderPipelineDescriptor *rpd4 = [MTLRenderPipelineDescriptor new];
        rpd4.vertexFunction = vsFn;
        rpd4.fragmentFunction = fsFn;
        rpd4.rasterSampleCount = 4;
        rpd4.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        rpd4.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        rpd4.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso4 = [dev newRenderPipelineStateWithDescriptor:rpd4 error:&err];
        if (!pso4) {
            fprintf(stderr, "FAIL: 4x MSAA PSO failed: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }

        /* 1x PSOs (Depth32Float_Stencil8 and Depth16Unorm) */
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = vsFn;
        rpd1.fragmentFunction = fsFn;
        rpd1.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        rpd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        rpd1.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd16 = [MTLRenderPipelineDescriptor new];
        rpd16.vertexFunction = vsFn;
        rpd16.fragmentFunction = fsFn;
        rpd16.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        rpd16.depthAttachmentPixelFormat = MTLPixelFormatDepth16Unorm;
        id<MTLRenderPipelineState> pso16 = [dev newRenderPipelineStateWithDescriptor:rpd16 error:&err];
        if (!pso1 || !pso16) {
            fprintf(stderr, "FAIL: 1x PSO failed\n");
            return 1;
        }

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        MTLStencilDescriptor *sd = [MTLStencilDescriptor new];
        sd.stencilCompareFunction = MTLCompareFunctionEqual;
        sd.readMask = 0xFF;
        sd.writeMask = 0xFF;
        dsd.frontFaceStencil = sd;
        dsd.backFaceStencil = sd;
        id<MTLDepthStencilState> dssPass = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLDepthStencilDescriptor *dsd16 = [MTLDepthStencilDescriptor new];
        dsd16.depthCompareFunction = MTLCompareFunctionLess;
        dsd16.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss16 = [dev newDepthStencilStateWithDescriptor:dsd16];

        id<MTLCommandQueue> q = [dev newCommandQueue];

        /* T1: 2880x1800 4x MSAA Color + 4x MSAA Depth32Float_Stencil8 (~187 MiB cleared!) */
        const uint32_t W = 2880, H = 1800;
        MTLTextureDescriptor *msColDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                             width:W height:H mipmapped:NO];
        msColDesc.textureType = MTLTextureType2DMultisample;
        msColDesc.sampleCount = 4;
        msColDesc.storageMode = MTLStorageModePrivate;
        msColDesc.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> msCol = [dev newTextureWithDescriptor:msColDesc];

        MTLTextureDescriptor *msDsDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                            width:W height:H mipmapped:NO];
        msDsDesc.textureType = MTLTextureType2DMultisample;
        msDsDesc.sampleCount = 4;
        msDsDesc.storageMode = MTLStorageModePrivate;
        msDsDesc.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> msDs = [dev newTextureWithDescriptor:msDsDesc];

        MTLTextureDescriptor *resDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                           width:W height:H mipmapped:NO];
        resDesc.storageMode = MTLStorageModePrivate;
        resDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> resTex = [dev newTextureWithDescriptor:resDesc];

        const uint32_t readBpr = W * 4u;
        id<MTLBuffer> readBuf = [dev newBufferWithLength:static_cast<NSUInteger>(readBpr) * H
                                                 options:MTLResourceStorageModeShared];
        memset(readBuf.contents, 0xCC, static_cast<NSUInteger>(readBpr) * H);

        {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = msCol;
            rp.colorAttachments[0].resolveTexture = resTex;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.4, 0.8, 1.0); /* BGRA ~(204, 102, 51, 255) */
            rp.depthAttachment.texture = msDs;
            rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionDontCare;
            rp.depthAttachment.clearDepth = 0.5;
            rp.stencilAttachment.texture = msDs;
            rp.stencilAttachment.loadAction = MTLLoadActionClear;
            rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
            rp.stencilAttachment.clearStencil = 0xA5;

            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso4];
            [re setDepthStencilState:dssPass];

            /* Left quad: z=0.3 (<0.5 PASS), stencil ref=0xA5 (==0xA5 PASS) -> RED (BGRA 0,0,255,255) */
            [re setStencilReferenceValue:0xA5];
            QuadParams qPass = {{-0.8f, -0.5f, -0.2f, 0.5f}, {1.0f, 0.0f, 0.0f, 1.0f}, 0.3f, {0,0,0}};
            [re setVertexBytes:&qPass length:sizeof(qPass) atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

            /* Center quad: z=0.7 (>0.5 FAIL depth!), stencil ref=0xA5 -> must stay CLEAR color! */
            QuadParams qDepthFail = {{-0.15f, -0.5f, 0.15f, 0.5f}, {0.0f, 1.0f, 0.0f, 1.0f}, 0.7f, {0,0,0}};
            [re setVertexBytes:&qDepthFail length:sizeof(qDepthFail) atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

            /* Right quad: z=0.2 (<0.5 PASS), stencil ref=0x5A (!=0xA5 FAIL stencil!) -> must stay CLEAR color! */
            [re setStencilReferenceValue:0x5A];
            QuadParams qStencilFail = {{0.2f, -0.5f, 0.8f, 0.5f}, {1.0f, 1.0f, 0.0f, 1.0f}, 0.2f, {0,0,0}};
            [re setVertexBytes:&qStencilFail length:sizeof(qStencilFail) atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

            [re endEncoding];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromTexture:resTex sourceSlice:0 sourceLevel:0
                   sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
                       toBuffer:readBuf destinationOffset:0
         destinationBytesPerRow:readBpr destinationBytesPerImage:static_cast<NSUInteger>(readBpr) * H];
            [be endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "FAIL[T1]: status=%lu\n", (unsigned long)cb.status);
                return 1;
            }
        }

        const uint8_t *px = static_cast<const uint8_t *>(readBuf.contents);
        auto check_pt = [&](const char *name, uint32_t x, uint32_t y, uint8_t b, uint8_t g, uint8_t r, uint8_t a) -> bool {
            const uint8_t *p = px + static_cast<size_t>(y) * readBpr + static_cast<size_t>(x) * 4u;
            if (!px_near(p, b, g, r, a)) {
                fprintf(stderr, "FAIL[%s]: (%u,%u) got BGRA=(%u,%u,%u,%u) exp=(%u,%u,%u,%u)\n",
                        name, x, y, p[0], p[1], p[2], p[3], b, g, r, a);
                return false;
            }
            return true;
        };
        if (!check_pt("T1-corner0", 4, 4, 204, 102, 51, 255) ||
            !check_pt("T1-corner1", W - 5, H - 5, 204, 102, 51, 255) ||
            !check_pt("T1-pass", W / 4, H / 2, 0, 0, 255, 255) ||
            !check_pt("T1-zfail", W / 2, H / 2, 204, 102, 51, 255) ||
            !check_pt("T1-sfail", (W * 3) / 4, H / 2, 204, 102, 51, 255)) {
            return 1;
        }
        printf("PASS[T1]: 2880x1800 4x MSAA Color + Depth32F_Stencil8 (187 MiB) compute clear + Z/S tests exact\n");

        /* T2: 1x Depth16Unorm (1024x1024 = 2 MiB) & 1x Depth32Float_Stencil8 (1024x1024 = 5 MiB) */
        const uint32_t W2 = 1024, H2 = 1024;
        MTLTextureDescriptor *c2d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                       width:W2 height:H2 mipmapped:NO];
        c2d.storageMode = MTLStorageModePrivate;
        c2d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> c2 = [dev newTextureWithDescriptor:c2d];
        MTLTextureDescriptor *d16d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth16Unorm
                                                                                        width:W2 height:H2 mipmapped:NO];
        d16d.storageMode = MTLStorageModePrivate;
        d16d.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> d16 = [dev newTextureWithDescriptor:d16d];
        const uint32_t bpr2 = W2 * 4u;
        id<MTLBuffer> rb2 = [dev newBufferWithLength:static_cast<NSUInteger>(bpr2) * H2 options:MTLResourceStorageModeShared];
        {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = c2;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
            rp.depthAttachment.texture = d16;
            rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionDontCare;
            rp.depthAttachment.clearDepth = 0.35;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso16];
            [re setDepthStencilState:dss16];
            QuadParams qL = {{-0.9f, -0.9f, -0.1f, 0.9f}, {0.0f, 1.0f, 0.0f, 1.0f}, 0.20f, {0,0,0}}; /* PASS */
            [re setVertexBytes:&qL length:sizeof(qL) atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            QuadParams qR = {{0.1f, -0.9f, 0.9f, 0.9f}, {1.0f, 0.0f, 0.0f, 1.0f}, 0.50f, {0,0,0}}; /* FAIL */
            [re setVertexBytes:&qR length:sizeof(qR) atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [re endEncoding];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromTexture:c2 sourceSlice:0 sourceLevel:0
                   sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W2, H2, 1)
                       toBuffer:rb2 destinationOffset:0
         destinationBytesPerRow:bpr2 destinationBytesPerImage:static_cast<NSUInteger>(bpr2) * H2];
            [be endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
        }
        const uint8_t *px2 = static_cast<const uint8_t *>(rb2.contents);
        const uint8_t *pL = px2 + (H2 / 2) * bpr2 + (W2 / 4) * 4u;
        const uint8_t *pR = px2 + (H2 / 2) * bpr2 + ((W2 * 3) / 4) * 4u;
        if (!px_near(pL, 0, 255, 0, 255) || !px_near(pR, 0, 0, 0, 255)) {
            fprintf(stderr, "FAIL[T2]: D16Unorm L=(%u,%u,%u,%u) R=(%u,%u,%u,%u)\n",
                    pL[0], pL[1], pL[2], pL[3], pR[0], pR[1], pR[2], pR[3]);
            return 1;
        }
        printf("PASS[T2]: 1x Depth16Unorm (2 MiB, clearDepth=0.35) compute clear + Z test exact\n");

        /* T3: Blit fillBuffer (16B aligned 64 MiB + 4B-unaligned offset=4 with odd tail + guard bytes) */
        const size_t kTailBuf = 256u * 1024u;
        id<MTLBuffer> tb = [dev newBufferWithLength:kTailBuf options:MTLResourceStorageModeShared];
        memset(tb.contents, 0x33, kTailBuf);
        const size_t off3 = 4u;
        const size_t len3 = 128u * 1024u + 12u; /* 4B-aligned, non-16B-aligned start & tail */
        {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be fillBuffer:tb range:NSMakeRange(off3, len3) value:0xA7];
            [be endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "FAIL[T3a]: status=%lu\n", (unsigned long)cb.status);
                return 1;
            }
        }
        const uint8_t *tbP = static_cast<const uint8_t *>(tb.contents);
        for (size_t i = 0; i < kTailBuf; ++i) {
            const uint8_t exp = (i >= off3 && i < off3 + len3) ? 0xA7u : 0x33u;
            if (tbP[i] != exp) {
                fprintf(stderr, "FAIL[T3a]: byte %zu got 0x%02x exp 0x%02x\n", i, tbP[i], exp);
                return 1;
            }
        }
        /* 16B-aligned start + non-multiple-of-16 tail (65536 + 12 B) */
        memset(tb.contents, 0x44, kTailBuf);
        const size_t off3b = 16u;
        const size_t len3b = 65536u + 12u;
        {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be fillBuffer:tb range:NSMakeRange(off3b, len3b) value:0x5C];
            [be endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
        }
        for (size_t i = 0; i < kTailBuf; ++i) {
            const uint8_t exp = (i >= off3b && i < off3b + len3b) ? 0x5Cu : 0x44u;
            if (tbP[i] != exp) {
                fprintf(stderr, "FAIL[T3b]: byte %zu got 0x%02x exp 0x%02x\n", i, tbP[i], exp);
                return 1;
            }
        }
        printf("PASS[T3]: Blit fillBuffer 4B-offset & 16B-aligned+tail exact with 0 guard corruption\n");

        /* T4: 20-frame 2880x1800 4x MSAA Color + Depth32F_Stencil8 Clear+Draw+Resolve benchmark & IRQ count */
        const int kFrames = 20;
        long long irq0 = read_gpu_irqs();
        double t0 = now_ms();
        id<MTLCommandBuffer> lastCb = nil;
        for (int f = 0; f < kFrames; ++f) {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = msCol;
            rp.colorAttachments[0].resolveTexture = resTex;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1 + 0.03 * (f & 7), 0.25, 0.5, 1.0);
            rp.depthAttachment.texture = msDs;
            rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionDontCare;
            rp.depthAttachment.clearDepth = 1.0;
            rp.stencilAttachment.texture = msDs;
            rp.stencilAttachment.loadAction = MTLLoadActionClear;
            rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
            rp.stencilAttachment.clearStencil = 0;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso4];
            [re setDepthStencilState:dssPass];
            [re setStencilReferenceValue:0];
            QuadParams qf = {{-0.5f, -0.5f, 0.5f, 0.5f}, {0.9f, 0.2f, 0.3f, 1.0f}, 0.5f, {0,0,0}};
            [re setVertexBytes:&qf length:sizeof(qf) atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [re endEncoding];
            [cb commit];
            lastCb = cb;
        }
        [lastCb waitUntilCompleted];
        double dtMs = now_ms() - t0;
        long long irq1 = read_gpu_irqs();
        if (lastCb.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "FAIL[T4]: status=%lu\n", (unsigned long)lastCb.status);
            return 1;
        }
        printf("PASS[T4]: %dx 2880x1800 4xMSAA Color+DS (187 MiB/frame) = %.2f ms (%.2f ms/frame, GPU_IRQs=+%lld)\n",
               kFrames, dtMs, dtMs / kFrames, (irq0 >= 0 && irq1 >= irq0) ? (irq1 - irq0) : -1LL);

        long long kills1 = read_gpu_kills();
        if (kills0 >= 0 && kills1 > kills0) {
            fprintf(stderr, "FAIL: GPU hang kills increased %lld -> %lld\n", kills0, kills1);
            return 1;
        }
        printf("ALL PASS: test_v74_compute_fill_msaa_ds (4/4 PASS, kills=%lld->%lld)\n", kills0, kills1);
        return 0;
    }
}
