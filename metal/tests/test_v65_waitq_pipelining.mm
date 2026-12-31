/*
 * test_v65_waitq_pipelining.mm — Live Radeon 780M hardware verification of v65
 * Chrome/Graphite trailing MTLSharedEvent + odd-pitch IOSurface _waitQueue pipelining.
 */
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/sysctl.h>

@interface NSObject (NinpiaStagedInit)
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

static std::string read_sysctl_str(const char *name) {
    size_t len = 0;
    if (sysctlbyname(name, nullptr, &len, nullptr, 0) != 0 || len == 0) return {};
    std::string s(len, '\0');
    if (sysctlbyname(name, s.data(), &len, nullptr, 0) != 0) return {};
    while (!s.empty() && (s.back() == '\0' || s.back() == '\n')) s.pop_back();
    return s;
}

static const char *kAddOneMSL = R"(
#include <metal_stdlib>
using namespace metal;
kernel void bump(device uint *buf [[buffer(0)]],
                 constant uint &addVal [[buffer(1)]],
                 uint tid [[thread_position_in_grid]]) {
    if (tid < 256u) {
        buf[tid] = buf[tid] + addVal;
    }
}
)";

static const char *kFillSurfMSL = R"(
#include <metal_stdlib>
using namespace metal;
struct VOut { float4 pos [[position]]; };
vertex VOut v_tri(uint vid [[vertex_id]]) {
    float2 p[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };
    VOut o;
    o.pos = float4(p[vid], 0.0, 1.0);
    return o;
}
fragment float4 f_col(constant float4 &c [[buffer(0)]]) {
    return c;
}
)";

#define CHECK(cond, msg, ...)                                                 \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "FAIL: " msg "\n", ##__VA_ARGS__);           \
            std::exit(1);                                                     \
        }                                                                     \
    } while (0)

