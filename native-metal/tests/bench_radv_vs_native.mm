/*
 * bench_radv_vs_native.mm — 8-workload A/B performance & correctness benchmark
 *                           comparing stock RADV (NVMTLDriver) vs PhxNativeMetal.
 *
 * Usage:
 *   ./build/bench_radv_vs_native --radv    # uses MTLCreateSystemDefaultDevice()
 *   ./build/bench_radv_vs_native --native  # loads build/PhxNativeMTLDriver.bundle
 */

#import <CoreGraphics/CoreGraphics.h>
#import <CoreImage/CoreImage.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>

#include <libgen.h>
#include <mach-o/dyld.h>
#include <sys/sysctl.h>
#include <time.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

@interface NSObject (PhxMTLDeviceLoader)
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
@end

namespace {

double mono_ms(void) {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) * 1000.0 +
           static_cast<double>(ts.tv_nsec) / 1.0e6;
}

double median_val(std::vector<double> &v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const size_t n = v.size();
    return (n & 1u) ? v[n / 2u] : 0.5 * (v[n / 2u - 1u] + v[n / 2u]);
}

double mean_val(const std::vector<double> &v) {
    if (v.empty()) return 0.0;
    double s = 0.0;
    for (double x : v) s += x;
    return s / static_cast<double>(v.size());
}

uint32_t read_hang_kills(void) {
    char buf[256] = {};
    size_t len = sizeof(buf) - 1u;
    if (sysctlbyname("debug.phx_hang_stat", buf, &len, nullptr, 0) != 0) return 0u;
    const char *p = strstr(buf, "kills=");
    return p ? static_cast<uint32_t>(strtoul(p + 6, nullptr, 10)) : 0u;
}

void print_gpu_health(const char *tag) {
    char hang[256] = {};
    size_t hlen = sizeof(hang) - 1u;
    if (sysctlbyname("debug.phx_hang_stat", hang, &hlen, nullptr, 0) != 0) {
        snprintf(hang, sizeof(hang), "<unavailable>");
    }
    char fault[256] = {};
    size_t flen = sizeof(fault) - 1u;
    if (sysctlbyname("debug.phx_gcfault_stat", fault, &flen, nullptr, 0) != 0) {
        snprintf(fault, sizeof(fault), "<unavailable>");
    }
    printf("[%s] hang: %s | gcfault: %s\n", tag, hang, fault);
}

NSString *resolve_native_bundle(void) {
    char pathBuf[4096] = {};
    uint32_t sz = sizeof(pathBuf);
    if (_NSGetExecutablePath(pathBuf, &sz) == 0) {
        char *dir = dirname(pathBuf);
        NSString *cand = [NSString stringWithFormat:@"%s/PhxNativeMTLDriver.bundle", dir];
        if ([[NSFileManager defaultManager] fileExistsAtPath:cand]) {
            return cand;
        }
    }
    return @"build/PhxNativeMTLDriver.bundle";
}

id<MTLDevice> open_native_device(NSString *bundlePath) {
    NSBundle *b = [NSBundle bundleWithPath:bundlePath];
    if (!b || ![b load]) {
        fprintf(stderr, "ERROR: failed to load %s\n", bundlePath.UTF8String);
        return nil;
    }
    Class cls = [b principalClass];
    if (!cls) {
        fprintf(stderr, "ERROR: missing principalClass in %s\n", bundlePath.UTF8String);
        return nil;
    }
    CFMutableDictionaryRef match = IOServiceMatching("IOAccelerator");
    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &it) != KERN_SUCCESS) {
        fprintf(stderr, "ERROR: IOServiceGetMatchingServices failed\n");
        return nil;
    }
    id<MTLDevice> dev = nil;
    io_service_t svc = 0;
    while ((svc = IOIteratorNext(it)) != 0) {
        id candidate = [[cls alloc] initWithAcceleratorPort:svc];
        if (candidate) {
            dev = candidate;
            IOObjectRelease(svc);
            break;
        }
        IOObjectRelease(svc);
    }
    IOObjectRelease(it);
    return dev;
}

