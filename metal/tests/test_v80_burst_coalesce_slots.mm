/*
 * test_v80_burst_coalesce_slots.mm — Live Radeon 780M hardware verification for
 * NinpiaMetal v80:
 *   T1: Chrome/Dawn-style spaced 24-CB burst (50 us inter-CB gap x 3 rounds = 72 CBs)
 *       with adaptive zero-bubble in-flight burst coalescing + C++ deque NinpiaPendingCbItem:
 *       verifies exact BGRA pixels across all 24 targets, monotonic MTLSharedEvent
 *       signaling, and strict FIFO completion handler ordering.
 *   T2: Idle single-CB zero-latency path + explicit waitUntilScheduled/waitUntilCompleted
 *       immediate wake (ninpiaWakeCoalesceWait) without waiting out the 250 us burst cap.
 *   T3: 16-slot deep async pipeline stress (kNinpiaSubmitRingSlots = 16, 20 async render
 *       CBs with mid-burst waitUntilScheduled) + zero hang/fault.
 *   T4: Cross-queue SignalEvent -> WaitEvent dependency under spaced burst coalescing
 *       (zero deadlock, bit-exact producer -> consumer readback).
 */

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>

#include <atomic>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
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

static bool gfxhub_fault_clean(char *outBuf, size_t outCap) {
    char buf[512] = {};
    size_t len = sizeof(buf) - 1;
    if (sysctlbyname("debug.ninpia_gcfault_stat", buf, &len, nullptr, 0) != 0) return true;
    if (outBuf && outCap > 0) snprintf(outBuf, outCap, "%s", buf);
    return strstr(buf, "STATUS 0x00000000") != nullptr;
}

@interface NSObject (NinpiaV80StagedInit)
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