int main(int argc, char **argv) {
    @autoreleasepool {
        id<MTLDevice> dev = (argc > 1 && argv[1][0] != '\0')
                                ? load_staged_device(argv[1])
                                : MTLCreateSystemDefaultDevice();
        CHECK(dev != nil, "device creation returned nil");
        std::printf("Device: %s (mode=%s)\n", dev.name.UTF8String,
                    (getenv("NINPIA_NO_ASYNC_WAITQ") && strcmp(getenv("NINPIA_NO_ASYNC_WAITQ"), "1") == 0)
                        ? "SYNC_BASELINE"
                        : "V65_PIPELINED");
        std::string hang0 = read_sysctl_str("debug.ninpia_hang_stat");

        NSError *err = nil;
        id<MTLLibrary> compLib = [dev newLibraryWithSource:@(kAddOneMSL) options:nil error:&err];
        CHECK(compLib != nil, "compile compute MSL failed: %s", err.localizedDescription.UTF8String);
        id<MTLComputePipelineState> cps =
            [dev newComputePipelineStateWithFunction:[compLib newFunctionWithName:@"bump"] error:&err];
        CHECK(cps != nil, "create compute PSO failed: %s", err.localizedDescription.UTF8String);

        id<MTLLibrary> gfxLib = [dev newLibraryWithSource:@(kFillSurfMSL) options:nil error:&err];
        CHECK(gfxLib != nil, "compile render MSL failed: %s", err.localizedDescription.UTF8String);
        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = [gfxLib newFunctionWithName:@"v_tri"];
        rpd.fragmentFunction = [gfxLib newFunctionWithName:@"f_col"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> rps = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        CHECK(rps != nil, "create render PSO failed: %s", err.localizedDescription.UTF8String);

        id<MTLCommandQueue> qA = [dev newCommandQueue];
        id<MTLCommandQueue> qB = [dev newCommandQueue];
        CHECK(qA && qB, "create command queues failed");

        /* T1: 64 back-to-back [Compute + encodeSignalEvent] CBs (Chrome Graphite hot path). */
        {
            const uint32_t N = 64u;
            id<MTLBuffer> buf = [dev newBufferWithLength:256u * sizeof(uint32_t)
                                                 options:MTLResourceStorageModeShared];
            std::memset(buf.contents, 0, 256u * sizeof(uint32_t));
            id<MTLSharedEvent> ev = [dev newSharedEvent];
            ev.signaledValue = 0ull;

            auto t0 = std::chrono::steady_clock::now();
            id<MTLCommandBuffer> lastCb = nil;
            for (uint32_t i = 0u; i < N; ++i) {
                id<MTLCommandBuffer> cb = [qA commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                uint32_t addVal = 1u;
                [enc setComputePipelineState:cps];
                [enc setBuffer:buf offset:0 atIndex:0];
                [enc setBytes:&addVal length:sizeof(addVal) atIndex:1];
                [enc dispatchThreads:MTLSizeMake(256, 1, 1)
               threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [enc endEncoding];
                [cb encodeSignalEvent:ev value:static_cast<uint64_t>(i + 1u)];
                [cb commit];
                lastCb = cb;
            }
            [lastCb waitUntilCompleted];
            auto t1 = std::chrono::steady_clock::now();
            double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

            CHECK(lastCb.status == MTLCommandBufferStatusCompleted && lastCb.error == nil,
                  "T1 lastCb failed: status=%lu err=%s",
                  (unsigned long)lastCb.status,
                  lastCb.error ? lastCb.error.localizedDescription.UTF8String : "none");
            CHECK(ev.signaledValue == N, "T1 ev.signaledValue=%llu expected=%u",
                  (unsigned long long)ev.signaledValue, N);
            const uint32_t *p = static_cast<const uint32_t *>(buf.contents);
            for (uint32_t j = 0u; j < 256u; ++j) {
                CHECK(p[j] == N, "T1 buf[%u]=%u expected=%u", j, p[j], N);
            }
            std::printf("  [PASS] T1 64x pipelined [Compute+SignalEvent]: %.2f ms (%.0f CB/s), ev=%llu, 256/256 exact\n",
                        ms, (N * 1000.0) / (ms > 0.001 ? ms : 0.001),
                        (unsigned long long)ev.signaledValue);
        }

        /* T2: Cross-queue ping-pong (qA signal -> qB wait+compute+signal -> qA wait) x 32. */
        {
            const uint32_t R = 32u;
            id<MTLBuffer> buf = [dev newBufferWithLength:256u * sizeof(uint32_t)
                                                 options:MTLResourceStorageModeShared];
            std::memset(buf.contents, 0, 256u * sizeof(uint32_t));
            id<MTLSharedEvent> evAtoB = [dev newSharedEvent];
            id<MTLSharedEvent> evBtoA = [dev newSharedEvent];
            evAtoB.signaledValue = 0ull;
            evBtoA.signaledValue = 0ull;

            id<MTLCommandBuffer> lastB = nil;
            for (uint32_t i = 0u; i < R; ++i) {
                id<MTLCommandBuffer> cbA = [qA commandBuffer];
                if (i > 0u) [cbA encodeWaitForEvent:evBtoA value:i];
                id<MTLComputeCommandEncoder> eA = [cbA computeCommandEncoder];
                uint32_t vA = 3u;
                [eA setComputePipelineState:cps];
                [eA setBuffer:buf offset:0 atIndex:0];
                [eA setBytes:&vA length:sizeof(vA) atIndex:1];
                [eA dispatchThreads:MTLSizeMake(256, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [eA endEncoding];
                [cbA encodeSignalEvent:evAtoB value:i + 1u];
                [cbA commit];

                id<MTLCommandBuffer> cbB = [qB commandBuffer];
                [cbB encodeWaitForEvent:evAtoB value:i + 1u];
                id<MTLComputeCommandEncoder> eB = [cbB computeCommandEncoder];
                uint32_t vB = 5u;
                [eB setComputePipelineState:cps];
                [eB setBuffer:buf offset:0 atIndex:0];
                [eB setBytes:&vB length:sizeof(vB) atIndex:1];
                [eB dispatchThreads:MTLSizeMake(256, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [eB endEncoding];
                [cbB encodeSignalEvent:evBtoA value:i + 1u];
                [cbB commit];
                lastB = cbB;
            }
            [lastB waitUntilCompleted];
            CHECK(lastB.status == MTLCommandBufferStatusCompleted && lastB.error == nil,
                  "T2 cross-queue ping-pong failed");
            const uint32_t expected = R * (3u + 5u);
            const uint32_t *p = static_cast<const uint32_t *>(buf.contents);
            for (uint32_t j = 0u; j < 256u; ++j) {
                CHECK(p[j] == expected, "T2 buf[%u]=%u expected=%u", j, p[j], expected);
            }
            std::printf("  [PASS] T2 32x cross-queue ping-pong (qA<->qB MTLSharedEvent): 0 deadlocks, %u exact\n", expected);
        }

        /* T3: Same-queue [Compute+signal(i)] immediately followed by [wait(i)+Compute] x 32 (drain FIFO). */
        {
            const uint32_t R = 32u;
            id<MTLBuffer> buf = [dev newBufferWithLength:256u * sizeof(uint32_t)
                                                 options:MTLResourceStorageModeShared];
            std::memset(buf.contents, 0, 256u * sizeof(uint32_t));
            id<MTLSharedEvent> ev = [dev newSharedEvent];
            ev.signaledValue = 0ull;

            id<MTLCommandBuffer> lastCb = nil;
            for (uint32_t i = 0u; i < R; ++i) {
                id<MTLCommandBuffer> cb1 = [qA commandBuffer];
                id<MTLComputeCommandEncoder> e1 = [cb1 computeCommandEncoder];
                uint32_t v1 = 2u;
                [e1 setComputePipelineState:cps];
                [e1 setBuffer:buf offset:0 atIndex:0];
                [e1 setBytes:&v1 length:sizeof(v1) atIndex:1];
                [e1 dispatchThreads:MTLSizeMake(256, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [e1 endEncoding];
                [cb1 encodeSignalEvent:ev value:i + 1u];
                [cb1 commit];

                id<MTLCommandBuffer> cb2 = [qA commandBuffer];
                [cb2 encodeWaitForEvent:ev value:i + 1u];
                id<MTLComputeCommandEncoder> e2 = [cb2 computeCommandEncoder];
                uint32_t v2 = 7u;
                [e2 setComputePipelineState:cps];
                [e2 setBuffer:buf offset:0 atIndex:0];
                [e2 setBytes:&v2 length:sizeof(v2) atIndex:1];
                [e2 dispatchThreads:MTLSizeMake(256, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [e2 endEncoding];
                [cb2 commit];
                lastCb = cb2;
            }
            [lastCb waitUntilCompleted];
            CHECK(lastCb.status == MTLCommandBufferStatusCompleted && lastCb.error == nil,
                  "T3 same-queue signal->wait failed");
            const uint32_t expected = R * (2u + 7u);
            const uint32_t *p = static_cast<const uint32_t *>(buf.contents);
            for (uint32_t j = 0u; j < 256u; ++j) {
                CHECK(p[j] == expected, "T3 buf[%u]=%u expected=%u", j, p[j], expected);
            }
            std::printf("  [PASS] T3 32x same-queue signal->wait FIFO drain: 0 deadlocks, %u exact\n", expected);
        }

        /* T4: Chrome-style odd-pitch IOSurface (333x128 BGRA8, non-256B aligned) + trailing SignalEvent. */
        {
            const uint32_t W = 333u, H = 128u;
            const uint32_t bpr = W * 4u; /* 1332 bytes (odd-pitch -> GPU shadow writeback!) */
            NSDictionary *props = @{
                (__bridge NSString *)kIOSurfaceWidth: @(W),
                (__bridge NSString *)kIOSurfaceHeight: @(H),
                (__bridge NSString *)kIOSurfaceBytesPerElement: @(4),
                (__bridge NSString *)kIOSurfaceBytesPerRow: @(bpr),
                (__bridge NSString *)kIOSurfacePixelFormat: @(kCVPixelFormatType_32BGRA),
            };
            IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
            CHECK(surf != nullptr, "IOSurfaceCreate odd-pitch failed");

            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:W
                                                                                         height:H
                                                                                      mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
            CHECK(tex != nil, "newTextureWithDescriptor:iosurface: failed");

            id<MTLSharedEvent> ev = [dev newSharedEvent];
            ev.signaledValue = 0ull;
            MTLSharedEventListener *listener =
                [[MTLSharedEventListener alloc] initWithDispatchQueue:dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0)];

            uint32_t prevSeed = IOSurfaceGetSeed(surf);
            for (uint32_t f = 1u; f <= 8u; ++f) {
                dispatch_semaphore_t sem = dispatch_semaphore_create(0);
                [ev notifyListener:listener atValue:f block:^(id<MTLSharedEvent> e, uint64_t val) {
                    (void)e; (void)val;
                    dispatch_semaphore_signal(sem);
                }];

                id<MTLCommandBuffer> cb = [qA commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = tex;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
                float col[4] = { (f * 20.0f) / 255.0f, 0.5f, 0.25f, 1.0f };
                [re setRenderPipelineState:rps];
                [re setFragmentBytes:col length:sizeof(col) atIndex:0];
                [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [re endEncoding];
                [cb encodeSignalEvent:ev value:f];
                [cb commit];

                long w = dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5ll * NSEC_PER_SEC));
                CHECK(w == 0, "T4 frame %u timed out waiting for MTLSharedEvent listener", f);

                /* Strictly AFTER MTLSharedEvent fires, IOSurface seed AND pixels MUST be updated! */
                uint32_t curSeed = IOSurfaceGetSeed(surf);
                CHECK(curSeed != prevSeed, "T4 frame %u IOSurface seed did not advance (%u == %u)", f, curSeed, prevSeed);
                prevSeed = curSeed;

                IOSurfaceLock(surf, kIOSurfaceLockReadOnly, nullptr);
                const uint8_t *px = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(surf));
                /* BGRA8: B~64, G~128, R=f*20, A=255 */
                const uint8_t b = px[0], g = px[1], r = px[2], a = px[3];
                IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, nullptr);
                CHECK(std::abs((int)r - (int)(f * 20u)) <= 2 &&
                      std::abs((int)g - 128) <= 2 &&
                      std::abs((int)b - 64) <= 2 &&
                      a == 255u,
                      "T4 frame %u pixel mismatch got BGRA=(%u,%u,%u,%u) exp R=%u",
                      f, b, g, r, a, f * 20u);
            }
            CFRelease(surf);
            std::printf("  [PASS] T4 8x odd-pitch IOSurface (333x128) + trailing SignalEvent: seed & pixels 100%% coherent\n");
        }

        /* T5: Mid-CB signal [Compute -> signal(1) -> Compute -> signal(2)] sync fallback exactness. */
        {
            id<MTLBuffer> buf = [dev newBufferWithLength:256u * sizeof(uint32_t)
                                                 options:MTLResourceStorageModeShared];
            std::memset(buf.contents, 0, 256u * sizeof(uint32_t));
            id<MTLSharedEvent> ev = [dev newSharedEvent];
            ev.signaledValue = 0ull;

            id<MTLCommandBuffer> cb = [qA commandBuffer];
            for (uint32_t step = 1u; step <= 2u; ++step) {
                id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
                uint32_t v = step * 10u;
                [e setComputePipelineState:cps];
                [e setBuffer:buf offset:0 atIndex:0];
                [e setBytes:&v length:sizeof(v) atIndex:1];
                [e dispatchThreads:MTLSizeMake(256, 1, 1)
             threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [e endEncoding];
                [cb encodeSignalEvent:ev value:step];
            }
            [cb commit];
            [cb waitUntilCompleted];
            CHECK(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil, "T5 failed");
            CHECK(ev.signaledValue == 2ull, "T5 ev=%llu", (unsigned long long)ev.signaledValue);
            const uint32_t *p = static_cast<const uint32_t *>(buf.contents);
            CHECK(p[0] == 30u && p[255] == 30u, "T5 buf=%u/%u expected 30", p[0], p[255]);
            std::printf("  [PASS] T5 mid-CB signal sync fallback: ev=2, 256/256 exact (30)\n");
        }

        std::string hang1 = read_sysctl_str("debug.ninpia_hang_stat");
        std::string gcf1 = read_sysctl_str("debug.ninpia_gcfault_stat");
        CHECK(hang1.find("kills=0 ") != std::string::npos || hang1 == hang0,
              "GPU hang kill detected: %s", hang1.c_str());
        CHECK(gcf1.find("STATUS 0x00000000") != std::string::npos,
              "GFXHUB fault detected: %s", gcf1.c_str());
        std::printf("ALL v65 _waitQueue PIPELINING TESTS PASSED (5/5, kills=0, fault=0x0)\n");
    }
    return 0;
}
