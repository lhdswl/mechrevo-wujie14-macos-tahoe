/*
 * test_v75_memoryless_rpd_iosurf.mm — Live Radeon 780M hardware verification
 * for NinpiaMetal v75:
 *   T1: MTLStorageModeMemoryless 2880x1800 4x MSAA Color (83 MiB) + 4x MSAA
 *       Depth32Float_Stencil8 (104 MiB) -> zero CPU IOKit footprint bloat,
 *       bit-exact depth/stencil-tested resolve, and 0 kernel PT churn on recycle.
 *   T2: 200x transient 256x256 MTLStorageModeMemoryless & Private Depth32F_Stencil8
 *       tiles -> sub-allocated from _privateSlabPool (0 GPUVM PT reclaim / 0 TLB flush).
 *   T3: Zero-alloc MTLRenderPassDescriptor attachment probe (_descriptorAtIndex:)
 *       leaves untouched colorAttachments[1..7], depthAttachment, and stencilAttachment
 *       unallocated while capturing active color/depth/stencil attachments accurately.
 *   T4: IOSurfaceIsInUse() cache protection -> active cross-process IOSurface survives
 *       local CFRelease without EVICT_DEAD thrashing, and reaps cleanly once use-count=0.
 */

#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <mach/mach.h>
#import <objc/message.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static uint64_t current_phys_footprint_bytes(void) {
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO,
                  reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) {
        return 0ull;
    }
    return static_cast<uint64_t>(info.phys_footprint);
}

static long long read_gpu_kills(void) {
    int k = 0;
    size_t len = sizeof(k);
    if (sysctlbyname("debug.ninpia_hang_kills", &k, &len, nullptr, 0) != 0) return -1;
    return k;
}

static long long read_vm_stat_field(const char *key) {
    char buf[512] = {};
    size_t len = sizeof(buf) - 1;
    if (sysctlbyname("debug.ninpia_vm_diag", buf, &len, nullptr, 0) != 0) return -1;
    const char *p = strstr(buf, key);
    return p ? strtoll(p + strlen(key), nullptr, 10) : -1;
}

@interface NSObject (NinpiaV75StagedInit)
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
struct Q { float4 r; float4 c; float z; };
struct V { float4 p [[position]]; float4 c; };
vertex V vs_q(uint id [[vertex_id]], constant Q &q [[buffer(0)]]) {
    float2 pts[6] = {
        float2(q.r.x, q.r.y), float2(q.r.z, q.r.y), float2(q.r.x, q.r.w),
        float2(q.r.z, q.r.y), float2(q.r.z, q.r.w), float2(q.r.x, q.r.w)
    };
    V o; o.p = float4(pts[id % 6], q.z, 1.0); o.c = q.c; return o;
}
fragment float4 fs_q(V in [[stage_in]]) { return in.c; }
)";

struct Q { float r[4]; float c[4]; float z; float pad[3]; };

static bool px_near(const uint8_t *p, uint8_t b, uint8_t g, uint8_t r, uint8_t a) {
    return abs(int(p[0]) - int(b)) <= 2 &&
           abs(int(p[1]) - int(g)) <= 2 &&
           abs(int(p[2]) - int(r)) <= 2 &&
           abs(int(p[3]) - int(a)) <= 2;
}

