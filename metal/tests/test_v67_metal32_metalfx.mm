/*
 * test_v67_metal32_metalfx.mm — Live Radeon 780M verification for NinpiaMetal v67:
 *   T1: MTLDevice.shouldMaximizeConcurrentCompilation & maximumConcurrentCompilationTaskCount
 *   T2: Compressed MTLIOFileHandle across ALL 4 Apple MTLIOCompressionMethods
 *       (Zlib, LZFSE, LZ4, LZBitmap): full load, unaligned cross-chunk partial load,
 *       Private GPU buffer upload, 2D texture load, and corrupt-header rejection
 *   T3: Kernel-backed cross-handle MTLSharedEvent (newSharedEventHandle + newSharedEventWithHandle:,
 *       label preservation, GPU->GPU cross-queue signal/wait, notifyListener, waitUntilSignaledValue)
 *   T4: Live Apple MetalFX SpatialScaler (Perceptual + Linear) 640x360 -> 1280x720 on 780M
 *   T5: Live Apple MetalFX TemporalScaler (RGBA16F + Depth32F + Motion RG16F) 640x360 -> 1280x720 (4 frames)
 */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <Metal/MTLIOCompressor.h>
#import <MetalFX/MetalFX.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <vector>

@interface NSObject (NinpiaV67StagedInit)
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
@end