bool check_cb(id<MTLCommandBuffer> cb, const char *what) {
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "[FAIL] %s: status=%ld err=%s\n",
                what, static_cast<long>(cb.status),
                cb.error ? cb.error.localizedDescription.UTF8String : "none");
        return false;
    }
    return true;
}

static NSString *const kBenchComputeSrc =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void k_write_small(device uint *out [[buffer(0)]], uint gid [[thread_position_in_grid]]) {\n"
     "    out[gid] = gid + 0x1234u;\n"
     "}\n"
     "kernel void k_inc_u32(device uint *buf [[buffer(0)]], uint gid [[thread_position_in_grid]]) {\n"
     "    buf[gid] += 1u;\n"
     "}\n"
     "kernel void k_alu_fma(device float4 *out [[buffer(0)]], uint gid [[thread_position_in_grid]]) {\n"
     "    float4 a = float4(1.0001f, 1.0002f, 1.0003f, 1.0004f) + float(gid & 7u) * 0.001f;\n"
     "    float4 b = float4(0.9999f, 0.9998f, 0.9997f, 0.9996f);\n"
     "    float4 c = float4(0.0001f, 0.0002f, 0.0003f, 0.0004f);\n"
     "    for (uint i = 0; i < 64u; ++i) {\n"
     "        a = fma(a, b, c);\n"
     "    }\n"
     "    out[gid] = a;\n"
     "}\n"
     "kernel void k_saxpy(device const float4 *x [[buffer(0)]],\n"
     "                    device float4 *y [[buffer(1)]],\n"
     "                    constant float &a [[buffer(2)]],\n"
     "                    uint gid [[thread_position_in_grid]]) {\n"
     "    y[gid] = fma(x[gid], float4(a), float4(1.0f));\n"
     "}\n"
     "kernel void k_reduce_lds(device const float *in [[buffer(0)]],\n"
     "                         device float *partial [[buffer(1)]],\n"
     "                         uint tid [[thread_position_in_threadgroup]],\n"
     "                         uint gid [[thread_position_in_grid]],\n"
     "                         uint tgid [[threadgroup_position_in_grid]]) {\n"
     "    threadgroup float sdata[256];\n"
     "    sdata[tid] = in[gid];\n"
     "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "    for (uint s = 128u; s > 0u; s >>= 1u) {\n"
     "        if (tid < s) { sdata[tid] += sdata[tid + s]; }\n"
     "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "    }\n"
     "    if (tid == 0u) { partial[tgid] = sdata[0]; }\n"
     "}\n"
     "kernel void k_sobel_1080p(texture2d<float, access::read> src [[texture(0)]],\n"
     "                          texture2d<float, access::write> dst [[texture(1)]],\n"
     "                          uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dst.get_width() || gid.y >= dst.get_height()) return;\n"
     "    uint w = src.get_width() - 1u;\n"
     "    uint h = src.get_height() - 1u;\n"
     "    uint xm = gid.x > 0u ? gid.x - 1u : 0u;\n"
     "    uint xp = gid.x < w ? gid.x + 1u : w;\n"
     "    uint ym = gid.y > 0u ? gid.y - 1u : 0u;\n"
     "    uint yp = gid.y < h ? gid.y + 1u : h;\n"
     "    float tl = src.read(uint2(xm, ym)).r;\n"
     "    float tc = src.read(uint2(gid.x, ym)).r;\n"
     "    float tr = src.read(uint2(xp, ym)).r;\n"
     "    float ml = src.read(uint2(xm, gid.y)).r;\n"
     "    float mr = src.read(uint2(xp, gid.y)).r;\n"
     "    float bl = src.read(uint2(xm, yp)).r;\n"
     "    float bc = src.read(uint2(gid.x, yp)).r;\n"
     "    float br = src.read(uint2(xp, yp)).r;\n"
     "    float gx = -tl - 2.0f * ml - bl + tr + 2.0f * mr + br;\n"
     "    float gy = -tl - 2.0f * tc - tr + bl + 2.0f * bc + br;\n"
     "    float g = clamp(sqrt(gx * gx + gy * gy), 0.0f, 1.0f);\n"
     "    dst.write(float4(g, g, g, 1.0f), gid);\n"
     "}\n";

static NSString *const kBenchGfxSrc =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct VIn {\n"
     "    float4 pos [[attribute(0)]];\n"
     "    float2 uv  [[attribute(1)]];\n"
     "};\n"
     "struct VOut {\n"
     "    float4 pos [[position]];\n"
     "    float2 uv;\n"
     "};\n"
     "vertex VOut vs_quad(VIn v [[stage_in]]) {\n"
     "    VOut o;\n"
     "    o.pos = v.pos;\n"
     "    o.uv = v.uv;\n"
     "    return o;\n"
     "}\n"
     "fragment float4 fs_quad(VOut in [[stage_in]],\n"
     "                        texture2d<float> tex [[texture(0)]],\n"
     "                        sampler smp [[sampler(0)]]) {\n"
     "    float4 c = tex.sample(smp, in.uv);\n"
     "    return float4(c.rgb, 0.5f);\n"
     "}\n";

id<MTLComputePipelineState> make_cpso(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    NSError *err = nil;
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) {
        fprintf(stderr, "[FAIL] missing function %s\n", name.UTF8String);
        return nil;
    }
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!pso) {
        fprintf(stderr, "[FAIL] compile %s: %s\n", name.UTF8String,
                err ? err.localizedDescription.UTF8String : "nil");
    }
    return pso;
}

} /* namespace */

