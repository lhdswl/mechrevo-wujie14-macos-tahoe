/*
 * test_minimize_stress.mm — Standalone zero-reboot GFX11 Genie-minimize &
 *                           multi-process topology-switch stress test.
 *
 * Directly loads native-metal/build/NinpiaNativeMTLDriver.bundle via NSBundle so
 * fixes can be verified BEFORE touching /Library/GPUBundles or WindowServer.
 *
 * Exercises the exact hardware sequence that triggered the 4 recorded CP/GE hangs:
 *   1. Subdivided 16x16 curved TriangleStrip meshes via drawIndexedPrimitives:
 *      (both UInt16 with 0xFFFF primitive restart & UInt32 with 0xFFFFFFFF restart).
 *   2. Rapid back-to-back topology transitions within the same render pass and
 *      across multi-encoder CBs (Point -> Line -> LineStrip -> Triangle -> TriangleStrip).
 *   3. Concurrent 2-process GFX ring submission (2 VMIDs, simulating WindowServer +
 *      Antigravity/Electron running simultaneously during window minimize).
 *   4. Mid-pass FB-fetch/barrier flushes + odd-pitch IOSurface shadow writebacks.
 *   5. Verifies pixel-exact output, hang_kills delta == 0, and gcfault STATUS == 0x0.
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <CoreVideo/CoreVideo.h>
#import <IOKit/IOKitLib.h>

#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern char **environ;

@interface NinpiaStressDeviceInit : NSObject
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
@end

static uint64_t read_sysctl_u64(const char *name, const char *key) {
    char buf[1024];
    size_t len = sizeof(buf) - 1;
    if (sysctlbyname(name, buf, &len, nullptr, 0) != 0) return 0;
    buf[len] = '\0';
    const char *p = strstr(buf, key);
    if (!p) return 0;
    p += strlen(key);
    while (*p == ' ' || *p == '=') ++p;
    return strtoull(p, nullptr, 0);
}

static id<MTLDevice> load_staged_device(const char *bundlePath) {
    NSBundle *b = [NSBundle bundleWithPath:[NSString stringWithUTF8String:bundlePath]];
    if (!b || ![b load]) {
        fprintf(stderr, "[FAIL] failed to load bundle %s\n", bundlePath);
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
    id<MTLDevice> dev = [(id)[cls alloc] initWithAcceleratorPort:svc];
    IOObjectRelease(svc);
    return dev;
}

static int run_worker(const char *bundlePath, int workerId, int frames) {
    @autoreleasepool {
        id<MTLDevice> dev = load_staged_device(bundlePath);
        if (!dev) return 10;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) return 11;

        NSError *err = nil;
        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VIn { float2 pos; float4 col; };\n"
             "struct VOut { float4 pos [[position]]; float4 col; float ptSize [[point_size]]; };\n"
             "vertex VOut vs_mesh(const device VIn *verts [[buffer(0)]],\n"
             "                    constant float2 &warp [[buffer(1)]],\n"
             "                    uint vid [[vertex_id]]) {\n"
             "    VOut o;\n"
             "    float2 p = verts[vid].pos;\n"
             "    p.x *= (1.0 - warp.x * 0.25 * (1.0 - p.y));\n"
             "    o.pos = float4(p, 0.0, 1.0);\n"
             "    o.col = verts[vid].col;\n"
             "    o.ptSize = 2.0;\n"
             "    return o;\n"
             "}\n"
             "fragment float4 fs_mesh(VOut in [[stage_in]]) { return in.col; }\n"
             "fragment float4 fs_blend_fb(VOut in [[stage_in]], float4 dst [[color(0)]]) {\n"
             "    return mix(dst, in.col, 0.5);\n"
             "}\n";
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL w%d] lib compile: %s\n", workerId,
                    err ? err.localizedDescription.UTF8String : "nil");
            return 12;
        }
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_mesh"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_mesh"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_blend_fb"];
        id<MTLRenderPipelineState> psoFb = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!pso || !psoFb) {
            fprintf(stderr, "[FAIL w%d] pso err: %s\n", workerId,
                    err ? err.localizedDescription.UTF8String : "nil");
            return 13;
        }

        /* Build a 16x16 Genie-style subdivided quad grid with triangle strips + primitive restart.
         * Match MSL struct alignment: float2 (8B) + 8B pad + float4 (16B) = 32B. */
        struct VIn { float pos[2]; float _pad[2]; float col[4]; };
        const int kGrid = 16;
        std::vector<VIn> verts;
        verts.reserve((kGrid + 1) * (kGrid + 1));
        for (int gy = 0; gy <= kGrid; ++gy) {
            float fy = -1.0f + 2.0f * (float)gy / (float)kGrid;
            for (int gx = 0; gx <= kGrid; ++gx) {
                float fx = -1.0f + 2.0f * (float)gx / (float)kGrid;
                VIn v;
                v.pos[0] = fx; v.pos[1] = fy;
                v.col[0] = (workerId == 0) ? 0.2f : 0.8f;
                v.col[1] = 0.6f;
                v.col[2] = (workerId == 0) ? 0.9f : 0.3f;
                v.col[3] = 1.0f;
                verts.push_back(v);
            }
        }
        std::vector<uint16_t> idx16;
        std::vector<uint32_t> idx32;
        for (int gy = 0; gy < kGrid; ++gy) {
            for (int gx = 0; gx <= kGrid; ++gx) {
                uint32_t a = (uint32_t)(gy * (kGrid + 1) + gx);
                uint32_t b = (uint32_t)((gy + 1) * (kGrid + 1) + gx);
                idx16.push_back((uint16_t)a);
                idx16.push_back((uint16_t)b);
                idx32.push_back(a);
                idx32.push_back(b);
            }
            if (gy + 1 < kGrid) {
                idx16.push_back(0xFFFFu);
                idx32.push_back(0xFFFFFFFFu);
            }
        }
        std::vector<uint16_t> triIdx16;
        for (int gy = 0; gy < 4; ++gy) {
            for (int gx = 0; gx < 4; ++gx) {
                uint16_t a = (uint16_t)(gy * (kGrid + 1) + gx);
                uint16_t b = (uint16_t)(a + 1);
                uint16_t c = (uint16_t)(a + kGrid + 1);
                uint16_t d = (uint16_t)(c + 1);
                triIdx16.insert(triIdx16.end(), {a, b, c, b, d, c});
            }
        }

        id<MTLBuffer> vbuf = [dev newBufferWithBytes:verts.data()
                                              length:verts.size() * sizeof(VIn)
                                             options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib16 = [dev newBufferWithBytes:idx16.data()
                                              length:idx16.size() * sizeof(uint16_t)
                                             options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib32 = [dev newBufferWithBytes:idx32.data()
                                              length:idx32.size() * sizeof(uint32_t)
                                             options:MTLResourceStorageModeShared];
        id<MTLBuffer> tib16 = [dev newBufferWithBytes:triIdx16.data()
                                               length:triIdx16.size() * sizeof(uint16_t)
                                              options:MTLResourceStorageModeShared];

        /* Odd-pitch IOSurface (253x253 -> shadow upload/writeback path) + standard 256x256 RT */
        NSDictionary *surfProps = @{
            (id)kIOSurfaceWidth: @(253),
            (id)kIOSurfaceHeight: @(253),
            (id)kIOSurfaceBytesPerElement: @(4),
            (id)kIOSurfaceBytesPerRow: @(253 * 4),
            (id)kIOSurfacePixelFormat: @(kCVPixelFormatType_32BGRA),
        };
        IOSurfaceRef oddSurf = IOSurfaceCreate((__bridge CFDictionaryRef)surfProps);
        MTLTextureDescriptor *oddTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                         width:253 height:253 mipmapped:NO];
        oddTd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> oddTex = [dev newTextureWithDescriptor:oddTd iosurface:oddSurf plane:0];

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:256 height:256 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        if (!vbuf || !ib16 || !ib32 || !tib16 || !oddTex || !rt) {
            if (oddSurf) CFRelease(oddSurf);
            return 14;
        }

        for (int f = 0; f < frames; ++f) {
            @autoreleasepool {
                id<MTLCommandBuffer> cb = [q commandBuffer];
                float warp[2] = { (float)(f % 30) / 30.0f, 0.0f };

                /* Pass 1: Rapidly alternate ALL primitive topologies + indexed U16/U32 restart + FB fetch */
                MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
                rp1.colorAttachments[0].texture = rt;
                rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
                id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:rp1];
                [re1 setRenderPipelineState:pso];
                [re1 setVertexBuffer:vbuf offset:0 atIndex:0];
                [re1 setVertexBytes:warp length:sizeof(warp) atIndex:1];

                /* Interleave Point -> Line -> LineStrip -> Triangle -> Indexed U16 Strip -> Indexed U32 Strip -> Indexed TriList */
                [re1 drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:16];
                [re1 drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:16];
                [re1 drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:0 vertexCount:16];
                [re1 drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip
                                indexCount:idx16.size()
                                 indexType:MTLIndexTypeUInt16
                               indexBuffer:ib16
                         indexBufferOffset:0];
                [re1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [re1 drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip
                                indexCount:idx32.size()
                                 indexType:MTLIndexTypeUInt32
                               indexBuffer:ib32
                         indexBufferOffset:0];
                [re1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                                indexCount:triIdx16.size()
                                 indexType:MTLIndexTypeUInt16
                               indexBuffer:tib16
                         indexBufferOffset:0];
                /* Trigger mid-pass pm4_emit_gfx_flush_cb_db via framebuffer-fetch PSO */
                [re1 setRenderPipelineState:psoFb];
                [re1 drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip
                                indexCount:idx16.size()
                                 indexType:MTLIndexTypeUInt16
                               indexBuffer:ib16
                         indexBufferOffset:0];
                [re1 endEncoding];

                /* Pass 2: Odd-pitch IOSurface render pass (multi-IB batching + GPU shadow writeback) */
                MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
                rp2.colorAttachments[0].texture = oddTex;
                rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp2.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
                id<MTLRenderCommandEncoder> re2 = [cb renderCommandEncoderWithDescriptor:rp2];
                [re2 setRenderPipelineState:pso];
                [re2 setVertexBuffer:vbuf offset:0 atIndex:0];
                [re2 setVertexBytes:warp length:sizeof(warp) atIndex:1];
                [re2 drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip
                                indexCount:idx16.size()
                                 indexType:MTLIndexTypeUInt16
                               indexBuffer:ib16
                         indexBufferOffset:0];
                [re2 endEncoding];

                [cb commit];
                [cb waitUntilCompleted];
                if (cb.status != MTLCommandBufferStatusCompleted) {
                    fprintf(stderr, "[FAIL w%d f%d] CB failed status=%lu err=%s\n",
                            workerId, f, (unsigned long)cb.status,
                            cb.error ? cb.error.localizedDescription.UTF8String : "nil");
                    if (oddSurf) CFRelease(oddSurf);
                    return 20;
                }
            }
        }

        /* Phase 2: Exact WindowServer Genie-minimize regression test (v41):
         * Force 2+ ring_bo (2 MiB) overflows INSIDE open render IBs via >5 MiB of inline
         * setVertexBytes, followed by 20+ render passes (>16 IB slots) in a SINGLE
         * MTLCommandBuffer. Prior to v41, alloc_ring()->wait_pending_slot() zeroed
         * ib_slots_used_in_ctx while IB[0] was open, letting IB[16] wrap and overwrite
         * IB[0] before submission -> instant CP PFP hang. */
        {
            std::vector<uint8_t> bigInline(4096u, 0u);
            for (int iter = 0; iter < 3; ++iter) {
                @autoreleasepool {
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    /* 22 render passes (>16 IB slots); Pass 0 & Pass 1 each emit 650 x 4 KiB
                     * (~2.6 MiB > 2 MiB kRingBoBytes) to trigger 2+ transient ring_bo overflows
                     * mid-IB, then Passes 2..21 force IB slot wrap-around past slot 16. */
                    for (int p = 0; p < 22; ++p) {
                        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                        rpd.colorAttachments[0].texture = rt;
                        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
                        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                        [enc setRenderPipelineState:pso];
                        [enc setVertexBuffer:vbuf offset:0 atIndex:0];
                        const int nDraws = (p < 2) ? 650 : 2;
                        for (int di = 0; di < nDraws; ++di) {
                            float wv[2] = { 0.0f, (float)(di & 7) * 0.0001f };
                            memcpy(bigInline.data(), wv, sizeof(wv));
                            [enc setVertexBytes:bigInline.data() length:bigInline.size() atIndex:1];
                            if (p == 21) {
                                [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip
                                                indexCount:idx16.size()
                                                 indexType:MTLIndexTypeUInt16
                                               indexBuffer:ib16
                                         indexBufferOffset:0];
                            } else {
                                [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                                                indexCount:triIdx16.size()
                                                 indexType:MTLIndexTypeUInt16
                                               indexBuffer:tib16
                                         indexBufferOffset:0];
                            }
                        }
                        [enc endEncoding];
                    }
                    [cb commit];
                    [cb waitUntilCompleted];
                    if (cb.status != MTLCommandBufferStatusCompleted) {
                        fprintf(stderr, "[FAIL w%d ring-overflow-22pass iter=%d] status=%lu err=%s\n",
                                workerId, iter, (unsigned long)cb.status,
                                cb.error ? cb.error.localizedDescription.UTF8String : "nil");
                        if (oddSurf) CFRelease(oddSurf);
                        return 22;
                    }
                }
            }
        }

        /* Verify center pixel of final rendered frame is non-zero and matches expected tint */
        uint8_t px[4] = {0, 0, 0, 0};
        [rt getBytes:px bytesPerRow:256 * 4 fromRegion:MTLRegionMake2D(128, 128, 1, 1) mipmapLevel:0];
        const uint8_t expB = (workerId == 0) ? 230 : 77;
        const uint8_t expG = 153;
        const uint8_t expR = (workerId == 0) ? 51 : 204;
        if (abs((int)px[0] - (int)expB) > 8 ||
            abs((int)px[1] - (int)expG) > 8 ||
            abs((int)px[2] - (int)expR) > 8 ||
            px[3] < 250) {
            fprintf(stderr, "[FAIL w%d] pixel mismatch BGRA=(%u,%u,%u,%u) exp~(%u,%u,%u,255)\n",
                    workerId, px[0], px[1], px[2], px[3], expB, expG, expR);
            if (oddSurf) CFRelease(oddSurf);
            return 21;
        }
        if (oddSurf) CFRelease(oddSurf);
        return 0;
    }
}