static id<MTLDevice> load_staged_device(const char *bundlePath) {
    NSBundle *b = [NSBundle bundleWithPath:@(bundlePath)];
    if (!b) return nil;
    NSError *err = nil;
    if (![b loadAndReturnError:&err]) {
        std::fprintf(stderr, "FAIL: NSBundle load failed: %s\n",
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

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <vector>

static int gFails = 0;

static void check(bool cond, const char *msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++gFails;
    }
}

static bool writeCompressedFile(const char *path,
                                MTLIOCompressionMethod method,
                                size_t chunkSize,
                                const uint8_t *data,
                                size_t len) {
    unlink(path);
    MTLIOCompressionContext ctx = MTLIOCreateCompressionContext(path, method, chunkSize);
    if (!ctx) return false;
    MTLIOCompressionContextAppendData(ctx, data, len);
    MTLIOCompressionStatus st = MTLIOFlushAndDestroyCompressionContext(ctx);
    return (st == MTLIOCompressionStatusComplete);
}

static void runT1ConcurrentCompile(id<MTLDevice> dev) {
    dev.shouldMaximizeConcurrentCompilation = NO;
    const NSUInteger baseTasks = dev.maximumConcurrentCompilationTaskCount;
    dev.shouldMaximizeConcurrentCompilation = YES;
    const NSUInteger maxTasks = dev.maximumConcurrentCompilationTaskCount;
    dev.shouldMaximizeConcurrentCompilation = NO;

    std::printf("[T1] ConcurrentCompilation: default=%lu maximize=%lu\n",
                (unsigned long)baseTasks, (unsigned long)maxTasks);
    check(baseTasks >= 2u, "T1: default maximumConcurrentCompilationTaskCount should be >= 2");
    check(maxTasks >= baseTasks && maxTasks >= 4u, "T1: maximized task count should unlock >= 4 cores");
    check(dev.shouldMaximizeConcurrentCompilation == NO, "T1: setter/getter round-trip");
}

static void runT2CompressedMTLIO(id<MTLDevice> dev) {
    NSError *err = nil;
    MTLIOCommandQueueDescriptor *qd = [[MTLIOCommandQueueDescriptor alloc] init];
    qd.type = MTLIOCommandQueueTypeConcurrent;
    qd.priority = MTLIOPriorityNormal;
    id<MTLIOCommandQueue> ioq = [dev newIOCommandQueueWithDescriptor:qd error:&err];
    check(ioq != nil && err == nil, "T2: newIOCommandQueueWithDescriptor");
    if (!ioq) return;

    /* 160 KiB payload spanning 3 x 64 KiB chunks (2 full + 1 partial 32 KiB tail),
     * mixing structured compressible data and high-entropy data. */
    const size_t kTotal = 160u * 1024u;
    std::vector<uint8_t> orig(kTotal);
    for (size_t i = 0; i < kTotal; ++i) {
        if (i < 65536u) {
            orig[i] = static_cast<uint8_t>((i * 29u + (i >> 7)) & 0xFFu);
        } else if (i < 131072u) {
            orig[i] = static_cast<uint8_t>(((i * 1315423911u) >> 16) & 0xFFu);
        } else {
            orig[i] = static_cast<uint8_t>((i ^ 0xA5u) & 0xFFu);
        }
    }

    struct Case { const char *name; MTLIOCompressionMethod method; };
    const Case cases[] = {
        {"Zlib",     MTLIOCompressionMethodZlib},
        {"LZFSE",    MTLIOCompressionMethodLZFSE},
        {"LZ4",      MTLIOCompressionMethodLZ4},
        {"LZBitmap", MTLIOCompressionMethodLZBitmap},
    };

    id<MTLCommandQueue> gpuQ = [dev newCommandQueue];
    for (const auto &c : cases) {
        NSString *path = [NSString stringWithFormat:@"/tmp/ninpia_v67_io_%s_%d.bin", c.name, getpid()];
        const bool okWrite = writeCompressedFile(path.UTF8String, c.method, 65536u, orig.data(), orig.size());
        check(okWrite, "T2: MTLIOCreateCompressionContext write");
        if (!okWrite) continue;

        NSURL *url = [NSURL fileURLWithPath:path];
        err = nil;
        id<MTLIOFileHandle> fh = [dev newIOFileHandleWithURL:url compressionMethod:c.method error:&err];
        check(fh != nil && err == nil, "T2: newIOFileHandleWithURL:compressionMethod:");
        if (fh) {
            /* 2a: Full Shared buffer load */
            id<MTLBuffer> sharedBuf = [dev newBufferWithLength:kTotal options:MTLResourceStorageModeShared];
            id<MTLIOCommandBuffer> cb = [ioq commandBuffer];
            [cb loadBuffer:sharedBuf offset:0 size:kTotal sourceHandle:fh sourceHandleOffset:0];
            [cb commit];
            [cb waitUntilCompleted];
            check(cb.status == MTLIOStatusComplete && cb.error == nil, "T2a: full compressed load status");
            check(std::memcmp(sharedBuf.contents, orig.data(), kTotal) == 0, "T2a: full compressed payload bit-exact");

            /* 2b: Unaligned cross-chunk partial read [61234 .. 135790) spanning chunks 0, 1, 2 into Private buffer */
            const size_t partOff = 61234u;
            const size_t partLen = 74556u;
            id<MTLBuffer> privBuf = [dev newBufferWithLength:partLen options:MTLResourceStorageModePrivate];
            id<MTLBuffer> rbBuf   = [dev newBufferWithLength:partLen options:MTLResourceStorageModeShared];
            id<MTLIOCommandBuffer> cb2 = [ioq commandBuffer];
            [cb2 loadBuffer:privBuf offset:0 size:partLen sourceHandle:fh sourceHandleOffset:partOff];
            [cb2 commit];
            [cb2 waitUntilCompleted];
            check(cb2.status == MTLIOStatusComplete, "T2b: cross-chunk private load status");
            id<MTLCommandBuffer> gcb = [gpuQ commandBuffer];
            id<MTLBlitCommandEncoder> blit = [gcb blitCommandEncoder];
            [blit copyFromBuffer:privBuf sourceOffset:0 toBuffer:rbBuf destinationOffset:0 size:partLen];
            [blit endEncoding];
            [gcb commit];
            [gcb waitUntilCompleted];
            check(std::memcmp(rbBuf.contents, orig.data() + partOff, partLen) == 0,
                  "T2b: cross-chunk private payload bit-exact");

            /* 2c: 2D Texture load from compressed stream (64x64 RGBA8 = 16384 B at offset 4096) */
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                          width:64 height:64 mipmapped:NO];
            td.storageMode = MTLStorageModePrivate;
            td.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            id<MTLIOCommandBuffer> cb3 = [ioq commandBuffer];
            [cb3 loadTexture:tex slice:0 level:0 size:MTLSizeMake(64, 64, 1)
           sourceBytesPerRow:256 sourceBytesPerImage:16384 destinationOrigin:MTLOriginMake(0, 0, 0)
                sourceHandle:fh sourceHandleOffset:4096];
            [cb3 commit];
            [cb3 waitUntilCompleted];
            check(cb3.status == MTLIOStatusComplete, "T2c: compressed texture load status");
            id<MTLBuffer> texRb = [dev newBufferWithLength:16384 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> gcb2 = [gpuQ commandBuffer];
            id<MTLBlitCommandEncoder> blit2 = [gcb2 blitCommandEncoder];
            [blit2 copyFromTexture:tex sourceSlice:0 sourceLevel:0
                      sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(64, 64, 1)
                          toBuffer:texRb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
            [blit2 endEncoding];
            [gcb2 commit];
            [gcb2 waitUntilCompleted];
            check(std::memcmp(texRb.contents, orig.data() + 4096, 16384) == 0,
                  "T2c: compressed texture pixels bit-exact");
        }
        unlink(path.UTF8String);
    }

    /* 2d: Corrupt file must fail cleanly with error */
    NSString *badPath = [NSString stringWithFormat:@"/tmp/ninpia_v67_bad_%d.bin", getpid()];
    const uint8_t junk[32] = {0x12, 0x34, 0x56, 0x78};
    [[NSData dataWithBytes:junk length:sizeof(junk)] writeToFile:badPath atomically:YES];
    err = nil;
    id<MTLIOFileHandle> badFh = [dev newIOFileHandleWithURL:[NSURL fileURLWithPath:badPath]
                                          compressionMethod:MTLIOCompressionMethodLZFSE
                                                      error:&err];
    check(badFh == nil && err != nil, "T2d: corrupt compressed file rejected cleanly");
    unlink(badPath.UTF8String);
    std::printf("[T2] Compressed MTLIOFileHandle (Zlib/LZFSE/LZ4/LZBitmap + cross-chunk Private + Texture): OK\n");
}

static void runT3SharedEventHandle(id<MTLDevice> dev) {
    id<MTLSharedEvent> evA = [dev newSharedEvent];
    evA.label = @"NinpiaV67SharedEvent";
    MTLSharedEventHandle *handle = [evA newSharedEventHandle];
    check(handle != nil, "T3: newSharedEventHandle non-nil");
    check([handle.label isEqualToString:@"NinpiaV67SharedEvent"], "T3: handle label preserved");

    id<MTLSharedEvent> evB = [dev newSharedEventWithHandle:handle];
    check(evB != nil, "T3: newSharedEventWithHandle non-nil");
    check([evB.label isEqualToString:@"NinpiaV67SharedEvent"], "T3: reconstructed event label preserved");
    if (!evB) return;

    /* CPU cross-handle visibility */
    evA.signaledValue = 10;
    check(evB.signaledValue == 10, "T3: CPU signal evA visible on evB");

    /* GPU cross-queue signal on evA -> wait on evB -> compute write -> notifyListener on evA */
    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "kernel void add_one(device uint *buf [[buffer(0)]], uint id [[thread_position_in_grid]]) {\n"
         "    buf[id] = buf[id] + 1u;\n"
         "}\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    id<MTLFunction> fn = [lib newFunctionWithName:@"add_one"];
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
    check(pso != nil, "T3: compute PSO");

    id<MTLBuffer> buf = [dev newBufferWithLength:256 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
    std::memset(buf.contents, 0, 256 * sizeof(uint32_t));

    id<MTLCommandQueue> q1 = [dev newCommandQueue];
    id<MTLCommandQueue> q2 = [dev newCommandQueue];

    dispatch_semaphore_t notifySem = dispatch_semaphore_create(0);
    __block uint64_t notifiedVal = 0;
    MTLSharedEventListener *listener =
        [[MTLSharedEventListener alloc] initWithDispatchQueue:dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0)];
    [evA notifyListener:listener atValue:22 block:^(id<MTLSharedEvent> ev, uint64_t val) {
        (void)ev;
        notifiedVal = val;
        dispatch_semaphore_signal(notifySem);
    }];

    /* Queue 2 waits for evB==21, increments buffer, signals evB==22 */
    id<MTLCommandBuffer> cb2 = [q2 commandBuffer];
    [cb2 encodeWaitForEvent:evB value:21];
    id<MTLComputeCommandEncoder> ce2 = [cb2 computeCommandEncoder];
    [ce2 setComputePipelineState:pso];
    [ce2 setBuffer:buf offset:0 atIndex:0];
    [ce2 dispatchThreads:MTLSizeMake(256, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [ce2 endEncoding];
    [cb2 encodeSignalEvent:evB value:22];
    [cb2 commit];

    /* Queue 1 increments buffer, signals evA==21 */
    id<MTLCommandBuffer> cb1 = [q1 commandBuffer];
    id<MTLComputeCommandEncoder> ce1 = [cb1 computeCommandEncoder];
    [ce1 setComputePipelineState:pso];
    [ce1 setBuffer:buf offset:0 atIndex:0];
    [ce1 dispatchThreads:MTLSizeMake(256, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [ce1 endEncoding];
    [cb1 encodeSignalEvent:evA value:21];
    [cb1 commit];

    const BOOL waitOk = [evA waitUntilSignaledValue:22 timeoutMS:3000];
    [cb1 waitUntilCompleted];
    [cb2 waitUntilCompleted];
    const long notifyRc = dispatch_semaphore_wait(notifySem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
    check(waitOk == YES, "T3: waitUntilSignaledValue on evA woke by evB GPU signal");
    check(notifyRc == 0 && notifiedVal >= 22, "T3: notifyListener on evA fired by evB GPU signal");
    const uint32_t *out = static_cast<const uint32_t *>(buf.contents);
    bool allTwo = true;
    for (int i = 0; i < 256; ++i) if (out[i] != 2u) { allTwo = false; break; }
    check(allTwo, "T3: ordered cross-handle GPU chain produced 2 in all 256 elements");
    std::printf("[T3] Kernel-backed MTLSharedEventHandle cross-handle GPU sync & notify: OK\n");
}

static void runT4MetalFXSpatial(id<MTLDevice> dev) {
    check([MTLFXSpatialScalerDescriptor supportsDevice:dev], "T4: MetalFX Spatial supportsDevice");
    const NSUInteger inW = 640, inH = 360, outW = 1280, outH = 720;

    MTLFXSpatialScalerDescriptor *desc = [[MTLFXSpatialScalerDescriptor alloc] init];
    desc.inputWidth = inW;
    desc.inputHeight = inH;
    desc.outputWidth = outW;
    desc.outputHeight = outH;
    desc.colorTextureFormat = MTLPixelFormatBGRA8Unorm;
    desc.outputTextureFormat = MTLPixelFormatBGRA8Unorm;
    desc.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;

    id<MTLFXSpatialScaler> scaler = [desc newSpatialScalerWithDevice:dev];
    check(scaler != nil, "T4: newSpatialScalerWithDevice");
    if (!scaler) return;

    MTLTextureDescriptor *inTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                    width:inW height:inH mipmapped:NO];
    inTd.usage = scaler.colorTextureUsage | MTLTextureUsageShaderRead;
    inTd.storageMode = MTLStorageModeManaged;
    id<MTLTexture> inTex = [dev newTextureWithDescriptor:inTd];

    std::vector<uint8_t> inPx(inW * inH * 4u);
    for (NSUInteger y = 0; y < inH; ++y) {
        for (NSUInteger x = 0; x < inW; ++x) {
            const size_t idx = (y * inW + x) * 4u;
            inPx[idx + 0] = static_cast<uint8_t>((y * 255u) / (inH - 1u)); /* B */
            inPx[idx + 1] = static_cast<uint8_t>(((x + y) & 32u) ? 200u : 40u); /* G checker */
            inPx[idx + 2] = static_cast<uint8_t>((x * 255u) / (inW - 1u)); /* R */
            inPx[idx + 3] = 255u;
        }
    }
    [inTex replaceRegion:MTLRegionMake2D(0, 0, inW, inH) mipmapLevel:0 withBytes:inPx.data() bytesPerRow:inW * 4u];

    MTLTextureDescriptor *outTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                     width:outW height:outH mipmapped:NO];
    outTd.usage = scaler.outputTextureUsage | MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
    outTd.storageMode = MTLStorageModePrivate;
    id<MTLTexture> outTex = [dev newTextureWithDescriptor:outTd];

    id<MTLCommandQueue> q = [dev newCommandQueue];
    scaler.colorTexture = inTex;
    scaler.outputTexture = outTex;

    /* Warmup + timed pass */
    CFAbsoluteTime t0 = 0.0;
    for (int iter = 0; iter < 3; ++iter) {
        if (iter == 2) t0 = CFAbsoluteTimeGetCurrent();
        id<MTLCommandBuffer> cb = [q commandBuffer];
        [scaler encodeToCommandBuffer:cb];
        [cb commit];
        [cb waitUntilCompleted];
        check(cb.status == MTLCommandBufferStatusCompleted, "T4: MetalFX Spatial CB completed");
    }
    const double ms = (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;

    id<MTLBuffer> rb = [dev newBufferWithLength:outW * outH * 4u options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> gcb = [q commandBuffer];
    id<MTLBlitCommandEncoder> blit = [gcb blitCommandEncoder];
    [blit copyFromTexture:outTex sourceSlice:0 sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(outW, outH, 1)
                 toBuffer:rb destinationOffset:0 destinationBytesPerRow:outW * 4u destinationBytesPerImage:outW * outH * 4u];
    [blit endEncoding];
    [gcb commit];
    [gcb waitUntilCompleted];

    const uint8_t *px = static_cast<const uint8_t *>(rb.contents);
    /* Verify top-left is low R/B, bottom-right is high R/B (real upscaled gradient, not blank/black) */
    const size_t tl = (16 * outW + 16) * 4u;
    const size_t br = ((outH - 16) * outW + (outW - 16)) * 4u;
    check(px[tl + 2] < 32 && px[tl + 0] < 32, "T4: top-left gradient low R/B");
    check(px[br + 2] > 220 && px[br + 0] > 220, "T4: bottom-right gradient high R/B");
    std::printf("[T4] MetalFX SpatialScaler 640x360->1280x720: %.2f ms (TL R=%u B=%u, BR R=%u B=%u)\n",
                ms, px[tl + 2], px[tl + 0], px[br + 2], px[br + 0]);
}

static void runT5MetalFXTemporal(id<MTLDevice> dev) {
    check([MTLFXTemporalScalerDescriptor supportsDevice:dev], "T5: MetalFX Temporal supportsDevice");
    const NSUInteger inW = 640, inH = 360, outW = 1280, outH = 720;

    MTLFXTemporalScalerDescriptor *desc = [[MTLFXTemporalScalerDescriptor alloc] init];
    desc.inputWidth = inW;
    desc.inputHeight = inH;
    desc.outputWidth = outW;
    desc.outputHeight = outH;
    desc.colorTextureFormat = MTLPixelFormatRGBA16Float;
    desc.depthTextureFormat = MTLPixelFormatDepth32Float;
    desc.motionTextureFormat = MTLPixelFormatRG16Float;
    desc.outputTextureFormat = MTLPixelFormatRGBA16Float;
    desc.autoExposureEnabled = NO;

    id<MTLFXTemporalScaler> scaler = [desc newTemporalScalerWithDevice:dev];
    check(scaler != nil, "T5: newTemporalScalerWithDevice");
    if (!scaler) return;

    auto makeTex = [&](MTLPixelFormat fmt, NSUInteger w, NSUInteger h, MTLTextureUsage u, MTLStorageMode sm) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
        td.usage = u;
        td.storageMode = sm;
        return [dev newTextureWithDescriptor:td];
    };

    id<MTLTexture> colorTex  = makeTex(MTLPixelFormatRGBA16Float, inW, inH,
                                       scaler.colorTextureUsage | MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget,
                                       MTLStorageModePrivate);
    id<MTLTexture> depthTex  = makeTex(MTLPixelFormatDepth32Float, inW, inH,
                                       scaler.depthTextureUsage | MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget,
                                       MTLStorageModePrivate);
    id<MTLTexture> motionTex = makeTex(MTLPixelFormatRG16Float, inW, inH,
                                       scaler.motionTextureUsage | MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget,
                                       MTLStorageModePrivate);
    id<MTLTexture> outTex    = makeTex(MTLPixelFormatRGBA16Float, outW, outH,
                                       scaler.outputTextureUsage | MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead,
                                       MTLStorageModePrivate);

    /* Fill color/depth/motion cleanly on GPU */
    NSString *fillSrc =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct VOut { float4 pos [[position]]; float2 uv; };\n"
         "vertex VOut vs_quad(uint vid [[vertex_id]]) {\n"
         "    float2 p = float2((vid & 1u) ? 3.0f : -1.0f, (vid & 2u) ? 3.0f : -1.0f);\n"
         "    VOut o; o.pos = float4(p, 0.5f, 1.0f); o.uv = p * 0.5f + 0.5f; return o;\n"
         "}\n"
         "fragment half4 fs_color(VOut in [[stage_in]]) {\n"
         "    return half4(half(in.uv.x), half(in.uv.y), half(0.5h), half(1.0h));\n"
         "}\n"
         "fragment half2 fs_motion(VOut in [[stage_in]]) { return half2(0.0h, 0.0h); }\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:fillSrc options:nil error:&err];
    MTLRenderPipelineDescriptor *cPd = [[MTLRenderPipelineDescriptor alloc] init];
    cPd.vertexFunction = [lib newFunctionWithName:@"vs_quad"];
    cPd.fragmentFunction = [lib newFunctionWithName:@"fs_color"];
    cPd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
    cPd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    id<MTLRenderPipelineState> colorPso = [dev newRenderPipelineStateWithDescriptor:cPd error:&err];
    MTLRenderPipelineDescriptor *mPd = [[MTLRenderPipelineDescriptor alloc] init];
    mPd.vertexFunction = [lib newFunctionWithName:@"vs_quad"];
    mPd.fragmentFunction = [lib newFunctionWithName:@"fs_motion"];
    mPd.colorAttachments[0].pixelFormat = MTLPixelFormatRG16Float;
    id<MTLRenderPipelineState> motionPso = [dev newRenderPipelineStateWithDescriptor:mPd error:&err];
    check(colorPso != nil && motionPso != nil, "T5: input fill PSOs");

    id<MTLCommandQueue> q = [dev newCommandQueue];
    {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = colorTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = depthTex;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.clearDepth = 0.5;
        rp.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:colorPso];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];

        MTLRenderPassDescriptor *mrp = [MTLRenderPassDescriptor renderPassDescriptor];
        mrp.colorAttachments[0].texture = motionTex;
        mrp.colorAttachments[0].loadAction = MTLLoadActionClear;
        mrp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> mre = [cb renderCommandEncoderWithDescriptor:mrp];
        [mre setRenderPipelineState:motionPso];
        [mre drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [mre endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
    }

    scaler.colorTexture = colorTex;
    scaler.depthTexture = depthTex;
    scaler.motionTexture = motionTex;
    scaler.outputTexture = outTex;
    scaler.motionVectorScaleX = 1.0f;
    scaler.motionVectorScaleY = 1.0f;
    scaler.preExposure = 1.0f;

    const float jx[4] = {-0.25f, 0.25f, -0.25f, 0.25f};
    const float jy[4] = {-0.25f, 0.25f, 0.25f, -0.25f};
    CFAbsoluteTime t0 = 0.0;
    for (int f = 0; f < 4; ++f) {
        if (f == 3) t0 = CFAbsoluteTimeGetCurrent();
        scaler.reset = (f == 0);
        scaler.jitterOffsetX = jx[f];
        scaler.jitterOffsetY = jy[f];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        [scaler encodeToCommandBuffer:cb];
        [cb commit];
        [cb waitUntilCompleted];
        check(cb.status == MTLCommandBufferStatusCompleted, "T5: MetalFX Temporal frame completed");
    }
    const double ms = (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;

    id<MTLBuffer> rb = [dev newBufferWithLength:outW * outH * 8u options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> gcb = [q commandBuffer];
    id<MTLBlitCommandEncoder> blit = [gcb blitCommandEncoder];
    [blit copyFromTexture:outTex sourceSlice:0 sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(outW, outH, 1)
                 toBuffer:rb destinationOffset:0 destinationBytesPerRow:outW * 8u destinationBytesPerImage:outW * outH * 8u];
    [blit endEncoding];
    [gcb commit];
    [gcb waitUntilCompleted];

    const __fp16 *hf = static_cast<const __fp16 *>(rb.contents);
    int nanCount = 0;
    float centerR = static_cast<float>(hf[((outH / 2) * outW + (outW / 2)) * 4u + 0]);
    float centerG = static_cast<float>(hf[((outH / 2) * outW + (outW / 2)) * 4u + 1]);
    for (size_t i = 0; i < outW * outH * 4u; i += 97u) {
        float v = static_cast<float>(hf[i]);
        if (!std::isfinite(v)) ++nanCount;
    }
    check(nanCount == 0, "T5: MetalFX Temporal output has 0 NaN/Inf");
    check(centerR > 0.2f && centerR < 0.8f && centerG > 0.2f && centerG < 0.8f,
          "T5: MetalFX Temporal center gradient in expected [0.2, 0.8]");
    std::printf("[T5] MetalFX TemporalScaler 640x360->1280x720 (4f): %.2f ms (center RG=%.3f,%.3f nan=%d)\n",
                ms, centerR, centerG, nanCount);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = (argc > 1) ? argv[1] : "build/NinpiaNativeMTLDriver.bundle";
        id<MTLDevice> dev = nil;
        if (std::strcmp(bundlePath, "--system") == 0) {
            dev = MTLCreateSystemDefaultDevice();
        } else {
            dev = load_staged_device(bundlePath);
        }
        if (!dev) {
            std::fprintf(stderr, "FAIL: failed to acquire MTLDevice (%s)\n", bundlePath);
            return 1;
        }
        std::printf("=== NinpiaMetal v67 Live Verification on %s (%s) ===\n",
                    dev.name.UTF8String, bundlePath);
        runT1ConcurrentCompile(dev);
        runT2CompressedMTLIO(dev);
        runT3SharedEventHandle(dev);
        runT4MetalFXSpatial(dev);
        runT5MetalFXTemporal(dev);
        if (gFails > 0) {
            std::fprintf(stderr, "FAILED: %d checks failed\n", gFails);
            return 1;
        }
        std::printf("PASS: test_v67_metal32_metalfx (5/5 PASS)\n");
        return 0;
    }
}