int main(int argc, char **argv) {
    bool useNative = false;
    if (argc == 2 && strcmp(argv[1], "--radv") == 0) {
        useNative = false;
    } else if (argc == 2 && strcmp(argv[1], "--native") == 0) {
        useNative = true;
    } else {
        fprintf(stderr, "Usage: %s {--radv|--native}\n", argv[0]);
        return 2;
    }

    const char *modeName = useNative ? "PhxNativeMetal" : "RADV";
    @autoreleasepool {
        const uint32_t preKills = read_hang_kills();
        print_gpu_health("pre");

        id<MTLDevice> dev = useNative ? open_native_device(resolve_native_bundle())
                                      : MTLCreateSystemDefaultDevice();
        if (!dev) {
            fprintf(stderr, "[FAIL] could not create Metal device (%s)\n", modeName);
            return 1;
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) {
            fprintf(stderr, "[FAIL] newCommandQueue returned nil\n");
            return 1;
        }
        printf("\n=== BENCHMARK MODE: %s | Device: %s ===\n",
               modeName, dev.name.UTF8String);

        NSError *err = nil;
        id<MTLLibrary> cLib = [dev newLibraryWithSource:kBenchComputeSrc options:nil error:&err];
        if (!cLib) {
            fprintf(stderr, "[FAIL] compute library compile: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }

        /* 1. cpu_submit_us: 200 sequential small compute CBs */
        @autoreleasepool {
            id<MTLComputePipelineState> pso = make_cpso(dev, cLib, @"k_write_small");
            id<MTLBuffer> buf = [dev newBufferWithLength:256u options:MTLResourceStorageModeShared];
            if (!pso || !buf) return 1;
            /* warmup */
            for (int w = 0; w < 5; ++w) {
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:pso];
                [ce setBuffer:buf offset:0u atIndex:0u];
                [ce dispatchThreads:MTLSizeMake(64u, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(64u, 1u, 1u)];
                [ce endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                if (!check_cb(cb, "cpu_submit_us warmup")) return 1;
            }
            std::vector<double> samples;
            samples.reserve(200u);
            for (int i = 0; i < 200; ++i) {
                const double t0 = mono_ms();
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:pso];
                [ce setBuffer:buf offset:0u atIndex:0u];
                [ce dispatchThreads:MTLSizeMake(64u, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(64u, 1u, 1u)];
                [ce endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                const double t1 = mono_ms();
                if (!check_cb(cb, "cpu_submit_us")) return 1;
                samples.push_back((t1 - t0) * 1000.0);
            }
            const uint32_t *p = static_cast<const uint32_t *>(buf.contents);
            if (p[0] != 0x1234u || p[63] != (63u + 0x1234u)) {
                fprintf(stderr, "[FAIL] cpu_submit_us verify p[0]=0x%x p[63]=0x%x\n", p[0], p[63]);
                return 1;
            }
            printf("[BENCH] %-24s median=%8.1f us/CB   mean=%8.1f us/CB   [PASS]\n",
                   "cpu_submit_us", median_val(samples), mean_val(samples));
        }

        /* 2. multi_dispatch_64_ms: 64 back-to-back dispatches in 1 CB */
        @autoreleasepool {
            id<MTLComputePipelineState> pso = make_cpso(dev, cLib, @"k_inc_u32");
            const NSUInteger N = 4096u;
            id<MTLBuffer> buf = [dev newBufferWithLength:N * 4u options:MTLResourceStorageModeShared];
            if (!pso || !buf) return 1;
            std::vector<double> samples;
            for (int it = 0; it < 12; ++it) {
                memset(buf.contents, 0, N * 4u);
                const double t0 = mono_ms();
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:pso];
                [ce setBuffer:buf offset:0u atIndex:0u];
                for (int d = 0; d < 64; ++d) {
                    [ce dispatchThreads:MTLSizeMake(N, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(64u, 1u, 1u)];
                }
                [ce endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                const double t1 = mono_ms();
                if (!check_cb(cb, "multi_dispatch_64_ms")) return 1;
                const uint32_t *p = static_cast<const uint32_t *>(buf.contents);
                if (p[0] != 64u || p[N - 1u] != 64u) {
                    fprintf(stderr, "[FAIL] multi_dispatch_64_ms verify p[0]=%u p[end]=%u\n", p[0], p[N - 1u]);
                    return 1;
                }
                if (it >= 2) samples.push_back(t1 - t0);
            }
            const double med = median_val(samples);
            printf("[BENCH] %-24s median=%8.3f ms      (%7.2f us/disp) [PASS]\n",
                   "multi_dispatch_64_ms", med, (med * 1000.0) / 64.0);
        }

        /* 3. compute_alu_gflops: 1M float4 x 64 FMA x 4 dispatches = 2.048 GFLOPs */
        @autoreleasepool {
            id<MTLComputePipelineState> pso = make_cpso(dev, cLib, @"k_alu_fma");
            const NSUInteger N = 1024u * 1024u;
            id<MTLBuffer> buf = [dev newBufferWithLength:N * 16u options:MTLResourceStorageModeShared];
            if (!pso || !buf) return 1;
            std::vector<double> samples;
            for (int it = 0; it < 9; ++it) {
                const double t0 = mono_ms();
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:pso];
                [ce setBuffer:buf offset:0u atIndex:0u];
                for (int d = 0; d < 4; ++d) {
                    [ce dispatchThreads:MTLSizeMake(N, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(256u, 1u, 1u)];
                }
                [ce endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                const double t1 = mono_ms();
                if (!check_cb(cb, "compute_alu_gflops")) return 1;
                if (it >= 2) samples.push_back(t1 - t0);
            }
            const float *p = static_cast<const float *>(buf.contents);
            float exp = 1.0001f;
            for (int i = 0; i < 64; ++i) exp = exp * 0.9999f + 0.0001f;
            if (fabsf(p[0] - exp) > 1e-3f) {
                fprintf(stderr, "[FAIL] compute_alu_gflops verify got=%f exp=%f\n", p[0], exp);
                return 1;
            }
            const double med = median_val(samples);
            const double gflops = 2.048 / (med / 1000.0);
            printf("[BENCH] %-24s median=%8.3f ms      (%8.1f GFLOP/s) [PASS]\n",
                   "compute_alu_gflops", med, gflops);
        }

        /* 4. compute_bw_gbs: 16 MiB float4 SAXPY (32 MiB traffic) */
        @autoreleasepool {
            id<MTLComputePipelineState> pso = make_cpso(dev, cLib, @"k_saxpy");
            const NSUInteger N = 1024u * 1024u;
            const NSUInteger bytes = N * 16u;
            id<MTLBuffer> bx = [dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
            id<MTLBuffer> by = [dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
            if (!pso || !bx || !by) return 1;
            float *xp = static_cast<float *>(bx.contents);
            for (NSUInteger i = 0u; i < N * 4u; ++i) xp[i] = 2.0f;
            const float a = 3.0f;
            std::vector<double> samples;
            for (int it = 0; it < 12; ++it) {
                const double t0 = mono_ms();
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:pso];
                [ce setBuffer:bx offset:0u atIndex:0u];
                [ce setBuffer:by offset:0u atIndex:1u];
                [ce setBytes:&a length:sizeof(a) atIndex:2u];
                [ce dispatchThreads:MTLSizeMake(N, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(256u, 1u, 1u)];
                [ce endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                const double t1 = mono_ms();
                if (!check_cb(cb, "compute_bw_gbs")) return 1;
                if (it >= 2) samples.push_back(t1 - t0);
            }
            const float *yp = static_cast<const float *>(by.contents);
            if (fabsf(yp[0] - 7.0f) > 1e-4f || fabsf(yp[N * 4u - 1u] - 7.0f) > 1e-4f) {
                fprintf(stderr, "[FAIL] compute_bw_gbs verify got=%f/%f exp=7.0\n", yp[0], yp[N * 4u - 1u]);
                return 1;
            }
            const double med = median_val(samples);
            const double gbs = (static_cast<double>(bytes * 2u) / 1.0e9) / (med / 1000.0);
            printf("[BENCH] %-24s median=%8.3f ms      (%8.2f GB/s)    [PASS]\n",
                   "compute_bw_gbs", med, gbs);
        }

        /* 5. compute_lds_ms: 1M floats parallel reduction using threadgroup LDS + barriers */
        @autoreleasepool {
            id<MTLComputePipelineState> pso = make_cpso(dev, cLib, @"k_reduce_lds");
            const NSUInteger N = 1024u * 1024u;
            const NSUInteger nTG = N / 256u;
            id<MTLBuffer> bi = [dev newBufferWithLength:N * 4u options:MTLResourceStorageModeShared];
            id<MTLBuffer> bo = [dev newBufferWithLength:nTG * 4u options:MTLResourceStorageModeShared];
            if (!pso || !bi || !bo) return 1;
            float *ip = static_cast<float *>(bi.contents);
            for (NSUInteger i = 0u; i < N; ++i) ip[i] = 1.0f;
            std::vector<double> samples;
            for (int it = 0; it < 12; ++it) {
                const double t0 = mono_ms();
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:pso];
                [ce setBuffer:bi offset:0u atIndex:0u];
                [ce setBuffer:bo offset:0u atIndex:1u];
                [ce dispatchThreads:MTLSizeMake(N, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(256u, 1u, 1u)];
                [ce endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                const double t1 = mono_ms();
                if (!check_cb(cb, "compute_lds_ms")) return 1;
                if (it >= 2) samples.push_back(t1 - t0);
            }
            const float *op = static_cast<const float *>(bo.contents);
            double total = 0.0;
            for (NSUInteger i = 0u; i < nTG; ++i) total += op[i];
            if (fabs(total - static_cast<double>(N)) > 1.0) {
                fprintf(stderr, "[FAIL] compute_lds_ms verify sum=%f exp=%lu\n", total, static_cast<unsigned long>(N));
                return 1;
            }
            printf("[BENCH] %-24s median=%8.3f ms      (sum=%.0f)     [PASS]\n",
                   "compute_lds_ms", median_val(samples), total);
        }

        /* 6. img_sobel_1080p_fps: 1920x1080 BGRA8 texture2d read+write 3x3 Sobel */
        @autoreleasepool {
            id<MTLComputePipelineState> pso = make_cpso(dev, cLib, @"k_sobel_1080p");
            const NSUInteger W = 1920u, H = 1080u;
            MTLTextureDescriptor *td =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                   width:W height:H mipmapped:NO];
            td.storageMode = MTLStorageModeShared;
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            id<MTLTexture> src = [dev newTextureWithDescriptor:td];
            id<MTLTexture> dst = [dev newTextureWithDescriptor:td];
            if (!pso || !src || !dst) return 1;
            std::vector<uint32_t> img(W * H, 0xFF000000u);
            for (NSUInteger y = 0u; y < H; ++y) {
                for (NSUInteger x = W / 2u; x < W; ++x) {
                    img[y * W + x] = 0xFFFFFFFFu;
                }
            }
            [src replaceRegion:MTLRegionMake2D(0u, 0u, W, H) mipmapLevel:0u
                     withBytes:img.data() bytesPerRow:W * 4u];
            std::vector<double> samples;
            for (int it = 0; it < 12; ++it) {
                const double t0 = mono_ms();
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:pso];
                [ce setTexture:src atIndex:0u];
                [ce setTexture:dst atIndex:1u];
                [ce dispatchThreads:MTLSizeMake(W, H, 1u) threadsPerThreadgroup:MTLSizeMake(16u, 8u, 1u)];
                [ce endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                const double t1 = mono_ms();
                if (!check_cb(cb, "img_sobel_1080p_fps")) return 1;
                if (it >= 2) samples.push_back(t1 - t0);
            }
            uint32_t edgePx = 0u;
            [dst getBytes:&edgePx bytesPerRow:W * 4u
               fromRegion:MTLRegionMake2D(W / 2u, H / 2u, 1u, 1u) mipmapLevel:0u];
            if ((edgePx & 0xFFu) < 200u) {
                fprintf(stderr, "[FAIL] img_sobel_1080p_fps verify edgePx=0x%08x\n", edgePx);
                return 1;
            }
            const double med = median_val(samples);
            printf("[BENCH] %-24s median=%8.3f ms      (%8.1f FPS)     [PASS]\n",
                   "img_sobel_1080p_fps", med, 1000.0 / med);
        }

        /* 7. gfx_quads_1080p_fps: 128 indexed textured quads w/ Depth32F + alpha blend */
        @autoreleasepool {
            id<MTLLibrary> gLib = [dev newLibraryWithSource:kBenchGfxSrc options:nil error:&err];
            if (!gLib) {
                fprintf(stderr, "[FAIL] gfx lib compile: %s\n",
                        err ? err.localizedDescription.UTF8String : "nil");
                return 1;
            }
            MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
            vd.attributes[0].format = MTLVertexFormatFloat4;
            vd.attributes[0].offset = 0u;
            vd.attributes[0].bufferIndex = 0u;
            vd.attributes[1].format = MTLVertexFormatFloat2;
            vd.attributes[1].offset = 16u;
            vd.attributes[1].bufferIndex = 0u;
            vd.layouts[0].stride = 32u;
            vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;

            MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
            rpd.vertexFunction = [gLib newFunctionWithName:@"vs_quad"];
            rpd.fragmentFunction = [gLib newFunctionWithName:@"fs_quad"];
            rpd.vertexDescriptor = vd;
            rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            rpd.colorAttachments[0].blendingEnabled = YES;
            rpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
            rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            rpd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
            rpd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
            if (!rpso) {
                fprintf(stderr, "[FAIL] gfx pso: %s\n", err ? err.localizedDescription.UTF8String : "nil");
                return 1;
            }

            MTLDepthStencilDescriptor *dsd = [[MTLDepthStencilDescriptor alloc] init];
            dsd.depthCompareFunction = MTLCompareFunctionLessEqual;
            dsd.depthWriteEnabled = YES;
            id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

            const NSUInteger W = 1920u, H = 1080u;
            MTLTextureDescriptor *rtd =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                   width:W height:H mipmapped:NO];
            rtd.storageMode = MTLStorageModeShared;
            rtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> rt = [dev newTextureWithDescriptor:rtd];

            MTLTextureDescriptor *dtd =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                   width:W height:H mipmapped:NO];
            dtd.storageMode = MTLStorageModePrivate;
            dtd.usage = MTLTextureUsageRenderTarget;
            id<MTLTexture> dt = [dev newTextureWithDescriptor:dtd];

            MTLTextureDescriptor *ttd =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                   width:64u height:64u mipmapped:NO];
            ttd.storageMode = MTLStorageModeShared;
            ttd.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:ttd];
            std::vector<uint32_t> tpx(64u * 64u, 0xFF33AAEEu); /* R=0xEE,G=0xAA,B=0x33 */
            [tex replaceRegion:MTLRegionMake2D(0u, 0u, 64u, 64u) mipmapLevel:0u
                     withBytes:tpx.data() bytesPerRow:64u * 4u];

            MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
            sd.minFilter = MTLSamplerMinMagFilterLinear;
            sd.magFilter = MTLSamplerMinMagFilterLinear;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];

            struct Vert { float x, y, z, w, u, v, pad0, pad1; };
            constexpr NSUInteger kQuads = 128u;
            std::vector<Vert> verts;
            std::vector<uint16_t> idxs;
            verts.reserve(kQuads * 4u);
            idxs.reserve(kQuads * 6u);
            for (NSUInteger i = 0u; i < kQuads; ++i) {
                const float z = 0.9f - 0.005f * static_cast<float>(i);
                const uint16_t b = static_cast<uint16_t>(i * 4u);
                verts.push_back({ -1.0f, -1.0f, z, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f });
                verts.push_back({  1.0f, -1.0f, z, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f });
                verts.push_back({  1.0f,  1.0f, z, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f });
                verts.push_back({ -1.0f,  1.0f, z, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f });
                idxs.push_back(b + 0u); idxs.push_back(b + 1u); idxs.push_back(b + 2u);
                idxs.push_back(b + 0u); idxs.push_back(b + 2u); idxs.push_back(b + 3u);
            }
            id<MTLBuffer> vbuf = [dev newBufferWithBytes:verts.data()
                                                  length:verts.size() * sizeof(Vert)
                                                 options:MTLResourceStorageModeShared];
            id<MTLBuffer> ibuf = [dev newBufferWithBytes:idxs.data()
                                                  length:idxs.size() * sizeof(uint16_t)
                                                 options:MTLResourceStorageModeShared];
            if (!rt || !dt || !tex || !smp || !vbuf || !ibuf || !dss) return 1;

            std::vector<double> samples;
            for (int it = 0; it < 12; ++it) {
                const double t0 = mono_ms();
                MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = rt;
                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
                pass.depthAttachment.texture = dt;
                pass.depthAttachment.loadAction = MTLLoadActionClear;
                pass.depthAttachment.storeAction = MTLStoreActionDontCare;
                pass.depthAttachment.clearDepth = 1.0;

                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:pass];
                [re setRenderPipelineState:rpso];
                [re setDepthStencilState:dss];
                [re setVertexBuffer:vbuf offset:0u atIndex:0u];
                [re setFragmentTexture:tex atIndex:0u];
                [re setFragmentSamplerState:smp atIndex:0u];
                [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                               indexCount:idxs.size()
                                indexType:MTLIndexTypeUInt16
                              indexBuffer:ibuf
                        indexBufferOffset:0u];
                [re endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                const double t1 = mono_ms();
                if (!check_cb(cb, "gfx_quads_1080p_fps")) return 1;
                if (it >= 2) samples.push_back(t1 - t0);
            }
            uint32_t px = 0u;
            [rt getBytes:&px bytesPerRow:W * 4u
              fromRegion:MTLRegionMake2D(W / 2u, H / 2u, 1u, 1u) mipmapLevel:0u];
            if ((px & 0x00FFFFFFu) == 0u) {
                fprintf(stderr, "[FAIL] gfx_quads_1080p_fps verify px=0x%08x\n", px);
                return 1;
            }
            const double med = median_val(samples);
            printf("[BENCH] %-24s median=%8.3f ms      (%8.1f FPS)     [PASS]\n",
                   "gfx_quads_1080p_fps", med, 1000.0 / med);
        }

        /* 8. coreimage_1080p_fps: 1920x1080 CIGaussianBlur(4.0) + CIColorControls */
        @autoreleasepool {
            const NSUInteger W = 1920u, H = 1080u;
            std::vector<uint8_t> src(W * H * 4u, 0u);
            for (NSUInteger y = 0u; y < H; ++y) {
                for (NSUInteger x = 0u; x < W; ++x) {
                    const bool hi = (((x / 64u) + (y / 64u)) & 1u) != 0u;
                    const uint8_t v = hi ? 240u : 20u;
                    const size_t idx = (y * W + x) * 4u;
                    src[idx + 0u] = v; src[idx + 1u] = v; src[idx + 2u] = v; src[idx + 3u] = 255u;
                }
            }
            NSData *srcData = [NSData dataWithBytes:src.data() length:src.size()];
            CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            CIImage *img = [CIImage imageWithBitmapData:srcData
                                            bytesPerRow:W * 4u
                                                   size:CGSizeMake(W, H)
                                                 format:kCIFormatRGBA8
                                             colorSpace:cs];
            CIFilter *blur = [CIFilter filterWithName:@"CIGaussianBlur"];
            [blur setValue:img forKey:kCIInputImageKey];
            [blur setValue:@4.0 forKey:kCIInputRadiusKey];
            CIFilter *cc = [CIFilter filterWithName:@"CIColorControls"];
            [cc setValue:blur.outputImage forKey:kCIInputImageKey];
            [cc setValue:@1.05 forKey:kCIInputSaturationKey];
            CIImage *finalImg = [cc.outputImage imageByCroppingToRect:CGRectMake(0, 0, W, H)];
            CIContext *ctx = [CIContext contextWithMTLDevice:dev
                                                     options:@{
                                                         kCIContextWorkingColorSpace: (__bridge id)cs,
                                                         kCIContextOutputColorSpace: (__bridge id)cs,
                                                         kCIContextCacheIntermediates: @NO,
                                                     }];
            MTLTextureDescriptor *td =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                   width:W height:H mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            td.storageMode = MTLStorageModeShared;
            id<MTLTexture> outTex = [dev newTextureWithDescriptor:td];
            if (!ctx || !finalImg || !outTex) {
                CGColorSpaceRelease(cs);
                fprintf(stderr, "[FAIL] coreimage_1080p_fps setup failed\n");
                return 1;
            }
            std::vector<double> samples;
            for (int it = 0; it < 6; ++it) {
                const double t0 = mono_ms();
                id<MTLCommandBuffer> cb = [q commandBuffer];
                [ctx render:finalImg toMTLTexture:outTex commandBuffer:cb
                     bounds:CGRectMake(0, 0, W, H) colorSpace:cs];
                [cb commit];
                [cb waitUntilCompleted];
                const double t1 = mono_ms();
                if (!check_cb(cb, "coreimage_1080p_fps")) {
                    CGColorSpaceRelease(cs);
                    return 1;
                }
                if (it >= 1) samples.push_back(t1 - t0);
            }
            CGColorSpaceRelease(cs);
            uint32_t edge = 0u;
            [outTex getBytes:&edge bytesPerRow:W * 4u
                  fromRegion:MTLRegionMake2D(64u, 64u, 1u, 1u) mipmapLevel:0u];
            const uint8_t b = edge & 0xFFu;
            if (b < 40u || b > 220u) {
                fprintf(stderr, "[FAIL] coreimage_1080p_fps verify edgeB=%u (expect blur midtone)\n", b);
                return 1;
            }
            const double med = median_val(samples);
            printf("[BENCH] %-24s median=%8.3f ms      (%8.1f FPS)     [PASS]\n",
                   "coreimage_1080p_fps", med, 1000.0 / med);
        }

        const uint32_t postKills = read_hang_kills();
        print_gpu_health("post");
        if (postKills != preKills) {
            fprintf(stderr, "[FAIL] GPU hang kills increased: pre=%u post=%u\n", preKills, postKills);
            return 1;
        }
        printf("STATUS: ALL 8 BENCHMARKS PASSED (%s)\n", modeName);
    }
    return 0;
}