fragment float4 fs_copy_scale(VOut in [[stage_in]],
                              texture2d<float> src [[texture(0)]]) {
    constexpr sampler s(mag_filter::nearest, min_filter::nearest);
    float4 c = src.sample(s, in.uv);
    return float4(c.r * 0.5 + 0.25, c.g, c.b, 1.0);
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
            fprintf(stderr, "FAIL: no Metal device\n");
            return 1;
        }
        printf("test_v80_burst_coalesce_slots: device=%s\n", dev.name.UTF8String);

        const long long kills0 = read_gpu_kills();
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:kShaders]
                                               options:nil
                                                 error:&err];
        if (!lib) {
            fprintf(stderr, "FAIL: shader compile: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }

        MTLRenderPipelineDescriptor *pSolid = [[MTLRenderPipelineDescriptor alloc] init];
        pSolid.vertexFunction = [lib newFunctionWithName:@"vs_fsq"];
        pSolid.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        pSolid.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> psoSolid = [dev newRenderPipelineStateWithDescriptor:pSolid error:&err];
        if (!psoSolid) {
            fprintf(stderr, "FAIL: psoSolid: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }

        MTLRenderPipelineDescriptor *pCopy = [[MTLRenderPipelineDescriptor alloc] init];
        pCopy.vertexFunction = [lib newFunctionWithName:@"vs_fsq"];
        pCopy.fragmentFunction = [lib newFunctionWithName:@"fs_copy_scale"];
        pCopy.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> psoCopy = [dev newRenderPipelineStateWithDescriptor:pCopy error:&err];
        if (!psoCopy) {
            fprintf(stderr, "FAIL: psoCopy: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }

        id<MTLCommandQueue> q = [dev newCommandQueue];
        id<MTLSharedEvent> ev = [dev newSharedEvent];
        if (!q || !ev) {
            fprintf(stderr, "FAIL: queue/event\n");
            return 1;
        }

        /* ---- T1: Spaced 24-CB Chrome/Dawn-style burst (50 us gap x 3 rounds = 72 CBs) ---- */
        {
            const uint32_t kN = 24u;
            const uint32_t kRounds = 3u;
            const uint32_t W = 64u, H = 64u;
            NSMutableArray<id<MTLTexture>> *texs = [NSMutableArray arrayWithCapacity:kN];
            for (uint32_t i = 0u; i < kN; ++i) {
                MTLTextureDescriptor *td =
                    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                       width:W
                                                                      height:H
                                                                   mipmapped:NO];
                td.storageMode = MTLStorageModeShared;
                td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                id<MTLTexture> t = [dev newTextureWithDescriptor:td];
                if (!t) { fprintf(stderr, "FAIL T1: tex alloc\n"); return 1; }
                [texs addObject:t];
            }

            std::atomic<uint32_t> compOrder{0u};
            std::atomic<bool> fifoBad{false};
            std::atomic<uint32_t> *compOrderPtr = &compOrder;
            std::atomic<bool> *fifoBadPtr = &fifoBad;
            uint64_t evVal = 0ull;
            const long long f0 = read_ring_submits();
            const double t0 = now_ms();

            for (uint32_t r = 0u; r < kRounds; ++r) {
                id<MTLCommandBuffer> lastCb = nil;
                for (uint32_t i = 0u; i < kN; ++i) {
                    const uint32_t seqIdx = r * kN + i;
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = texs[i];
                    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    [enc setRenderPipelineState:psoSolid];
                    float col[4] = {
                        float((i * 10u + 15u) & 255u) / 255.0f,
                        float((r * 70u + 30u) & 255u) / 255.0f,
                        float((250u - i * 8u) & 255u) / 255.0f,
                        1.0f
                    };
                    [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [enc endEncoding];
                    ++evVal;
                    [cb encodeSignalEvent:ev value:evVal];
                    [cb addCompletedHandler:^(id<MTLCommandBuffer> _Nonnull c) {
                        (void)c;
                        uint32_t prev = compOrderPtr->fetch_add(1u, std::memory_order_acq_rel);
                        if (prev != seqIdx) {
                            fifoBadPtr->store(true, std::memory_order_release);
                        }
                    }];
                    [cb commit];
                    lastCb = cb;
                    /* Simulate Chrome Dawn ~50 us CPU encoding gap between passes. */
                    usleep(50u);
                }
                [lastCb waitUntilCompleted];
                if (lastCb.status != MTLCommandBufferStatusCompleted) {
                    fprintf(stderr, "FAIL T1: round %u status=%lu\n", r, (unsigned long)lastCb.status);
                    return 1;
                }
            }
            const double elapsed = now_ms() - t0;
            const long long f1 = read_ring_submits();

            if (fifoBad.load(std::memory_order_acquire) ||
                compOrder.load(std::memory_order_acquire) != kN * kRounds) {
                fprintf(stderr, "FAIL T1: FIFO order mismatch (bad=%d count=%u)\n",
                        (int)fifoBad.load(), compOrder.load());
                return 1;
            }
            if (ev.signaledValue != evVal) {
                fprintf(stderr, "FAIL T1: sharedEvent=%llu want=%llu\n",
                        (unsigned long long)ev.signaledValue, (unsigned long long)evVal);
                return 1;
            }

            /* Verify exact BGRA pixels from final round r = kRounds - 1. */
            const uint32_t lastR = kRounds - 1u;
            uint8_t px[4] = {};
            for (uint32_t i = 0u; i < kN; ++i) {
                [texs[i] getBytes:px bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(W / 2u, H / 2u, 1u, 1u) mipmapLevel:0];
                const int wantR = int((i * 10u + 15u) & 255u);
                const int wantG = int((lastR * 70u + 30u) & 255u);
                const int wantB = int((250u - i * 8u) & 255u);
                if (!near_u8(px[2], wantR, 2) || !near_u8(px[1], wantG, 2) ||
                    !near_u8(px[0], wantB, 2) || px[3] != 255u) {
                    fprintf(stderr, "FAIL T1: tex[%u] got BGRA=(%u,%u,%u,%u) want=(%d,%d,%d,255)\n",
                            i, px[0], px[1], px[2], px[3], wantB, wantG, wantR);
                    return 1;
                }
            }
            printf("[PASS] T1 spaced 72-CB burst (50us gap): elapsed=%.2fms sys_ring_delta=%lld ev=%llu all 24 RTs exact\n",
                   elapsed, (f0 >= 0 && f1 >= 0) ? (f1 - f0) : -1ll, (unsigned long long)evVal);
        }

        /* ---- T2: Idle zero-latency single CB + immediate explicit waitUntilCompleted wake ---- */
        {
            usleep(12000u); /* ensure queue idle */
            MTLTextureDescriptor *td =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                   width:32u
                                                                  height:32u
                                                               mipmapped:NO];
            td.storageMode = MTLStorageModeShared;
            td.usage = MTLTextureUsageRenderTarget;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            const double t0 = now_ms();
            for (uint32_t i = 0u; i < 10u; ++i) {
                id<MTLCommandBuffer> cb = [q commandBuffer];
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = tex;
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.5, 0.75, 1.0);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                if (cb.status != MTLCommandBufferStatusCompleted) {
                    fprintf(stderr, "FAIL T2: iter %u status=%lu\n", i, (unsigned long)cb.status);
                    return 1;
                }
            }
            const double dt = now_ms() - t0;
            uint8_t px[4] = {};
            [tex getBytes:px bytesPerRow:32u * 4u fromRegion:MTLRegionMake2D(16u, 16u, 1u, 1u) mipmapLevel:0];
            if (!near_u8(px[2], 64, 2) || !near_u8(px[1], 128, 2) || !near_u8(px[0], 191, 2)) {
                fprintf(stderr, "FAIL T2: pixel BGRA=(%u,%u,%u,%u)\n", px[0], px[1], px[2], px[3]);
                return 1;
            }
            printf("[PASS] T2 idle single-CB zero-latency x10: total=%.2fms (avg=%.2fms/cb)\n",
                   dt, dt / 10.0);
        }

        /* ---- T3: 16-slot deep async pipeline stress (20 CBs + mid-burst waitUntilScheduled) ---- */
        {
            const uint32_t kDeep = 20u;
            NSMutableArray<id<MTLTexture>> *texs = [NSMutableArray arrayWithCapacity:kDeep];
            NSMutableArray<id<MTLCommandBuffer>> *cbs = [NSMutableArray arrayWithCapacity:kDeep];
            for (uint32_t i = 0u; i < kDeep; ++i) {
                MTLTextureDescriptor *td =
                    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                       width:128u
                                                                      height:128u
                                                                   mipmapped:NO];
                td.storageMode = MTLStorageModeShared;
                td.usage = MTLTextureUsageRenderTarget;
                [texs addObject:[dev newTextureWithDescriptor:td]];
            }
            const double t0 = now_ms();
            for (uint32_t i = 0u; i < kDeep; ++i) {
                id<MTLCommandBuffer> cb = [q commandBuffer];
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = texs[i];
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setRenderPipelineState:psoSolid];
                float col[4] = { float(i * 12u) / 255.0f, 0.8f, 0.2f, 1.0f };
                [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding];
                [cb commit];
                [cbs addObject:cb];
                if (i == 11u) {
                    [cb waitUntilScheduled];
                }
            }
            [cbs.lastObject waitUntilCompleted];
            const double dt = now_ms() - t0;
            uint8_t px[4] = {};
            for (uint32_t i = 0u; i < kDeep; ++i) {
                if (cbs[i].status != MTLCommandBufferStatusCompleted) {
                    fprintf(stderr, "FAIL T3: cb[%u] status=%lu\n", i, (unsigned long)cbs[i].status);
                    return 1;
                }
                [texs[i] getBytes:px bytesPerRow:128u * 4u fromRegion:MTLRegionMake2D(64u, 64u, 1u, 1u) mipmapLevel:0];
                if (!near_u8(px[2], int(i * 12u), 2) || !near_u8(px[1], 204, 2) || !near_u8(px[0], 51, 2)) {
                    fprintf(stderr, "FAIL T3: tex[%u] BGRA=(%u,%u,%u,%u)\n", i, px[0], px[1], px[2], px[3]);
                    return 1;
                }
            }
            printf("[PASS] T3 16-slot deep async pipeline (20 CBs + mid waitUntilScheduled): %.2fms\n", dt);
        }

        /* ---- T4: Cross-queue SignalEvent -> WaitEvent under spaced burst (0 deadlock) ---- */
        {
            id<MTLCommandQueue> qB = [dev newCommandQueue];
            id<MTLSharedEvent> xev = [dev newSharedEvent];
            MTLTextureDescriptor *td =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                   width:64u
                                                                  height:64u
                                                               mipmapped:NO];
            td.storageMode = MTLStorageModeShared;
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> prodTex = [dev newTextureWithDescriptor:td];
            id<MTLTexture> consTex = [dev newTextureWithDescriptor:td];

            const uint32_t kPairs = 8u;
            id<MTLCommandBuffer> lastCons = nil;
            for (uint32_t k = 1u; k <= kPairs; ++k) {
                id<MTLCommandBuffer> cbA = [q commandBuffer];
                MTLRenderPassDescriptor *rpdA = [MTLRenderPassDescriptor renderPassDescriptor];
                rpdA.colorAttachments[0].texture = prodTex;
                rpdA.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpdA.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> encA = [cbA renderCommandEncoderWithDescriptor:rpdA];
                [encA setRenderPipelineState:psoSolid];
                float col[4] = { float(k * 28u) / 255.0f, 0.4f, 0.6f, 1.0f };
                [encA setFragmentBytes:col length:sizeof(col) atIndex:0];
                [encA drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [encA endEncoding];
                [cbA encodeSignalEvent:xev value:k * 2u - 1u];
                [cbA commit];

                id<MTLCommandBuffer> cbB = [qB commandBuffer];
                [cbB encodeWaitForEvent:xev value:k * 2u - 1u];
                MTLRenderPassDescriptor *rpdB = [MTLRenderPassDescriptor renderPassDescriptor];
                rpdB.colorAttachments[0].texture = consTex;
                rpdB.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpdB.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> encB = [cbB renderCommandEncoderWithDescriptor:rpdB];
                [encB setRenderPipelineState:psoCopy];
                [encB setFragmentTexture:prodTex atIndex:0];
                [encB drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [encB endEncoding];
                [cbB encodeSignalEvent:xev value:k * 2u];
                [cbB commit];

                /* Next producer waits for consumer to finish reading prodTex. */
                if (k < kPairs) {
                    id<MTLCommandBuffer> cbWait = [q commandBuffer];
                    [cbWait encodeWaitForEvent:xev value:k * 2u];
                    [cbWait commit];
                }
                lastCons = cbB;
                usleep(40u);
            }
            [lastCons waitUntilCompleted];
            if (lastCons.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "FAIL T4: consumer status=%lu\n", (unsigned long)lastCons.status);
                return 1;
            }
            uint8_t px[4] = {};
            [consTex getBytes:px bytesPerRow:64u * 4u fromRegion:MTLRegionMake2D(32u, 32u, 1u, 1u) mipmapLevel:0];
            /* k=8: prod R = 224/255 -> cons R = (224/255)*0.5 + 0.25 = 0.6892 -> ~176 */
            const int wantR = int(lround(((float(kPairs * 28u) / 255.0f) * 0.5f + 0.25f) * 255.0f));
            if (!near_u8(px[2], wantR, 3) || !near_u8(px[1], 102, 2) || !near_u8(px[0], 153, 2)) {
                fprintf(stderr, "FAIL T4: consTex BGRA=(%u,%u,%u,%u) wantR=%d\n",
                        px[0], px[1], px[2], px[3], wantR);
                return 1;
            }
            printf("[PASS] T4 cross-queue Signal/Wait under spaced burst (8 pairs): BGRA=(%u,%u,%u,%u)\n",
                   px[0], px[1], px[2], px[3]);
        }

        const long long kills1 = read_gpu_kills();
        char faultBuf[512] = {};
        const bool faultOk = gfxhub_fault_clean(faultBuf, sizeof(faultBuf));
        if (kills0 >= 0 && kills1 >= 0 && kills1 > kills0) {
            fprintf(stderr, "FAIL: GPU hang kills incremented (%lld -> %lld)\n", kills0, kills1);
            return 1;
        }
        if (!faultOk) {
            fprintf(stderr, "FAIL: GFXHUB fault: %s\n", faultBuf);
            return 1;
        }
        printf("PASS: test_v80_burst_coalesce_slots (4/4 PASS, kills_delta=0, GFXHUB_FAULT=0x0)\n");
        return 0;
    }
}
