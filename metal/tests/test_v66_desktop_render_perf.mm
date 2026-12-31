/*
 * test_v66_desktop_render_perf.mm — Live Radeon 780M verification & A/B benchmark
 * for NinpiaMetal v66:
 *   1. Bounded best-fit _boCache reuse (cutting kernel vmMap/vmUnmap/pt_reclaim churn)
 *   2. 512 KiB slab sub-allocation ceiling (512x256 / 384x384 Retina tiles inside 4 MiB slab)
 *   3. Per-queue reusable NinpiaRenderBatch pool (zero per-pass malloc/free + deterministic reclaim)
 */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>

#include <chrono>
#include <cmath>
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

static long parse_val_after(const std::string &s, const char *key) {
    size_t pos = s.find(key);
    if (pos == std::string::npos) return -1;
    return strtol(s.c_str() + pos + std::strlen(key), nullptr, 10);
}

static const char *kSolidMSL = R"(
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

#define CHECK(cond, msg, ...)                                           \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::fprintf(stderr, "FAIL: " msg "\n", ##__VA_ARGS__);     \
            std::exit(1);                                               \
        }                                                               \
    } while (0)

int main(int argc, char **argv) {
    @autoreleasepool {
        id<MTLDevice> dev = (argc > 1 && argv[1][0] != '\0')
                                ? load_staged_device(argv[1])
                                : MTLCreateSystemDefaultDevice();
        CHECK(dev != nil, "device creation returned nil");
        const bool noBestFit = getenv("NINPIA_NO_BESTFIT_BO_CACHE") && strcmp(getenv("NINPIA_NO_BESTFIT_BO_CACHE"), "1") == 0;
        const bool noPool = getenv("NINPIA_NO_BATCH_POOL") && strcmp(getenv("NINPIA_NO_BATCH_POOL"), "1") == 0;
        std::printf("Device: %s (bestfit=%d batch_pool=%d)\n", dev.name.UTF8String, !noBestFit, !noPool);

        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:@(kSolidMSL) options:nil error:&err];
        CHECK(lib != nil, "compile MSL failed: %s", err.localizedDescription.UTF8String);
        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = [lib newFunctionWithName:@"v_tri"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"f_col"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> rps = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        CHECK(rps != nil, "render PSO failed: %s", err.localizedDescription.UTF8String);
        id<MTLCommandQueue> q = [dev newCommandQueue];
        CHECK(q != nil, "command queue failed");

        /* T1: Variable-size Retina transient RT churn (Chrome/Antigravity blur/tile pattern). */
        const std::string hang0 = read_sysctl_str("debug.ninpia_hang_stat");
        const long kills0 = parse_val_after(hang0, "kills=");
        {
            const uint32_t sizes[][2] = {
                { 480, 310 }, { 492, 310 }, { 500, 320 }, { 488, 312 },
                { 640, 360 }, { 656, 368 }, { 648, 364 }, { 640, 364 },
                { 512, 256 }, { 384, 384 }, { 512, 240 }, { 368, 368 },
            };
            const size_t nSizes = sizeof(sizes) / sizeof(sizes[0]);
            const std::string vm0 = read_sysctl_str("debug.ninpia_vm_diag");
            const std::string gf0 = read_sysctl_str("debug.ninpia_gcfault_stat");
            const long pt0 = parse_val_after(vm0, "pt_reclaimed=");
            const long fl0 = parse_val_after(gf0, "flushes ");

            auto t0 = std::chrono::steady_clock::now();
            for (uint32_t iter = 0u; iter < 60u; ++iter) {
                @autoreleasepool {
                    const uint32_t w = sizes[iter % nSizes][0];
                    const uint32_t h = sizes[iter % nSizes][1];
                    MTLTextureDescriptor *td =
                        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                           width:w
                                                                          height:h
                                                                       mipmapped:NO];
                    td.storageMode = MTLStorageModeShared;
                    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                    id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
                    CHECK(tex != nil, "T1 tex alloc %ux%u failed", w, h);

                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = tex;
                    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                    const uint8_t wantR = static_cast<uint8_t>(20u + (iter % 200u));
                    float col[4] = { wantR / 255.0f, 0.25f, 0.75f, 1.0f };
                    [enc setRenderPipelineState:rps];
                    [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [enc endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                    CHECK(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil, "T1 CB failed");

                    if (iter % 12u == 0u || iter == 59u) {
                        uint8_t px[4] = {};
                        [tex getBytes:px bytesPerRow:w * 4u fromRegion:MTLRegionMake2D(w / 2, h / 2, 1, 1) mipmapLevel:0];
                        CHECK(std::abs((int)px[2] - (int)wantR) <= 2 &&
                              std::abs((int)px[1] - 64) <= 2 &&
                              std::abs((int)px[0] - 191) <= 2 &&
                              px[3] == 255u,
                              "T1 iter=%u (%ux%u) mismatch BGRA=(%u,%u,%u,%u) exp R=%u",
                              iter, w, h, px[0], px[1], px[2], px[3], wantR);
                    }
                }
            }
            auto t1 = std::chrono::steady_clock::now();
            const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            const std::string vm1 = read_sysctl_str("debug.ninpia_vm_diag");
            const std::string gf1 = read_sysctl_str("debug.ninpia_gcfault_stat");
            const long dPt = parse_val_after(vm1, "pt_reclaimed=") - pt0;
            const long dFl = parse_val_after(gf1, "flushes ") - fl0;
            std::printf("  [PASS] T1 60x variable-size Retina RT churn: %.2f ms (pt_reclaimed=+%ld, tlb_flushes=+%ld)\n",
                        ms, dPt, dFl);
        }

        /* T2: 500x rapid 1-draw render passes verifying NinpiaRenderBatch pool zero state leak. */
        {
            MTLTextureDescriptor *td =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                   width:128
                                                                  height:128
                                                               mipmapped:NO];
            td.storageMode = MTLStorageModeShared;
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> texA = [dev newTextureWithDescriptor:td];
            id<MTLTexture> texB = [dev newTextureWithDescriptor:td];
            CHECK(texA && texB, "T2 tex alloc failed");

            auto t0 = std::chrono::steady_clock::now();
            id<MTLCommandBuffer> lastCb = nil;
            for (uint32_t i = 0u; i < 500u; ++i) {
                @autoreleasepool {
                    id<MTLTexture> dst = (i & 1u) ? texB : texA;
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = dst;
                    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                    float col[4] = { (i & 1u) ? 0.2f : 0.8f, (i & 1u) ? 0.8f : 0.2f, 0.5f, 1.0f };
                    [enc setRenderPipelineState:rps];
                    [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [enc endEncoding];
                    [cb commit];
                    lastCb = cb;
                }
            }
            [lastCb waitUntilCompleted];
            auto t1 = std::chrono::steady_clock::now();
            const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            uint8_t pxA[4] = {}, pxB[4] = {};
            [texA getBytes:pxA bytesPerRow:128u * 4u fromRegion:MTLRegionMake2D(64, 64, 1, 1) mipmapLevel:0];
            [texB getBytes:pxB bytesPerRow:128u * 4u fromRegion:MTLRegionMake2D(64, 64, 1, 1) mipmapLevel:0];
            CHECK(std::abs((int)pxA[2] - 204) <= 2 && std::abs((int)pxA[1] - 51) <= 2,
                  "T2 texA mismatch (%u,%u,%u)", pxA[2], pxA[1], pxA[0]);
            CHECK(std::abs((int)pxB[2] - 51) <= 2 && std::abs((int)pxB[1] - 204) <= 2,
                  "T2 texB mismatch (%u,%u,%u)", pxB[2], pxB[1], pxB[0]);
            std::printf("  [PASS] T2 500x pooled 1-draw RenderPass stream: %.2f ms (%.2f us/pass, 0 state leak)\n",
                        ms, (ms * 1000.0) / 500.0);
        }

        /* T3: Deterministic MTLHeap reclaim after pooled NinpiaRenderBatch completion. */
        {
            MTLHeapDescriptor *hd = [[MTLHeapDescriptor alloc] init];
            hd.size = 2u * 1024u * 1024u;
            hd.storageMode = MTLStorageModePrivate;
            id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
            CHECK(heap != nil, "T3 heap alloc failed");

            for (uint32_t i = 0u; i < 16u; ++i) {
                @autoreleasepool {
                    MTLTextureDescriptor *td =
                        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                           width:256
                                                                          height:256
                                                                       mipmapped:NO];
                    td.storageMode = MTLStorageModePrivate;
                    td.usage = MTLTextureUsageRenderTarget;
                    id<MTLTexture> ht = [heap newTextureWithDescriptor:td];
                    CHECK(ht != nil, "T3 heap tex alloc failed at iter %u (leaked ref in batch pool!)", i);
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = ht;
                    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                    float col[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
                    [enc setRenderPipelineState:rps];
                    [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [enc endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                    ht = nil;
                }
            }
            CHECK(heap.usedSize == 0u, "T3 heap.usedSize=%lu expected 0 after pooled batch recycle!",
                  (unsigned long)heap.usedSize);
            std::printf("  [PASS] T3 16x MTLHeap texture lifecycle across pooled NinpiaRenderBatch: usedSize=0 (100%% reclaimed)\n");
        }

        const std::string hang = read_sysctl_str("debug.ninpia_hang_stat");
        const long kills1 = parse_val_after(hang, "kills=");
        const std::string gcf = read_sysctl_str("debug.ninpia_gcfault_stat");
        CHECK(kills1 == kills0, "GPU hang kill increased %ld -> %ld: %s", kills0, kills1, hang.c_str());
        CHECK(gcf.find("STATUS 0x00000000") != std::string::npos, "GFXHUB fault: %s", gcf.c_str());
        std::printf("ALL v66 DESKTOP RENDER & ALLOCATOR TESTS PASSED (3/3, kills=%ld->%ld, fault=0x0)\n", kills0, kills1);
    }
    return 0;
}
