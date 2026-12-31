/*
 * test_vmid_thrash.mm — 16-process concurrent Metal VMID-thrashing stress test
 *
 * Reproduces the exact hardware pressure of ToDesk remote-in + 4K VirtualDisplay
 * CGXDisplaysDidReconfigure (16 simultaneous GPU processes competing for 8 HW
 * VMIDs 8..15 while continually mapping/unmapping fresh textures/buffers and
 * submitting GFX render passes + Compute dispatches).
 *
 * Build:
 *   clang++ -arch x86_64 -mmacosx-version-min=15.0 -O2 -fobjc-arc \
 *     native-metal/tests/test_vmid_thrash.mm -framework Foundation -framework Metal \
 *     -o /tmp/test_vmid_thrash
 *
 * Usage:
 *   /tmp/test_vmid_thrash [num_procs=16] [iters_per_proc=40]
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <spawn.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static const char *kShaderSrc = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct VSOut {
    float4 pos [[position]];
    float4 color;
};

vertex VSOut v_quad(uint vid [[vertex_id]], constant float4 &col [[buffer(0)]]) {
    float2 pts[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };
    VSOut o;
    o.pos = float4(pts[vid], 0.0, 1.0);
    o.color = col;
    return o;
}

fragment float4 f_quad(VSOut in [[stage_in]]) {
    return in.color;
}

kernel void c_fill(device uint *out [[buffer(0)]],
                   constant uint &seed [[buffer(1)]],
                   uint tid [[thread_position_in_grid]]) {
    out[tid] = seed ^ (tid * 0x9E3779B1u);
}
)MSL";

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static int run_worker(int worker_id, int iters) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            fprintf(stderr, "[W%02d] FAIL: no Metal device\n", worker_id);
            return 2;
        }
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:@(kShaderSrc) options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[W%02d] FAIL: library compile: %s\n",
                    worker_id, err.localizedDescription.UTF8String);
            return 3;
        }
        id<MTLFunction> vf = [lib newFunctionWithName:@"v_quad"];
        id<MTLFunction> ff = [lib newFunctionWithName:@"f_quad"];
        id<MTLFunction> cf = [lib newFunctionWithName:@"c_fill"];

        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vf;
        rpd.fragmentFunction = ff;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> rps = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!rps) {
            fprintf(stderr, "[W%02d] FAIL: render PSO: %s\n",
                    worker_id, err.localizedDescription.UTF8String);
            return 4;
        }
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:cf error:&err];
        if (!cps) {
            fprintf(stderr, "[W%02d] FAIL: compute PSO: %s\n",
                    worker_id, err.localizedDescription.UTF8String);
            return 5;
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) {
            fprintf(stderr, "[W%02d] FAIL: command queue\n", worker_id);
            return 6;
        }

        double max_iter_ms = 0.0;
        for (int it = 0; it < iters; it++) {
            @autoreleasepool {
                double t0 = now_ms();
                // Fresh BO + Texture allocation every iteration forces vmMap (c.gen++) & vmUnmap!
                MTLTextureDescriptor *td =
                    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                       width:64
                                                                      height:64
                                                                   mipmapped:NO];
                td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                td.storageMode = MTLStorageModeShared;
                id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
                id<MTLBuffer> cbuf = [dev newBufferWithLength:256 * sizeof(uint32_t)
                                                      options:MTLResourceStorageModeShared];
                if (!tex || !cbuf) {
                    fprintf(stderr, "[W%02d] FAIL iter %d: alloc failed\n", worker_id, it);
                    return 7;
                }

                uint8_t want_r = (uint8_t)(((worker_id * 17 + it * 7) % 200) + 20);
                uint8_t want_g = (uint8_t)(((worker_id * 31 + it * 13) % 200) + 20);
                uint8_t want_b = (uint8_t)(((worker_id * 43 + it * 19) % 200) + 20);
                float col[4] = { want_r / 255.0f, want_g / 255.0f, want_b / 255.0f, 1.0f };
                uint32_t seed = 0x10000000u | ((uint32_t)worker_id << 16) | (uint32_t)it;

                // 1) GFX Render Pass
                id<MTLCommandBuffer> rcb = [q commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = tex;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                id<MTLRenderCommandEncoder> renc = [rcb renderCommandEncoderWithDescriptor:rp];
                [renc setRenderPipelineState:rps];
                [renc setVertexBytes:col length:sizeof(col) atIndex:0];
                [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [renc endEncoding];
                [rcb commit];

                // 2) Compute Pass (concurrently exercises gq[0] + gq[1] on the same VMID!)
                id<MTLCommandBuffer> ccb = [q commandBuffer];
                id<MTLComputeCommandEncoder> cenc = [ccb computeCommandEncoder];
                [cenc setComputePipelineState:cps];
                [cenc setBuffer:cbuf offset:0 atIndex:0];
                [cenc setBytes:&seed length:sizeof(seed) atIndex:1];
                [cenc dispatchThreads:MTLSizeMake(256, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [cenc endEncoding];
                [ccb commit];

                [rcb waitUntilCompleted];
                [ccb waitUntilCompleted];

                if (rcb.status != MTLCommandBufferStatusCompleted || rcb.error) {
                    fprintf(stderr, "[W%02d] FAIL iter %d: GFX cb status=%lu err=%s\n",
                            worker_id, it, (unsigned long)rcb.status,
                            rcb.error ? rcb.error.localizedDescription.UTF8String : "none");
                    return 8;
                }
                if (ccb.status != MTLCommandBufferStatusCompleted || ccb.error) {
                    fprintf(stderr, "[W%02d] FAIL iter %d: Compute cb status=%lu err=%s\n",
                            worker_id, it, (unsigned long)ccb.status,
                            ccb.error ? ccb.error.localizedDescription.UTF8String : "none");
                    return 9;
                }

                uint8_t px[4] = {0, 0, 0, 0};
                [tex getBytes:px bytesPerRow:64 * 4 fromRegion:MTLRegionMake2D(32, 32, 1, 1) mipmapLevel:0];
                if (abs((int)px[0] - (int)want_r) > 1 ||
                    abs((int)px[1] - (int)want_g) > 1 ||
                    abs((int)px[2] - (int)want_b) > 1) {
                    fprintf(stderr, "[W%02d] FAIL iter %d: GFX pixel mismatch got=(%u,%u,%u) want=(%u,%u,%u)\n",
                            worker_id, it, px[0], px[1], px[2], want_r, want_g, want_b);
                    return 10;
                }
                const uint32_t *out = (const uint32_t *)cbuf.contents;
                for (uint32_t idx = 0; idx < 256; idx += 31) {
                    uint32_t want = seed ^ (idx * 0x9E3779B1u);
                    if (out[idx] != want) {
                        fprintf(stderr, "[W%02d] FAIL iter %d: Compute mismatch [%u] got=0x%08x want=0x%08x\n",
                                worker_id, it, idx, out[idx], want);
                        return 11;
                    }
                }
                double dt = now_ms() - t0;
                if (dt > max_iter_ms) max_iter_ms = dt;
            }
        }
        printf("[W%02d] PASS %d iters (max_iter=%.1f ms)\n", worker_id, iters, max_iter_ms);
        return 0;
    }
}

int main(int argc, char **argv) {
    if (argc == 4 && strcmp(argv[1], "--worker") == 0) {
        return run_worker(atoi(argv[2]), atoi(argv[3]));
    }

    int nprocs = (argc > 1) ? atoi(argv[1]) : 16;
    int iters = (argc > 2) ? atoi(argv[2]) : 40;
    if (nprocs < 1) nprocs = 1;
    if (nprocs > 32) nprocs = 32;
    if (iters < 1) iters = 1;

    printf("=== VMID Thrash Stress Test: %d concurrent processes x %d GFX+Compute+vmMap iters ===\n",
           nprocs, iters);
    fflush(stdout);

    double t0 = now_ms();
    pid_t pids[32];
    char iter_s[16];
    snprintf(iter_s, sizeof(iter_s), "%d", iters);
    for (int i = 0; i < nprocs; i++) {
        char id_s[16];
        snprintf(id_s, sizeof(id_s), "%d", i);
        char *child_argv[] = { argv[0], (char *)"--worker", id_s, iter_s, NULL };
        int rc = posix_spawn(&pids[i], argv[0], NULL, NULL, child_argv, environ);
        if (rc != 0) {
            fprintf(stderr, "posix_spawn worker %d failed: %d\n", i, rc);
            pids[i] = -1;
        }
    }

    int failures = 0;
    for (int i = 0; i < nprocs; i++) {
        if (pids[i] < 0) { failures++; continue; }
        int st = 0;
        waitpid(pids[i], &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            fprintf(stderr, "Worker %d failed (status=0x%x)\n", i, st);
            failures++;
        }
    }
    double total_ms = now_ms() - t0;
    printf("=== Summary: %d/%d workers PASSED in %.1f ms (failures=%d) ===\n",
           nprocs - failures, nprocs, total_ms, failures);
    return failures ? 1 : 0;
}
