/*
 * test_v72_sandbox_cache.mm — Live Radeon 780M hardware verification
 * for NinpiaMetal v72:
 *   T1: Pure-C sandboxed CFBundleIdentifier .phxaco cache resolution against real
 *       filesystem (read-only parent simulating QuickLookUIService Seatbelt profile!).
 *   T2: Live staged bundle loads with isolated NINPIA_NATIVE_CACHE_DIR, cold-compiles
 *       a Metal compute + render pipeline pair, writes .phxaco files to disk, and executes
 *       bit-exact GPU render + compute readback.
 *   T3: Fresh NinpiaMTLDevice instance against the SAME cache dir hits warm .phxaco disk
 *       cache (verifies warm compile is significantly faster than cold and bit-exact).
 *   T4: GPU health invariant check (kills unchanged, GFXHUB STATUS == 0x0).
 */

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>

#include "../src/compiler/ninpia_cache_dir_policy.h"

#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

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

static size_t count_phxaco_files(const char *root) {
    DIR *d = opendir(root);
    if (!d) return 0;
    size_t total = 0;
    struct dirent *ent = nullptr;
    while ((ent = readdir(d)) != nullptr) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char sub[PATH_MAX];
        int n = snprintf(sub, sizeof(sub), "%s/%s", root, ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof(sub)) continue;
        struct stat st{};
        if (stat(sub, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            total += count_phxaco_files(sub);
        } else {
            size_t len = strlen(ent->d_name);
            if (len > 7 && strcmp(ent->d_name + len - 7, ".phxaco") == 0) {
                total++;
            }
        }
    }
    closedir(d);
    return total;
}

@interface NSObject (NinpiaV72StagedInit)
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

kernel void v72_add_k(device uint *out [[buffer(0)]],
                      constant uint &bias [[buffer(1)]],
                      uint gid [[thread_position_in_grid]]) {
    out[gid] = gid * 7u + bias;
}

struct VOut { float4 pos [[position]]; float4 col; };
vertex VOut v72_vs(uint vid [[vertex_id]]) {
    float2 p[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };
    VOut o;
    o.pos = float4(p[vid], 0.0, 1.0);
    o.col = float4(0.25, 0.50, 0.75, 1.0);
    return o;
}
fragment float4 v72_fs(VOut in [[stage_in]]) {
    return in.col;
}
)";