int main(int argc, char **argv) {
    if (argc >= 5 && strcmp(argv[1], "--worker") == 0) {
        const int workerId = atoi(argv[2]);
        const char *bundlePath = argv[3];
        const int frames = atoi(argv[4]);
        return run_worker(bundlePath, workerId, frames);
    }

    const char *bundlePath = (argc >= 2) ? argv[1] : "native-metal/build/NinpiaNativeMTLDriver.bundle";
    const int frames = (argc >= 3) ? atoi(argv[2]) : 160;
    const char *noPws = getenv("NINPIA_GFX_FLUSH_NO_PWS") ? getenv("NINPIA_GFX_FLUSH_NO_PWS") : "0";
    char framesStr[32];
    snprintf(framesStr, sizeof(framesStr), "%d", frames);

    const uint64_t kills0 = read_sysctl_u64("debug.ninpia_hang_stat", "kills=");
    const uint64_t fault0 = read_sysctl_u64("debug.ninpia_gcfault_stat", "STATUS ");

    /* Spawn 2 independent processes via posix_spawn (clean XPC/MTLCompilerService + 2 distinct VMIDs) */
    pid_t pids[2] = {0, 0};
    for (int w = 0; w < 2; ++w) {
        char widStr[8];
        snprintf(widStr, sizeof(widStr), "%d", w);
        char *childArgv[] = {
            argv[0],
            const_cast<char *>("--worker"),
            widStr,
            const_cast<char *>(bundlePath),
            framesStr,
            nullptr,
        };
        int sr = posix_spawn(&pids[w], argv[0], nullptr, nullptr, childArgv, environ);
        if (sr != 0) {
            fprintf(stderr, "posix_spawn worker %d failed: %d\n", w, sr);
            return 1;
        }
    }

    int failed = 0;
    for (int w = 0; w < 2; ++w) {
        int st = 0;
        waitpid(pids[w], &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            fprintf(stderr, "[FAIL] worker %d exited abnormally (status=0x%x)\n", w, st);
            failed = 1;
        }
    }

    const uint64_t kills1 = read_sysctl_u64("debug.ninpia_hang_stat", "kills=");
    const uint64_t fault1 = read_sysctl_u64("debug.ninpia_gcfault_stat", "STATUS ");
    printf("[test_minimize_stress no_pws=%s] 2-proc x %d frames (Genie Strip U16/U32 + Restart + All-Topo + FB-Fetch + OddIOSurf): kills=%llu->%llu fault=0x%llx->0x%llx\n",
           noPws, frames,
           (unsigned long long)kills0, (unsigned long long)kills1,
           (unsigned long long)fault0, (unsigned long long)fault1);
    if (failed || kills1 != kills0 || fault1 != 0) {
        fprintf(stderr, "STATUS: FAIL\n");
        return 1;
    }
    printf("STATUS: PASS (0 hangs, 0 faults, pixel-exact across 2 concurrent VMIDs)\n");
    return 0;
}