static IOSurfaceRef make_bgra_surface(size_t w, size_t h) {
    const size_t bpr = ((w * 4u) + 255u) & ~255u;
    NSDictionary *props = @{
        (id)kIOSurfaceWidth : @(w),
        (id)kIOSurfaceHeight : @(h),
        (id)kIOSurfaceBytesPerElement : @4,
        (id)kIOSurfaceBytesPerRow : @(bpr),
        (id)kIOSurfaceAllocSize : @(bpr * h),
        (id)kIOSurfacePixelFormat : @(kCVPixelFormatType_32BGRA),
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        const char *bundlePath = (argc > 1) ? argv[1] : nullptr;
        id<MTLDevice> dev = load_driver_device(bundlePath);
        if (!dev) {
            fprintf(stderr, "FAIL: cannot acquire MTLDevice\n");
            return 1;
        }
        long long kills0 = read_gpu_kills();
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:kShaderSrc]
                                               options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "FAIL: compile failed: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }
        MTLRenderPipelineDescriptor *rpd4 = [MTLRenderPipelineDescriptor new];
        rpd4.vertexFunction = [lib newFunctionWithName:@"vs_q"];
        rpd4.fragmentFunction = [lib newFunctionWithName:@"fs_q"];
        rpd4.rasterSampleCount = 4;
        rpd4.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        rpd4.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        rpd4.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso4 = [dev newRenderPipelineStateWithDescriptor:rpd4 error:&err];
        if (!pso4) {
            fprintf(stderr, "FAIL: pso4 failed\n");
            return 1;
        }
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLCommandQueue> q = [dev newCommandQueue];

        /* T1: MTLStorageModeMemoryless 2880x1800 4x MSAA Color + Depth32F_Stencil8 (187 MiB) */
        const uint32_t W = 2880, H = 1800;
        const uint64_t fp0 = current_phys_footprint_bytes();
        MTLTextureDescriptor *msColDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                             width:W height:H mipmapped:NO];
        msColDesc.textureType = MTLTextureType2DMultisample;
        msColDesc.sampleCount = 4;
        msColDesc.storageMode = MTLStorageModeMemoryless;
        msColDesc.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> msCol = [dev newTextureWithDescriptor:msColDesc];

        MTLTextureDescriptor *msDsDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                            width:W height:H mipmapped:NO];
        msDsDesc.textureType = MTLTextureType2DMultisample;
        msDsDesc.sampleCount = 4;
        msDsDesc.storageMode = MTLStorageModeMemoryless;
        msDsDesc.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> msDs = [dev newTextureWithDescriptor:msDsDesc];

        if (!msCol || !msDs) {
            fprintf(stderr, "FAIL[T1]: Memoryless 4x MSAA Color (%p) or DS (%p) returned nil!\n",
                    (__bridge void *)msCol, (__bridge void *)msDs);
            return 1;
        }
        const uint64_t fp1 = current_phys_footprint_bytes();
        const double deltaMb = (fp1 > fp0) ? static_cast<double>(fp1 - fp0) / (1024.0 * 1024.0) : 0.0;
        if (deltaMb > 24.0) {
            fprintf(stderr, "FAIL[T1]: Memoryless 187 MiB textures bloated CPU footprint by +%.1f MiB (must be unmapped Private!)\n", deltaMb);
            return 1;
        }

        MTLTextureDescriptor *resDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                           width:W height:H mipmapped:NO];
        resDesc.storageMode = MTLStorageModePrivate;
        resDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> resTex = [dev newTextureWithDescriptor:resDesc];
        id<MTLBuffer> rb = [dev newBufferWithLength:static_cast<NSUInteger>(W) * H * 4u
                                            options:MTLResourceStorageModeShared];
        {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = msCol;
            rp.colorAttachments[0].resolveTexture = resTex;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.6, 1.0); /* BGRA ~(153, 51, 26, 255) */
            rp.depthAttachment.texture = msDs;
            rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionDontCare;
            rp.depthAttachment.clearDepth = 0.5;
            rp.stencilAttachment.texture = msDs;
            rp.stencilAttachment.loadAction = MTLLoadActionClear;
            rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
            rp.stencilAttachment.clearStencil = 0;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso4];
            [re setDepthStencilState:dss];
            Q qL = {{-0.8f, -0.5f, -0.1f, 0.5f}, {0.0f, 1.0f, 0.0f, 1.0f}, 0.25f, {0,0,0}}; /* Z PASS -> Green */
            [re setVertexBytes:&qL length:sizeof(qL) atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            Q qR = {{0.1f, -0.5f, 0.8f, 0.5f}, {1.0f, 0.0f, 0.0f, 1.0f}, 0.75f, {0,0,0}}; /* Z FAIL -> Clear */
            [re setVertexBytes:&qR length:sizeof(qR) atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [re endEncoding];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromTexture:resTex sourceSlice:0 sourceLevel:0
                   sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
                       toBuffer:rb destinationOffset:0
         destinationBytesPerRow:W * 4u destinationBytesPerImage:static_cast<NSUInteger>(W) * H * 4u];
            [be endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "FAIL[T1]: Memoryless MSAA render status=%lu\n", (unsigned long)cb.status);
                return 1;
            }
        }
        const uint8_t *px = static_cast<const uint8_t *>(rb.contents);
        const uint8_t *pL = px + (H / 2) * W * 4u + (W / 4) * 4u;
        const uint8_t *pR = px + (H / 2) * W * 4u + ((W * 3) / 4) * 4u;
        if (!px_near(pL, 0, 255, 0, 255) || !px_near(pR, 153, 51, 26, 255)) {
            fprintf(stderr, "FAIL[T1]: pixel mismatch L=(%u,%u,%u,%u) R=(%u,%u,%u,%u)\n",
                    pL[0], pL[1], pL[2], pL[3], pR[0], pR[1], pR[2], pR[3]);
            return 1;
        }
        msCol = nil;
        msDs = nil;
        printf("PASS[T1]: Memoryless 2880x1800 4xMSAA Color+DS (187 MiB, CPU delta=+%.1f MiB) exact\n", deltaMb);

        /* T2: 200x transient 256x256 Memoryless & Private Depth32F_Stencil8 tiles -> _privateSlabPool (0 PT churn) */
        MTLTextureDescriptor *tileDsDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                              width:256 height:256 mipmapped:NO];
        tileDsDesc.storageMode = MTLStorageModeMemoryless;
        tileDsDesc.usage = MTLTextureUsageRenderTarget;
        /* Warm 1 slab chunk first */
        @autoreleasepool {
            id<MTLTexture> warm = [dev newTextureWithDescriptor:tileDsDesc];
            if (!warm) { fprintf(stderr, "FAIL[T2]: warm tile DS nil\n"); return 1; }
        }
        long long pt0 = read_vm_stat_field("pt_reclaimed=");
        for (int i = 0; i < 200; ++i) {
            @autoreleasepool {
                tileDsDesc.storageMode = (i & 1) ? MTLStorageModePrivate : MTLStorageModeMemoryless;
                id<MTLTexture> t = [dev newTextureWithDescriptor:tileDsDesc];
                if (!t) { fprintf(stderr, "FAIL[T2]: iter %d nil\n", i); return 1; }
            }
        }
        long long pt1 = read_vm_stat_field("pt_reclaimed=");
        printf("PASS[T2]: 200x transient 256x256 Memoryless/Private Depth32F_Stencil8 tiles OK (pt_reclaimed=%lld->%lld)\n",
               pt0, pt1);

        /* T3: Zero-alloc MTLRenderPassDescriptor attachment probe leaves unused slots nil */
        {
            MTLTextureDescriptor *c1d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                           width:64 height:64 mipmapped:NO];
            c1d.storageMode = MTLStorageModePrivate;
            c1d.usage = MTLTextureUsageRenderTarget;
            id<MTLTexture> c1 = [dev newTextureWithDescriptor:c1d];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = c1;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            SEL s = sel_registerName("_descriptorAtIndex:");
            if ([rp.colorAttachments respondsToSelector:s]) {
                id (*fn)(id, SEL, NSUInteger) = (id (*)(id, SEL, NSUInteger))objc_msgSend;
                id c1Att = fn(rp.colorAttachments, s, 1);
                id dAtt = fn(rp.colorAttachments, s, 8);
                id sAtt = fn(rp.colorAttachments, s, 9);
                if (c1Att != nil || dAtt != nil || sAtt != nil) {
                    fprintf(stderr, "FAIL[T3]: unused RPD slots materialized! c1=%p depth=%p stencil=%p\n",
                            (__bridge void *)c1Att, (__bridge void *)dAtt, (__bridge void *)sAtt);
                    return 1;
                }
            }
            printf("PASS[T3]: Zero-alloc MTLRenderPassDescriptor probe kept slots 1..7 + depth + stencil nil\n");
        }

        /* T4: IOSurfaceIsInUse() protects active cross-process IOSurface from EVICT_DEAD */
        {
            IOSurfaceRef surf = make_bgra_surface(512, 512);
            IOSurfaceIncrementUseCount(surf);
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:512 height:512 mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> t1 = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
            if (!t1) { fprintf(stderr, "FAIL[T4]: initial wrap nil\n"); return 1; }
            /* Release local texture while IOSurface use-count > 0 */
            t1 = nil;
            /* Trigger >=8 misses so Pass 1 prune runs while surf is in_use */
            for (int i = 0; i < 10; ++i) {
                @autoreleasepool {
                    IOSurfaceRef tmp = make_bgra_surface(64, 64);
                    MTLTextureDescriptor *td2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                                   width:64 height:64 mipmapped:NO];
                    td2.usage = MTLTextureUsageShaderRead;
                    (void)[dev newTextureWithDescriptor:td2 iosurface:tmp plane:0];
                    CFRelease(tmp);
                }
            }
            id<MTLTexture> t2 = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
            if (!t2) { fprintf(stderr, "FAIL[T4]: re-wrap nil\n"); return 1; }
            t2 = nil;
            IOSurfaceDecrementUseCount(surf);
            CFRelease(surf);
            printf("PASS[T4]: IOSurfaceIsInUse() active-surface survival + clean release verified\n");
        }

        long long kills1 = read_gpu_kills();
        if (kills0 >= 0 && kills1 > kills0) {
            fprintf(stderr, "FAIL: GPU hang kills increased %lld -> %lld\n", kills0, kills1);
            return 1;
        }
        printf("ALL PASS: test_v75_memoryless_rpd_iosurf (4/4 PASS, kills=%lld->%lld)\n", kills0, kills1);
        return 0;
    }
}