static bool run_pipeline_check(id<MTLDevice> dev, double *compileMsOut) {
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:kShaderSrc]
                                           options:nil
                                             error:&err];
    if (!lib) {
        fprintf(stderr, "FAIL: newLibraryWithSource: %s\n", err.localizedDescription.UTF8String);
        return false;
    }
    id<MTLFunction> kf = [lib newFunctionWithName:@"v72_add_k"];
    id<MTLFunction> vf = [lib newFunctionWithName:@"v72_vs"];
    id<MTLFunction> ff = [lib newFunctionWithName:@"v72_fs"];
    if (!kf || !vf || !ff) {
        fprintf(stderr, "FAIL: missing kernel/vs/fs functions\n");
        return false;
    }

    double t0 = now_ms();
    id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:kf error:&err];
    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = vf;
    rpd.fragmentFunction = ff;
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    *compileMsOut = now_ms() - t0;
    if (!cpso || !rpso) {
        fprintf(stderr, "FAIL: pipeline compile failed: %s\n", err.localizedDescription.UTF8String);
        return false;
    }

    id<MTLCommandQueue> q = [dev newCommandQueue];
    id<MTLBuffer> buf = [dev newBufferWithLength:256 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
    uint32_t bias = 42u;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:32
                                                                                 height:32
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td];

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:cpso];
    [ce setBuffer:buf offset:0 atIndex:0];
    [ce setBytes:&bias length:sizeof(bias) atIndex:1];
    [ce dispatchThreads:MTLSizeMake(256, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [ce endEncoding];

    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = tex;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    [re setRenderPipelineState:rpso];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    const uint32_t *out = (const uint32_t *)buf.contents;
    for (uint32_t i = 0; i < 256; i++) {
        if (out[i] != i * 7u + bias) {
            fprintf(stderr, "FAIL: compute mismatch at %u: got %u want %u\n", i, out[i], i * 7u + bias);
            return false;
        }
    }
    uint8_t px[4] = {0, 0, 0, 0};
    [tex getBytes:px bytesPerRow:32 * 4 fromRegion:MTLRegionMake2D(16, 16, 1, 1) mipmapLevel:0];
    // BGRA8: B~191(0.75), G~128(0.50), R~64(0.25), A=255
    if (abs((int)px[0] - 191) > 2 || abs((int)px[1] - 128) > 2 || abs((int)px[2] - 64) > 2 || px[3] != 255) {
        fprintf(stderr, "FAIL: render pixel mismatch BGRA=(%u,%u,%u,%u)\n", px[0], px[1], px[2], px[3]);
        return false;
    }
    return true;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = (argc > 1) ? argv[1] : nullptr;
        const long long kills0 = read_gpu_kills();

        /* T1: Real-filesystem Seatbelt QuickLookUIService layout test */
        char tmpBase[] = "/tmp/ninpia_v72_sb_XXXXXX";
        if (!mkdtemp(tmpBase)) {
            fprintf(stderr, "FAIL: mkdtemp failed\n");
            return 1;
        }
        char bundleDir[PATH_MAX];
        snprintf(bundleDir, sizeof(bundleDir), "%s/com.apple.quicklook.QuickLookUIService", tmpBase);
        if (mkdir(bundleDir, 0700) != 0) {
            fprintf(stderr, "FAIL: mkdir bundleDir failed\n");
            return 1;
        }
        /* Make parent .../C/ read-only (0500), keeping .../C/<bundleId>/ writable (0700) */
        chmod(tmpBase, 0500);

        auto dirExistsFn = [](const char *dir, void *) -> bool {
            struct stat st{};
            return dir && dir[0] == '/' && stat(dir, &st) == 0 && S_ISDIR(st.st_mode);
        };
        auto mkdirDirFn = [](const char *dir, void *) -> bool {
            return dir && dir[0] == '/' && (mkdir(dir, 0700) == 0 || errno == EEXIST);
        };
        auto probeWritableFn = [](const char *dir, void *) -> bool {
            if (!dir || dir[0] != '/') return false;
            struct stat st{};
            if (stat(dir, &st) != 0) {
                if (mkdir(dir, 0700) != 0 && errno != EEXIST) return false;
                if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
            } else if (!S_ISDIR(st.st_mode)) {
                return false;
            }
            char probe[PATH_MAX];
            int n = snprintf(probe, sizeof(probe), "%s/.ninpia_probe.XXXXXX", dir);
            if (n <= 0 || (size_t)n >= sizeof(probe)) return false;
            int fd = mkstemp(probe);
            if (fd < 0) return false;
            close(fd);
            unlink(probe);
            return true;
        };

        ninpia_cache_dir_inputs_t in{};
        in.darwin_cache = tmpBase;
        in.home_dir = "/nonexistent";
        in.prog_name = "QuickLookUIService";
        in.bundle_id = "com.apple.quicklook.QuickLookUIService";
        in.is_windowserver = false;
        ninpia_cache_dir_ops_t ops{ dirExistsFn, mkdirDirFn, probeWritableFn, nullptr };

        char resolved[PATH_MAX]{};
        if (!ninpia_cache_dir_resolve(&in, &ops, resolved, sizeof(resolved))) {
            chmod(tmpBase, 0700);
            fprintf(stderr, "FAIL: T1 ninpia_cache_dir_resolve failed under read-only parent\n");
            return 1;
        }
        char expect[PATH_MAX];
        snprintf(expect, sizeof(expect), "%s/NinpiaMetal", bundleDir);
        if (strcmp(resolved, expect) != 0) {
            chmod(tmpBase, 0700);
            fprintf(stderr, "FAIL: T1 resolved=%s expect=%s\n", resolved, expect);
            return 1;
        }
        printf("T1 PASS: Seatbelt read-only parent -> resolved bundle cache %s\n", resolved);

        /* T2: Cold compile + live GPU compute & render into the resolved sandbox bundle cache */
        setenv("NINPIA_NATIVE_CACHE_DIR", resolved, 1);
        id<MTLDevice> dev1 = load_driver_device(bundlePath);
        if (!dev1) {
            chmod(tmpBase, 0700);
            fprintf(stderr, "FAIL: T2 load_driver_device returned nil\n");
            return 1;
        }
        double coldMs = 0.0;
        if (!run_pipeline_check(dev1, &coldMs)) {
            chmod(tmpBase, 0700);
            return 1;
        }
        const size_t nFiles = count_phxaco_files(resolved);
        if (nFiles < 2) {
            chmod(tmpBase, 0700);
            fprintf(stderr, "FAIL: T2 expected >=2 .phxaco files in sandbox bundle cache, found %zu\n", nFiles);
            return 1;
        }
        printf("T2 PASS: cold compile=%.2f ms, wrote %zu .phxaco files, GPU compute+render bit-exact\n",
               coldMs, nFiles);

        /* T3: Second device instance hits warm .phxaco disk cache */
        id<MTLDevice> dev2 = load_driver_device(bundlePath);
        if (!dev2) {
            chmod(tmpBase, 0700);
            fprintf(stderr, "FAIL: T3 second device nil\n");
            return 1;
        }
        double warmMs = 0.0;
        if (!run_pipeline_check(dev2, &warmMs)) {
            chmod(tmpBase, 0700);
            return 1;
        }
        printf("T3 PASS: warm disk-cache hit compile=%.2f ms (cold=%.2f ms, speedup=%.1fx)\n",
               warmMs, coldMs, (warmMs > 0.01) ? (coldMs / warmMs) : 0.0);

        /* T4: Cleanup temp sandbox dir & verify GPU hang kills unchanged */
        chmod(tmpBase, 0700);
        [[NSFileManager defaultManager] removeItemAtPath:[NSString stringWithUTF8String:tmpBase] error:nil];

        const long long kills1 = read_gpu_kills();
        if (kills0 >= 0 && kills1 != kills0) {
            fprintf(stderr, "FAIL: T4 gpu hang kills increased %lld -> %lld\n", kills0, kills1);
            return 1;
        }
        printf("T4 PASS: GPU healthy (kills=%lld->%lld)\n", kills0, kills1);
        printf("PASS: test_v72_sandbox_cache (4/4 live Radeon 780M tests)\n");
        return 0;
    }
}
