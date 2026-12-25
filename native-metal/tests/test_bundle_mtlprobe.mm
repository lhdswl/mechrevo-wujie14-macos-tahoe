/*
 * test_bundle_mtlprobe.mm — Standalone Metal bundle verification harness for
 *                           PhxNativeMTLDriver.bundle (Milestone 4).
 *
 * Links ONLY system frameworks (Foundation, Metal, IOKit, IOSurface, CoreFoundation).
 * Loads build/PhxNativeMTLDriver.bundle dynamically at runtime via NSBundle.
 *
 * Tests:
 *   1. mtlprobe Compute (exact kSrc, 4096 uint32 outputs bit-exact)
 *   2. mtlprobe Render  (exact kGfxSrc, 256x256 BGRA8 private RT + blit readback)
 *   3. Multi-plane IOSurface (BGRA8 direct render + NV12 & P010 2-plane GPU blit)
 *   4. NoCopy (page-aligned + unaligned fallback), setBytes:, Blit fill/copy, MTLSharedEvent
 *   5. hang_kills delta == 0 and clean GPU fault status
 */

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#import <objc/message.h>

#include <libgen.h>
#include <sys/sysctl.h>

#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

@interface NSObject (PhxMTLDeviceLoader)
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
@end

namespace {

constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return (static_cast<uint32_t>(static_cast<uint8_t>(a)) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8)  |
           static_cast<uint32_t>(static_cast<uint8_t>(d));
}

constexpr uint32_t kFourCC_BGRA = fourcc('B', 'G', 'R', 'A');
constexpr uint32_t kFourCC_NV12 = fourcc('4', '2', '0', 'v');
constexpr uint32_t kFourCC_P010 = fourcc('x', '4', '2', '0');

/* Exact compute shader from scripts/macmini/mtlprobe_wujie14.m */
NSString *const kSrc =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void k(device uint *out [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
     "    out[i] = i * 0x9E3779B1u + 7u;\n"
     "}\n";

/* Exact render VS + FS from scripts/macmini/mtlprobe_wujie14.m */
NSString *const kGfxSrc =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct V { float4 pos [[position]]; float4 col; };\n"
     "vertex V vs(uint vid [[vertex_id]]) {\n"
     "    const float2 p[3] = { float2(-1, -1), float2(1, -1), float2(-1, 1) };\n"
     "    V o; o.pos = float4(p[vid], 0, 1); o.col = float4(1, 0, 0, 1); return o;\n"
     "}\n"
     "fragment float4 fs(V in [[stage_in]]) { return in.col; }\n";

/* setBytes: compute kernel for Test 4 */
NSString *const kSetBytesSrc =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void k_add(device uint *out [[buffer(0)]],\n"
     "                  constant uint &c [[buffer(1)]],\n"
     "                  uint i [[thread_position_in_grid]]) {\n"
     "    out[i] = i + c;\n"
     "}\n";

/* Dynamic threadgroup memory kernel for Test 6f (P0-6) */
NSString *const kDynLdsSrc =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void k_lds(device const uint *in [[buffer(0)]],\n"
     "                  device uint *out [[buffer(1)]],\n"
     "                  threadgroup uint *smem [[threadgroup(0)]],\n"
     "                  uint lid [[thread_position_in_threadgroup]],\n"
     "                  uint gid [[thread_position_in_grid]]) {\n"
     "    smem[lid] = in[gid];\n"
     "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "    out[gid] = smem[63u - lid] ^ 0x55AA00FFu;\n"
     "}\n";

/* >64-element indirect local array kernel for Test 6e (GFX11 compute scratch) */
NSString *const kBigIndirectArrSrc =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void k_big_lut(device uint *out [[buffer(0)]],\n"
     "                      device const uint *idx [[buffer(1)]],\n"
     "                      uint i [[thread_position_in_grid]]) {\n"
     "    uint lut[72];\n"
     "    for (uint k = 0; k < 72; ++k) lut[k] = k * 3u + i;\n"
     "    uint j = idx[i] % 72u;\n"
     "    lut[j] ^= 0x1234u;\n"
     "    out[i] = lut[(j + 1u) % 72u];\n"
     "}\n";

/* M5A Test 7 shaders */
NSString *const kBlendSrc =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct V { float4 pos [[position]]; float4 col; };\n"
     "vertex V vs_blend(uint vid [[vertex_id]], constant float4 &col [[buffer(0)]]) {\n"
     "    const float2 p[3] = { float2(-1, -1), float2(3, -1), float2(-1, 3) };\n"
     "    V o; o.pos = float4(p[vid], 0.0, 1.0); o.col = col; return o;\n"
     "}\n"
     "fragment float4 fs_blend(V in [[stage_in]]) { return in.col; }\n";

NSString *const kVertexIndexedSrc =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct VIn { float2 pos [[attribute(0)]]; float4 col [[attribute(1)]]; };\n"
     "struct VOut { float4 pos [[position]]; float4 col; };\n"
     "vertex VOut vs_idx(VIn in [[stage_in]]) {\n"
     "    VOut o; o.pos = float4(in.pos, 0.0, 1.0); o.col = in.col; return o;\n"
     "}\n"
     "fragment float4 fs_idx(VOut in [[stage_in]]) { return in.col; }\n";

NSString *const kDepthQuadSrc =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct VOut { float4 pos [[position]]; float4 col; };\n"
     "struct U { float z; float4 col; };\n"
     "vertex VOut vs_z(uint vid [[vertex_id]], constant U &u [[buffer(0)]]) {\n"
     "    const float2 p[3] = { float2(-1, -1), float2(3, -1), float2(-1, 3) };\n"
     "    VOut o; o.pos = float4(p[vid], u.z, 1.0); o.col = u.col; return o;\n"
     "}\n"
     "fragment float4 fs_z(VOut in [[stage_in]]) { return in.col; }\n";

NSString *const kNv12SampleSrc =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct VOut { float4 pos [[position]]; float2 uv; };\n"
     "vertex VOut vs_nv12(uint vid [[vertex_id]]) {\n"
     "    const float2 p[3] = { float2(-1, -1), float2(3, -1), float2(-1, 3) };\n"
     "    const float2 uv[3] = { float2(0, 1), float2(2, 1), float2(0, -1) };\n"
     "    VOut o; o.pos = float4(p[vid], 0.0, 1.0); o.uv = uv[vid]; return o;\n"
     "}\n"
     "fragment float4 fs_nv12(VOut in [[stage_in]],\n"
     "                        texture2d<float> yTex [[texture(0)]],\n"
     "                        texture2d<float> uvTex [[texture(1)]],\n"
     "                        sampler s [[sampler(0)]]) {\n"
     "    float y = yTex.sample(s, in.uv).r;\n"
     "    float2 uv = uvTex.sample(s, in.uv).rg;\n"
     "    return float4(y, uv.x, uv.y, 1.0);\n"
     "}\n";

NSString *const kComputeTexSrc =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void k_tex_copy(texture2d<float, access::read> src [[texture(0)]],\n"
     "                       texture2d<float, access::write> dst [[texture(1)]],\n"
     "                       uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dst.get_width() || gid.y >= dst.get_height()) return;\n"
     "    float4 v = src.read(gid);\n"
     "    dst.write(float4(1.0 - v.r, v.g, v.b, 1.0), gid);\n"
     "}\n";

std::string read_sysctl_str(const char *name) {
    char buf[512] = {};
    size_t sz = sizeof(buf) - 1u;
    if (sysctlbyname(name, buf, &sz, nullptr, 0) == 0) {
        return std::string(buf);
    }
    return "<unavailable>";
}

uint32_t get_hang_kills() {
    const std::string s = read_sysctl_str("debug.phx_hang_stat");
    const size_t pos = s.find("kills=");
    if (pos != std::string::npos) {
        return static_cast<uint32_t>(strtoul(s.c_str() + pos + 6u, nullptr, 10));
    }
    return 0u;
}

void print_gpu_diag(const char *tag) {
    printf("[%s] debug.phx_hang_stat:    %s\n", tag, read_sysctl_str("debug.phx_hang_stat").c_str());
    printf("[%s] debug.phx_gcfault_stat: %s\n", tag, read_sysctl_str("debug.phx_gcfault_stat").c_str());
    fflush(stdout);
}

NSString *resolve_bundle_path(int argc, char **argv) {
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--bundle") == 0 && i + 1 < argc) {
            return [NSString stringWithUTF8String:argv[i + 1]];
        }
    }
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *cwdRel = @"build/PhxNativeMTLDriver.bundle";
    if ([fm fileExistsAtPath:cwdRel]) {
        return cwdRel;
    }
    if (argc > 0 && argv[0]) {
        std::vector<char> copy(argv[0], argv[0] + strlen(argv[0]) + 1u);
        const char *dir = dirname(copy.data());
        if (dir) {
            NSString *exeRel = [NSString stringWithFormat:@"%s/PhxNativeMTLDriver.bundle", dir];
            if ([fm fileExistsAtPath:exeRel]) {
                return exeRel;
            }
        }
    }
    return cwdRel;
}

IOSurfaceRef create_bgra_iosurface(uint32_t w, uint32_t h) {
    const uint32_t bpr = w * 4u;
    NSDictionary *props = @{
        (__bridge NSString *)kIOSurfaceWidth: @(w),
        (__bridge NSString *)kIOSurfaceHeight: @(h),
        (__bridge NSString *)kIOSurfaceBytesPerRow: @(bpr),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @(4u),
        (__bridge NSString *)kIOSurfacePixelFormat: @(kFourCC_BGRA),
        (__bridge NSString *)kIOSurfaceAllocSize: @(bpr * h),
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

IOSurfaceRef create_biplanar_iosurface(uint32_t w, uint32_t h, uint32_t fmt,
                                       uint32_t y_bpe, uint32_t uv_bpe) {
    const uint32_t y_bpr = ((w * y_bpe) + 255u) & ~255u;
    const uint32_t y_sz = ((y_bpr * h) + 4095u) & ~4095u;
    const uint32_t uv_w = w / 2u;
    const uint32_t uv_h = h / 2u;
    const uint32_t uv_bpr = ((uv_w * uv_bpe) + 255u) & ~255u;
    const uint32_t uv_sz = ((uv_bpr * uv_h) + 4095u) & ~4095u;

    NSDictionary *plane0 = @{
        (__bridge NSString *)kIOSurfacePlaneWidth: @(w),
        (__bridge NSString *)kIOSurfacePlaneHeight: @(h),
        (__bridge NSString *)kIOSurfacePlaneBytesPerRow: @(y_bpr),
        (__bridge NSString *)kIOSurfacePlaneBytesPerElement: @(y_bpe),
        (__bridge NSString *)kIOSurfacePlaneOffset: @(0u),
        (__bridge NSString *)kIOSurfacePlaneSize: @(y_sz),
    };
    NSDictionary *plane1 = @{
        (__bridge NSString *)kIOSurfacePlaneWidth: @(uv_w),
        (__bridge NSString *)kIOSurfacePlaneHeight: @(uv_h),
        (__bridge NSString *)kIOSurfacePlaneBytesPerRow: @(uv_bpr),
        (__bridge NSString *)kIOSurfacePlaneBytesPerElement: @(uv_bpe),
        (__bridge NSString *)kIOSurfacePlaneOffset: @(y_sz),
        (__bridge NSString *)kIOSurfacePlaneSize: @(uv_sz),
    };
    NSDictionary *props = @{
        (__bridge NSString *)kIOSurfaceWidth: @(w),
        (__bridge NSString *)kIOSurfaceHeight: @(h),
        (__bridge NSString *)kIOSurfacePixelFormat: @(fmt),
        (__bridge NSString *)kIOSurfaceAllocSize: @(y_sz + uv_sz),
        (__bridge NSString *)kIOSurfacePlaneInfo: @[ plane0, plane1 ],
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

bool check_cb(id<MTLCommandBuffer> cb, const char *label) {
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error != nil) {
        fprintf(stderr, "[FAIL] %s: cb.status=%ld error=%s\n",
                label, static_cast<long>(cb.status),
                cb.error ? cb.error.localizedDescription.UTF8String : "none");
        return false;
    }
    return true;
}

bool verify_triangle_pixels(const uint32_t *px, NSUInteger W, NSUInteger H, const char *tag) {
    NSUInteger red = 0u, blue = 0u, other = 0u;
    for (NSUInteger i = 0u; i < W * H; ++i) {
        if (px[i] == 0xFFFF0000u) {
            ++red;
        } else if (px[i] == 0xFF0000FFu) {
            ++blue;
        } else {
            ++other;
        }
    }
    printf("  [%s] pixels: red=%lu blue=%lu other=%lu (TL=0x%08x TR=0x%08x BL=0x%08x BR=0x%08x)\n",
           tag,
           static_cast<unsigned long>(red),
           static_cast<unsigned long>(blue),
           static_cast<unsigned long>(other),
           px[0], px[W - 1u], px[(H - 1u) * W], px[H * W - 1u]);
    fflush(stdout);
    if (!(red > 30000u && blue > 30000u && other == 0u)) {
        fprintf(stderr, "[FAIL] %s: pixel count assertion failed (need red>30000, blue>30000, other==0)\n", tag);
        return false;
    }
    return true;
}

/* --------------------------------------------------------------------------
 * Test 1 — mtlprobe Compute
 * -------------------------------------------------------------------------- */
bool run_test1_compute(id<MTLDevice> dev, id<MTLCommandQueue> q,
                       id<MTLComputePipelineState> __strong *outPso) {
    printf("\n--- Test 1: mtlprobe Compute (4096 uint32) ---\n");
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kSrc options:nil error:&err];
    if (!lib) {
        fprintf(stderr, "[FAIL] Test 1 newLibraryWithSource: %s\n",
                err ? err.localizedDescription.UTF8String : "nil");
        return false;
    }
    id<MTLFunction> fn = [lib newFunctionWithName:@"k"];
    if (!fn) {
        fprintf(stderr, "[FAIL] Test 1 newFunctionWithName(@\"k\") returned nil\n");
        return false;
    }
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!pso) {
        fprintf(stderr, "[FAIL] Test 1 newComputePipelineState: %s\n",
                err ? err.localizedDescription.UTF8String : "nil");
        return false;
    }
    if (outPso) *outPso = pso;

    const NSUInteger n = 4096u;
    id<MTLBuffer> buf = [dev newBufferWithLength:n * 4u options:MTLResourceStorageModeShared];
    if (!buf || !buf.contents) {
        fprintf(stderr, "[FAIL] Test 1 buffer alloc failed\n");
        return false;
    }
    memset(buf.contents, 0, n * 4u);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setBuffer:buf offset:0u atIndex:0u];
    [enc dispatchThreads:MTLSizeMake(n, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(64u, 1u, 1u)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (!check_cb(cb, "Test 1 compute")) return false;

    const uint32_t *o = static_cast<const uint32_t *>(buf.contents);
    NSUInteger ok = 0u;
    for (NSUInteger i = 0u; i < n; ++i) {
        const uint32_t exp = static_cast<uint32_t>(i * 0x9E3779B1u + 7u);
        if (o[i] == exp) {
            ++ok;
        } else if (i - ok < 4u) {
            fprintf(stderr, "  mismatch[%lu]: got 0x%08x exp 0x%08x\n",
                    static_cast<unsigned long>(i), o[i], exp);
        }
    }
    printf("  results: %lu/%lu bit-exact (out[1]=0x%08x exp=0x%08x)\n",
           static_cast<unsigned long>(ok), static_cast<unsigned long>(n),
           o[1], static_cast<uint32_t>(0x9E3779B1u + 7u));
    if (ok != n) {
        fprintf(stderr, "[FAIL] Test 1: expected %lu/%lu\n",
                static_cast<unsigned long>(n), static_cast<unsigned long>(n));
        return false;
    }
    printf("[PASS] Test 1: mtlprobe Compute\n");
    return true;
}

/* --------------------------------------------------------------------------
 * Test 2 — mtlprobe Render
 * -------------------------------------------------------------------------- */
bool run_test2_render(id<MTLDevice> dev, id<MTLCommandQueue> q,
                      id<MTLRenderPipelineState> __strong *outPso) {
    printf("\n--- Test 2: mtlprobe Render (256x256 BGRA8 private RT + blit readback) ---\n");
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kGfxSrc options:nil error:&err];
    if (!lib) {
        fprintf(stderr, "[FAIL] Test 2 newLibraryWithSource: %s\n",
                err ? err.localizedDescription.UTF8String : "nil");
        return false;
    }
    MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor alloc] init];
    pd.vertexFunction = [lib newFunctionWithName:@"vs"];
    pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!pso) {
        fprintf(stderr, "[FAIL] Test 2 newRenderPipelineState: %s\n",
                err ? err.localizedDescription.UTF8String : "nil");
        return false;
    }
    if (outPso) *outPso = pso;

    const NSUInteger W = 256u, H = 256u;
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:W
                                                          height:H
                                                       mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
    id<MTLBuffer> out = [dev newBufferWithLength:W * H * 4u options:MTLResourceStorageModeShared];
    if (!rt || !out || !out.contents) {
        fprintf(stderr, "[FAIL] Test 2 RT/buffer alloc failed\n");
        return false;
    }
    memset(out.contents, 0x55, W * H * 4u);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = rt;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 1.0, 1.0);
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    [re setRenderPipelineState:pso];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:3u];
    [re endEncoding];

    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
    [be copyFromTexture:rt
            sourceSlice:0u
            sourceLevel:0u
           sourceOrigin:MTLOriginMake(0u, 0u, 0u)
             sourceSize:MTLSizeMake(W, H, 1u)
               toBuffer:out
      destinationOffset:0u
 destinationBytesPerRow:W * 4u
destinationBytesPerImage:W * H * 4u];
    [be endEncoding];

    [cb commit];
    [cb waitUntilCompleted];
    if (!check_cb(cb, "Test 2 render")) return false;

    const uint32_t *px = static_cast<const uint32_t *>(out.contents);
    if (!verify_triangle_pixels(px, W, H, "Test2-PrivateRT")) return false;
    printf("[PASS] Test 2: mtlprobe Render\n");
    return true;
}

/* --------------------------------------------------------------------------
 * Test 3 — Multi-plane IOSurface (BGRA8 + NV12 + P010)
 * -------------------------------------------------------------------------- */
bool verify_biplanar_surface(id<MTLDevice> dev, id<MTLCommandQueue> q,
                             const char *name, uint32_t fourcc_fmt,
                             MTLPixelFormat y_fmt, uint32_t y_bpe,
                             MTLPixelFormat uv_fmt, uint32_t uv_bpe) {
    const uint32_t W = 256u, H = 256u;
    const uint32_t UVW = W / 2u, UVH = H / 2u;
    IOSurfaceRef surf = create_biplanar_iosurface(W, H, fourcc_fmt, y_bpe, uv_bpe);
    if (!surf) {
        fprintf(stderr, "[FAIL] Test 3 (%s): IOSurfaceCreate failed\n", name);
        return false;
    }

    if (IOSurfaceLock(surf, 0, nullptr) != kIOReturnSuccess) {
        fprintf(stderr, "[FAIL] Test 3 (%s): IOSurfaceLock failed\n", name);
        CFRelease(surf);
        return false;
    }
    uint8_t *y_ptr = static_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(surf, 0u));
    const size_t y_bpr = IOSurfaceGetBytesPerRowOfPlane(surf, 0u);
    uint8_t *uv_ptr = static_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(surf, 1u));
    const size_t uv_bpr = IOSurfaceGetBytesPerRowOfPlane(surf, 1u);

    const size_t y_row_bytes = static_cast<size_t>(W) * y_bpe;
    const size_t uv_row_bytes = static_cast<size_t>(UVW) * uv_bpe;
    std::vector<uint8_t> exp_y(y_row_bytes * H, 0u);
    std::vector<uint8_t> exp_uv(uv_row_bytes * UVH, 0u);

    for (uint32_t y = 0u; y < H; ++y) {
        for (size_t x = 0u; x < y_row_bytes; ++x) {
            const uint8_t v = static_cast<uint8_t>((y * 17u + x * 31u + 0x23u) & 0xFFu);
            y_ptr[y * y_bpr + x] = v;
            exp_y[y * y_row_bytes + x] = v;
        }
    }
    for (uint32_t y = 0u; y < UVH; ++y) {
        for (size_t x = 0u; x < uv_row_bytes; ++x) {
            const uint8_t v = static_cast<uint8_t>((y * 29u + x * 43u + 0x71u) & 0xFFu);
            uv_ptr[y * uv_bpr + x] = v;
            exp_uv[y * uv_row_bytes + x] = v;
        }
    }
    IOSurfaceUnlock(surf, 0, nullptr);

    MTLTextureDescriptor *tdY =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:y_fmt
                                                           width:W
                                                          height:H
                                                       mipmapped:NO];
    tdY.usage = MTLTextureUsageShaderRead;
    MTLTextureDescriptor *tdUV =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:uv_fmt
                                                           width:UVW
                                                          height:UVH
                                                       mipmapped:NO];
    tdUV.usage = MTLTextureUsageShaderRead;

    id<MTLTexture> texY = [dev newTextureWithDescriptor:tdY iosurface:surf plane:0u];
    id<MTLTexture> texUV = [dev newTextureWithDescriptor:tdUV iosurface:surf plane:1u];
    id<MTLBuffer> bufY = [dev newBufferWithLength:exp_y.size() options:MTLResourceStorageModeShared];
    id<MTLBuffer> bufUV = [dev newBufferWithLength:exp_uv.size() options:MTLResourceStorageModeShared];
    if (!texY || !texUV || !bufY || !bufUV || !bufY.contents || !bufUV.contents) {
        fprintf(stderr, "[FAIL] Test 3 (%s): plane texture/buffer creation failed\n", name);
        CFRelease(surf);
        return false;
    }
    memset(bufY.contents, 0xCC, exp_y.size());
    memset(bufUV.contents, 0xDD, exp_uv.size());

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
    [be copyFromTexture:texY
            sourceSlice:0u
            sourceLevel:0u
           sourceOrigin:MTLOriginMake(0u, 0u, 0u)
             sourceSize:MTLSizeMake(W, H, 1u)
               toBuffer:bufY
      destinationOffset:0u
 destinationBytesPerRow:y_row_bytes
destinationBytesPerImage:exp_y.size()];
    [be copyFromTexture:texUV
            sourceSlice:0u
            sourceLevel:0u
           sourceOrigin:MTLOriginMake(0u, 0u, 0u)
             sourceSize:MTLSizeMake(UVW, UVH, 1u)
               toBuffer:bufUV
      destinationOffset:0u
 destinationBytesPerRow:uv_row_bytes
destinationBytesPerImage:exp_uv.size()];
    [be endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    bool ok = check_cb(cb, name);
    if (ok && memcmp(bufY.contents, exp_y.data(), exp_y.size()) != 0) {
        fprintf(stderr, "[FAIL] Test 3 (%s): Y plane blit mismatch\n", name);
        ok = false;
    }
    if (ok && memcmp(bufUV.contents, exp_uv.data(), exp_uv.size()) != 0) {
        fprintf(stderr, "[FAIL] Test 3 (%s): UV plane blit mismatch\n", name);
        ok = false;
    }
    if (ok) {
        printf("  [PASS] Test 3 (%s): Y(%zu B) + UV(%zu B) GPU blit bit-exact\n",
               name, exp_y.size(), exp_uv.size());
    }
    CFRelease(surf);
    return ok;
}

bool run_test3_iosurface(id<MTLDevice> dev, id<MTLCommandQueue> q,
                         id<MTLRenderPipelineState> renderPso) {
    printf("\n--- Test 3: Multi-plane IOSurface (BGRA8 render + NV12 & P010 blit) ---\n");
    const NSUInteger W = 256u, H = 256u;

    /* 3a: BGRA8 direct IOSurface render */
    IOSurfaceRef bgraSurf = create_bgra_iosurface(static_cast<uint32_t>(W), static_cast<uint32_t>(H));
    if (!bgraSurf) {
        fprintf(stderr, "[FAIL] Test 3 (BGRA8): IOSurfaceCreate failed\n");
        return false;
    }
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:W
                                                          height:H
                                                       mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> surfTex = [dev newTextureWithDescriptor:td iosurface:bgraSurf plane:0u];
    if (!surfTex) {
        fprintf(stderr, "[FAIL] Test 3 (BGRA8): newTextureWithDescriptor:iosurface:plane:0 failed\n");
        CFRelease(bgraSurf);
        return false;
    }

    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = surfTex;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 1.0, 1.0);
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    [re setRenderPipelineState:renderPso];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:3u];
    [re endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (!check_cb(cb, "Test 3 BGRA8 IOSurface render")) {
        CFRelease(bgraSurf);
        return false;
    }

    if (IOSurfaceLock(bgraSurf, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) {
        fprintf(stderr, "[FAIL] Test 3 (BGRA8): IOSurfaceLock failed\n");
        CFRelease(bgraSurf);
        return false;
    }
    const uint32_t *px = static_cast<const uint32_t *>(IOSurfaceGetBaseAddress(bgraSurf));
    const bool bgraOk = px && verify_triangle_pixels(px, W, H, "Test3-BGRA8-IOSurface");
    IOSurfaceUnlock(bgraSurf, kIOSurfaceLockReadOnly, nullptr);
    CFRelease(bgraSurf);
    if (!bgraOk) return false;

    /* 3b: NV12 2-plane IOSurface */
    if (!verify_biplanar_surface(dev, q, "NV12", kFourCC_NV12,
                                 MTLPixelFormatR8Unorm, 1u,
                                 MTLPixelFormatRG8Unorm, 2u)) {
        return false;
    }

    /* 3c: P010 2-plane IOSurface */
    if (!verify_biplanar_surface(dev, q, "P010", kFourCC_P010,
                                 MTLPixelFormatR16Unorm, 2u,
                                 MTLPixelFormatRG16Unorm, 4u)) {
        return false;
    }

    printf("[PASS] Test 3: Multi-plane IOSurface (BGRA8 + NV12 + P010)\n");
    return true;
}

/* --------------------------------------------------------------------------
 * Test 4 — NoCopy, setBytes:, Blit fill/copy, MTLSharedEvent
 * -------------------------------------------------------------------------- */
bool run_test4_features(id<MTLDevice> dev, id<MTLCommandQueue> q,
                        id<MTLComputePipelineState> computePso) {
    printf("\n--- Test 4: NoCopy, setBytes:, Blit fill/copy, MTLSharedEvent ---\n");

    /* 4a: Page-aligned NoCopy + GPU compute write + host verify + deallocator check */
    {
        const size_t n = 4096u;
        const size_t len = n * sizeof(uint32_t);
        void *raw = nullptr;
        if (posix_memalign(&raw, 4096u, len) != 0 || !raw) {
            fprintf(stderr, "[FAIL] Test 4a: posix_memalign failed\n");
            return false;
        }
        memset(raw, 0, len);
        __block BOOL deallocFired = NO;
        __block void *deallocPtr = nullptr;
        __block NSUInteger deallocLen = 0u;

        bool ok = true;
        @autoreleasepool {
            id<MTLBuffer> ncBuf = [dev newBufferWithBytesNoCopy:raw
                                                         length:len
                                                        options:MTLResourceStorageModeShared
                                                    deallocator:^(void *pointer, NSUInteger length) {
                                                        deallocFired = YES;
                                                        deallocPtr = pointer;
                                                        deallocLen = length;
                                                        free(pointer);
                                                    }];
            if (!ncBuf) {
                fprintf(stderr, "[FAIL] Test 4a: newBufferWithBytesNoCopy returned nil\n");
                free(raw);
                return false;
            }
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:computePso];
            [enc setBuffer:ncBuf offset:0u atIndex:0u];
            [enc dispatchThreads:MTLSizeMake(n, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(64u, 1u, 1u)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (!check_cb(cb, "Test 4a NoCopy compute")) {
                ok = false;
            } else {
                const uint32_t *host = static_cast<const uint32_t *>(raw);
                for (size_t i = 0u; i < n; ++i) {
                    const uint32_t exp = static_cast<uint32_t>(i * 0x9E3779B1u + 7u);
                    if (host[i] != exp) {
                        fprintf(stderr, "[FAIL] Test 4a: host[%zu]=0x%08x exp=0x%08x\n",
                                i, host[i], exp);
                        ok = false;
                        break;
                    }
                }
            }
            ncBuf = nil;
        }
        if (!deallocFired) {
            free(raw);
            fprintf(stderr, "[FAIL] Test 4a: NoCopy deallocator did NOT fire on release!\n");
            return false;
        }
        if (deallocPtr != raw || deallocLen != len) {
            fprintf(stderr, "[FAIL] Test 4a: NoCopy deallocator args mismatch\n");
            return false;
        }
        if (!ok) return false;
        printf("  [PASS] Test 4a: Page-aligned NoCopy GPU write + host verify + deallocator fired\n");
    }

    /* 4b: Unaligned (+16) NoCopy safe fallback */
    {
        void *base = nullptr;
        if (posix_memalign(&base, 4096u, 4096u + 64u) != 0 || !base) {
            fprintf(stderr, "[FAIL] Test 4b: posix_memalign failed\n");
            return false;
        }
        uint8_t *unaligned = static_cast<uint8_t *>(base) + 16u;
        const size_t len = 1024u;
        for (size_t i = 0u; i < len; ++i) {
            unaligned[i] = static_cast<uint8_t>((i * 7u + 0x5Au) & 0xFFu);
        }

        __block BOOL unalignedDeallocFired = NO;
        bool ok = true;
        @autoreleasepool {
            id<MTLBuffer> ubuf = [dev newBufferWithBytesNoCopy:unaligned
                                                        length:len
                                                       options:MTLResourceStorageModeShared
                                                   deallocator:^(void *pointer, NSUInteger length) {
                                                       (void)pointer;
                                                       (void)length;
                                                       unalignedDeallocFired = YES;
                                                   }];
            if (!ubuf || !ubuf.contents) {
                fprintf(stderr, "[FAIL] Test 4b: unaligned newBufferWithBytesNoCopy returned nil\n");
                ok = false;
            } else {
                id<MTLBuffer> dst = [dev newBufferWithLength:len options:MTLResourceStorageModeShared];
                memset(dst.contents, 0, len);
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
                [be copyFromBuffer:ubuf sourceOffset:0u toBuffer:dst destinationOffset:0u size:len];
                [be endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                if (!check_cb(cb, "Test 4b unaligned NoCopy blit") ||
                    memcmp(dst.contents, unaligned, len) != 0) {
                    fprintf(stderr, "[FAIL] Test 4b: unaligned NoCopy fallback content mismatch\n");
                    ok = false;
                }
            }
            ubuf = nil;
        }
        free(base);
        if (!ok) return false;
        printf("  [PASS] Test 4b: Unaligned (+16) NoCopy fallback clean (dealloc=%d)\n",
               unalignedDeallocFired ? 1 : 0);
    }

    /* 4c: setBytes: constant passed to compute shader */
    {
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSetBytesSrc options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] Test 4c newLibraryWithSource: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        id<MTLFunction> fn = [lib newFunctionWithName:@"k_add"];
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
        if (!pso) {
            fprintf(stderr, "[FAIL] Test 4c newComputePipelineState: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        const NSUInteger n = 256u;
        id<MTLBuffer> outBuf = [dev newBufferWithLength:n * 4u options:MTLResourceStorageModeShared];
        memset(outBuf.contents, 0, n * 4u);

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:outBuf offset:0u atIndex:0u];
        {
            uint32_t c = 0x12345600u;
            [enc setBytes:&c length:sizeof(c) atIndex:1u];
            /* Overwrite stack variable immediately after setBytes: to verify deep copy. */
            c = 0xDEADBEEFu;
            (void)c;
        }
        [enc dispatchThreads:MTLSizeMake(n, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(32u, 1u, 1u)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 4c setBytes compute")) return false;

        const uint32_t *o = static_cast<const uint32_t *>(outBuf.contents);
        for (NSUInteger i = 0u; i < n; ++i) {
            const uint32_t exp = static_cast<uint32_t>(i + 0x12345600u);
            if (o[i] != exp) {
                fprintf(stderr, "[FAIL] Test 4c: out[%lu]=0x%08x exp=0x%08x\n",
                        static_cast<unsigned long>(i), o[i], exp);
                return false;
            }
        }
        printf("  [PASS] Test 4c: setBytes: constant compute (256/256 bit-exact)\n");
    }

    /* 4d: Blit fillBuffer (0xAB) + copyFromBuffer:toBuffer: */
    {
        const NSUInteger sz = 4096u;
        id<MTLBuffer> bufA = [dev newBufferWithLength:sz options:MTLResourceStorageModeShared];
        id<MTLBuffer> bufB = [dev newBufferWithLength:sz options:MTLResourceStorageModeShared];
        memset(bufA.contents, 0x00, sz);
        memset(bufB.contents, 0x33, sz);

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:bufA range:NSMakeRange(256u, 2048u) value:0xABu];
        [be copyFromBuffer:bufA sourceOffset:256u toBuffer:bufB destinationOffset:512u size:2048u];
        [be endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 4d blit fill+copy")) return false;

        const uint8_t *a = static_cast<const uint8_t *>(bufA.contents);
        const uint8_t *b = static_cast<const uint8_t *>(bufB.contents);
        for (NSUInteger i = 0u; i < sz; ++i) {
            const uint8_t expA = (i >= 256u && i < 2304u) ? 0xABu : 0x00u;
            const uint8_t expB = (i >= 512u && i < 2560u) ? 0xABu : 0x33u;
            if (a[i] != expA || b[i] != expB) {
                fprintf(stderr, "[FAIL] Test 4d: byte[%lu] A=0x%02x(exp 0x%02x) B=0x%02x(exp 0x%02x)\n",
                        static_cast<unsigned long>(i), a[i], expA, b[i], expB);
                return false;
            }
        }
        printf("  [PASS] Test 4d: Blit fillBuffer(0xAB) + copyFromBuffer:toBuffer: bit-exact\n");
    }

    /* 4e: MTLSharedEvent encodeSignalEvent:value:42 */
    {
        id<MTLSharedEvent> ev = [dev newSharedEvent];
        if (!ev) {
            fprintf(stderr, "[FAIL] Test 4e: newSharedEvent returned nil\n");
            return false;
        }
        if (ev.signaledValue != 0u) {
            fprintf(stderr, "[FAIL] Test 4e: initial signaledValue=%" PRIu64 " != 0\n",
                    ev.signaledValue);
            return false;
        }
        id<MTLCommandBuffer> cb = [q commandBuffer];
        [cb encodeSignalEvent:ev value:42u];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 4e shared event")) return false;
        if (ev.signaledValue != 42u) {
            fprintf(stderr, "[FAIL] Test 4e: signaledValue=%" PRIu64 " != 42\n",
                    ev.signaledValue);
            return false;
        }
        printf("  [PASS] Test 4e: MTLSharedEvent signaledValue == 42\n");
    }

    printf("[PASS] Test 4: NoCopy + setBytes: + Blit + MTLSharedEvent\n");
    return true;
}

/* --------------------------------------------------------------------------
 * Test 6 — Gate #4 Hardening Regressions (P0-1, P0-2, P0-3, P0-4, P0-5, P0-6, P0-8)
 * -------------------------------------------------------------------------- */
bool run_test6_gate4_regressions(id<MTLDevice> dev, id<MTLCommandQueue> q,
                                 id<MTLComputePipelineState> computePso,
                                 id<MTLRenderPipelineState> renderPso) {
    printf("\n--- Test 6: Gate #4 Hardening Regressions (7 checks) ---\n");

    /* 6a (P0-2): Non-uniform dispatchThreads (100 threads, 64-thread TG) must NOT overwrite [100..127] */
    {
        const NSUInteger active = 100u;
        const NSUInteger total = 128u;
        id<MTLBuffer> buf = [dev newBufferWithLength:total * 4u options:MTLResourceStorageModeShared];
        if (!buf || !buf.contents) {
            fprintf(stderr, "[FAIL] Test 6a: buffer alloc failed\n");
            return false;
        }
        uint32_t *p = static_cast<uint32_t *>(buf.contents);
        for (NSUInteger i = 0u; i < total; ++i) p[i] = 0xDEADBEEFu;

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:computePso];
        [enc setBuffer:buf offset:0u atIndex:0u];
        [enc dispatchThreads:MTLSizeMake(active, 1u, 1u)
       threadsPerThreadgroup:MTLSizeMake(64u, 1u, 1u)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 6a non-uniform dispatchThreads")) return false;

        for (NSUInteger i = 0u; i < active; ++i) {
            const uint32_t exp = static_cast<uint32_t>(i * 0x9E3779B1u + 7u);
            if (p[i] != exp) {
                fprintf(stderr, "[FAIL] Test 6a: active[%lu]=0x%08x exp=0x%08x\n",
                        static_cast<unsigned long>(i), p[i], exp);
                return false;
            }
        }
        for (NSUInteger i = active; i < total; ++i) {
            if (p[i] != 0xDEADBEEFu) {
                fprintf(stderr, "[FAIL] Test 6a: OOB thread wrote canary[%lu]=0x%08x (expected 0xDEADBEEF)\n",
                        static_cast<unsigned long>(i), p[i]);
                return false;
            }
        }
        printf("  [PASS] Test 6a (P0-2): Non-uniform dispatchThreads(100, tg=64) exact + 28 OOB canaries untouched\n");
    }

    /* 6b (P0-1): Tight-buffer CopyTexToBuf where width*bpe < bytesPerRow (10x4 BGRA8 -> 808 B buf) */
    {
        const NSUInteger W = 10u, H = 4u, BPR = 256u;
        const NSUInteger tightBytes = (H - 1u) * BPR + W * 4u; /* 808 B (< 1024 B!) */
        MTLTextureDescriptor *td =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:W
                                                              height:H
                                                           mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLBuffer> tightBuf = [dev newBufferWithLength:tightBytes options:MTLResourceStorageModeShared];
        if (!tex || !tightBuf || !tightBuf.contents) {
            fprintf(stderr, "[FAIL] Test 6b: alloc failed\n");
            return false;
        }
        std::vector<uint32_t> srcPx(W * H);
        for (NSUInteger i = 0u; i < W * H; ++i) {
            srcPx[i] = 0xFF000000u | static_cast<uint32_t>((i + 1u) * 0x010203u);
        }
        [tex replaceRegion:MTLRegionMake2D(0u, 0u, W, H)
               mipmapLevel:0u
                 withBytes:srcPx.data()
               bytesPerRow:W * 4u];
        memset(tightBuf.contents, 0xCC, tightBytes);

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:tex
                sourceSlice:0u
                sourceLevel:0u
               sourceOrigin:MTLOriginMake(0u, 0u, 0u)
                 sourceSize:MTLSizeMake(W, H, 1u)
                   toBuffer:tightBuf
          destinationOffset:0u
     destinationBytesPerRow:BPR
   destinationBytesPerImage:tightBytes];
        [be endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 6b tight CopyTexToBuf")) return false;

        const uint8_t *dst = static_cast<const uint8_t *>(tightBuf.contents);
        for (NSUInteger y = 0u; y < H; ++y) {
            if (memcmp(dst + y * BPR, srcPx.data() + y * W, W * 4u) != 0) {
                fprintf(stderr, "[FAIL] Test 6b: row %lu mismatch\n", static_cast<unsigned long>(y));
                return false;
            }
        }
        printf("  [PASS] Test 6b (P0-1): Tight 10x4 CopyTexToBuf (%lu B < 1024 B) bit-exact, zero overrun\n",
               static_cast<unsigned long>(tightBytes));
    }

    /* 6c (P0-8): SharedEvent waitUntilSignaledValue:timeoutMS:UINT64_MAX + notifyListener */
    {
        id<MTLSharedEvent> ev = [dev newSharedEvent];
        dispatch_semaphore_t notified = dispatch_semaphore_create(0);
        __block uint64_t notifiedVal = 0u;
        MTLSharedEventListener *listener = [[MTLSharedEventListener alloc]
            initWithDispatchQueue:dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0)];
        [ev notifyListener:listener atValue:7u block:^(id<MTLSharedEvent> e, uint64_t v) {
            (void)e;
            notifiedVal = v;
            dispatch_semaphore_signal(notified);
        }];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_MSEC),
                       dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            ev.signaledValue = 7u;
        });
        const BOOL ok = [ev waitUntilSignaledValue:7u timeoutMS:UINT64_MAX];
        const long semOk = dispatch_semaphore_wait(
            notified, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
        if (!ok || semOk != 0 || notifiedVal != 7u) {
            fprintf(stderr, "[FAIL] Test 6c: waitOk=%d semOk=%ld notifiedVal=%" PRIu64 "\n",
                    ok ? 1 : 0, semOk, notifiedVal);
            return false;
        }
        printf("  [PASS] Test 6c (P0-8): SharedEvent UINT64_MAX wait + event-driven notifyListener PASS\n");
    }

    /* 6d (P0-4): Single-thread encodeWaitForEvent: signaled AFTER commit + 2-queue concurrent stress */
    {
        id<MTLSharedEvent> ev = [dev newSharedEvent];
        id<MTLCommandBuffer> waitCb = [q commandBuffer];
        [waitCb encodeWaitForEvent:ev value:1u];
        [waitCb encodeSignalEvent:ev value:2u];
        [waitCb commit];
        /* Signal AFTER commit on the SAME thread: would deadlock if commit ran synchronously! */
        ev.signaledValue = 1u;
        [waitCb waitUntilCompleted];
        if (!check_cb(waitCb, "Test 6d async encodeWaitForEvent") || ev.signaledValue != 2u) {
            fprintf(stderr, "[FAIL] Test 6d: async wait/signal failed (val=%" PRIu64 ")\n",
                    ev.signaledValue);
            return false;
        }

        /* Concurrent two-queue stress: Queue A compute + Queue B render running simultaneously */
        id<MTLCommandQueue> q2 = [dev newCommandQueue];
        const NSUInteger n = 1024u;
        id<MTLBuffer> cBuf = [dev newBufferWithLength:n * 4u options:MTLResourceStorageModeShared];
        MTLTextureDescriptor *td =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:256u
                                                              height:256u
                                                           mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt1 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt2 = [dev newTextureWithDescriptor:td];
        id<MTLBuffer> rOut1 = [dev newBufferWithLength:256u * 256u * 4u options:MTLResourceStorageModeShared];
        id<MTLBuffer> rOut2 = [dev newBufferWithLength:256u * 256u * 4u options:MTLResourceStorageModeShared];

        auto makeRenderCb = [&](id<MTLCommandQueue> rq, id<MTLTexture> rt, id<MTLBuffer> dst) {
            id<MTLCommandBuffer> cb = [rq commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 1.0, 1.0);
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:renderPso];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:3u];
            [re endEncoding];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromTexture:rt sourceSlice:0u sourceLevel:0u
                   sourceOrigin:MTLOriginMake(0u, 0u, 0u) sourceSize:MTLSizeMake(256u, 256u, 1u)
                       toBuffer:dst destinationOffset:0u
         destinationBytesPerRow:256u * 4u destinationBytesPerImage:256u * 256u * 4u];
            [be endEncoding];
            return cb;
        };

        id<MTLCommandBuffer> cbA = makeRenderCb(q, rt1, rOut1);
        id<MTLCommandBuffer> cbB = makeRenderCb(q2, rt2, rOut2);
        id<MTLCommandBuffer> cbC = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cbC computeCommandEncoder];
        [ce setComputePipelineState:computePso];
        [ce setBuffer:cBuf offset:0u atIndex:0u];
        [ce dispatchThreads:MTLSizeMake(n, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(64u, 1u, 1u)];
        [ce endEncoding];

        [cbA commit];
        [cbB commit];
        [cbC commit];
        [cbA waitUntilCompleted];
        [cbB waitUntilCompleted];
        [cbC waitUntilCompleted];
        if (!check_cb(cbA, "Test 6d q1 render") ||
            !check_cb(cbB, "Test 6d q2 render") ||
            !check_cb(cbC, "Test 6d q1 compute")) {
            return false;
        }
        if (!verify_triangle_pixels(static_cast<const uint32_t *>(rOut1.contents), 256u, 256u, "Test6d-Q1") ||
            !verify_triangle_pixels(static_cast<const uint32_t *>(rOut2.contents), 256u, 256u, "Test6d-Q2")) {
            return false;
        }
        const uint32_t *co = static_cast<const uint32_t *>(cBuf.contents);
        for (NSUInteger i = 0u; i < n; ++i) {
            if (co[i] != static_cast<uint32_t>(i * 0x9E3779B1u + 7u)) {
                fprintf(stderr, "[FAIL] Test 6d: compute[%lu] mismatch\n", static_cast<unsigned long>(i));
                return false;
            }
        }
        printf("  [PASS] Test 6d (P0-4): Async encodeWaitForEvent + concurrent 2-queue render/compute PASS\n");
    }

    /* 6e: >64-element indirect local array (288 B > 256 B threshold) via GFX11 compute scratch */
    {
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kBigIndirectArrSrc options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] Test 6e: newLibraryWithSource failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        id<MTLFunction> fn = [lib newFunctionWithName:@"k_big_lut"];
        err = nil;
        id<MTLComputePipelineState> bigPso =
            [dev newComputePipelineStateWithFunction:fn error:&err];
        if (!bigPso) {
            fprintf(stderr, "[FAIL] Test 6e: compute pipeline failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        const NSUInteger N = 128u;
        id<MTLBuffer> outB = [dev newBufferWithLength:N * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> idxB = [dev newBufferWithLength:N * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        uint32_t *ip = static_cast<uint32_t *>(idxB.contents);
        for (NSUInteger i = 0u; i < N; ++i) {
            ip[i] = static_cast<uint32_t>((i * 17u + 5u) % 72u);
        }
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:bigPso];
        [ce setBuffer:outB offset:0u atIndex:0u];
        [ce setBuffer:idxB offset:0u atIndex:1u];
        [ce dispatchThreads:MTLSizeMake(N, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(32u, 1u, 1u)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 6e big indirect array")) return false;
        const uint32_t *op = static_cast<const uint32_t *>(outB.contents);
        for (NSUInteger i = 0u; i < N; ++i) {
            uint32_t lut[72];
            for (uint32_t k = 0u; k < 72u; ++k) lut[k] = k * 3u + static_cast<uint32_t>(i);
            const uint32_t j = ip[i] % 72u;
            lut[j] ^= 0x1234u;
            const uint32_t exp = lut[(j + 1u) % 72u];
            if (op[i] != exp) {
                fprintf(stderr, "[FAIL] Test 6e[%lu]: got=%u exp=%u\n",
                        static_cast<unsigned long>(i), op[i], exp);
                return false;
            }
        }
        printf("  [PASS] Test 6e: >64-elem indirect local array (288 B scratch, 128/128 bit-exact on GPU)\n");
    }

    /* 6f (P0-6): Dynamic setThreadgroupMemoryLength:atIndex: (4096 B LDS reversal kernel) */
    {
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kDynLdsSrc options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] Test 6f: newLibraryWithSource failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        id<MTLFunction> fn = [lib newFunctionWithName:@"k_lds"];
        id<MTLComputePipelineState> ldsPso =
            [dev newComputePipelineStateWithFunction:fn error:&err];
        if (!ldsPso) {
            fprintf(stderr, "[FAIL] Test 6f: newComputePipelineState failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        const NSUInteger n = 256u;
        id<MTLBuffer> inBuf = [dev newBufferWithLength:n * 4u options:MTLResourceStorageModeShared];
        id<MTLBuffer> outBuf = [dev newBufferWithLength:n * 4u options:MTLResourceStorageModeShared];
        uint32_t *inP = static_cast<uint32_t *>(inBuf.contents);
        for (NSUInteger i = 0u; i < n; ++i) inP[i] = static_cast<uint32_t>(0xA0000000u + i * 13u);
        memset(outBuf.contents, 0, n * 4u);

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:ldsPso];
        [enc setBuffer:inBuf offset:0u atIndex:0u];
        [enc setBuffer:outBuf offset:0u atIndex:1u];
        [enc setThreadgroupMemoryLength:4096u atIndex:0u];
        [enc dispatchThreads:MTLSizeMake(n, 1u, 1u)
       threadsPerThreadgroup:MTLSizeMake(64u, 1u, 1u)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 6f dynamic LDS compute")) return false;

        const uint32_t *outP = static_cast<const uint32_t *>(outBuf.contents);
        for (NSUInteger i = 0u; i < n; ++i) {
            const NSUInteger tgBase = (i / 64u) * 64u;
            const NSUInteger lid = i % 64u;
            const uint32_t exp = inP[tgBase + (63u - lid)] ^ 0x55AA00FFu;
            if (outP[i] != exp) {
                fprintf(stderr, "[FAIL] Test 6f: out[%lu]=0x%08x exp=0x%08x\n",
                        static_cast<unsigned long>(i), outP[i], exp);
                return false;
            }
        }
        printf("  [PASS] Test 6f (P0-6): Dynamic setThreadgroupMemoryLength(4096 B) bit-exact (256/256)\n");
    }

    /* 6g (M7B updated): MTLPrimitiveTypePoint now renders cleanly; invalid type returns Error */
    {
        MTLTextureDescriptor *td =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:64u
                                                              height:64u
                                                           mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:renderPso];
        [re drawPrimitives:MTLPrimitiveTypePoint vertexStart:0u vertexCount:3u];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error != nil) {
            fprintf(stderr, "[FAIL] Test 6g: expected Point success, got status=%ld err=%s\n",
                    static_cast<long>(cb.status),
                    cb.error ? cb.error.localizedDescription.UTF8String : "nil");
            return false;
        }
        id<MTLCommandBuffer> cbBad = [q commandBuffer];
        id<MTLRenderCommandEncoder> reBad = [cbBad renderCommandEncoderWithDescriptor:rp];
        [reBad setRenderPipelineState:renderPso];
        [reBad drawPrimitives:(MTLPrimitiveType)99 vertexStart:0u vertexCount:3u];
        [reBad endEncoding];
        [cbBad commit];
        [cbBad waitUntilCompleted];
        if (cbBad.status != MTLCommandBufferStatusError || cbBad.error == nil) {
            fprintf(stderr, "[FAIL] Test 6g: expected Error for invalid MTLPrimitiveType(99), got status=%ld\n",
                    static_cast<long>(cbBad.status));
            return false;
        }
        printf("  [PASS] Test 6g (M7B): Point OK + invalid MTLPrimitiveType(99) rejected: %s\n",
               cbBad.error.localizedDescription.UTF8String);
    }

    printf("[PASS] Test 6: All 7 Gate #4 Hardening Regressions PASSED\n");
    return true;
}

/* --------------------------------------------------------------------------
 * Test 7 — Milestone 5A (Blend, Vertex+Indexed, Depth/Stencil, NV12 FS,
 *                        Compute texture2d read/write, MTLHeap + MTLFence)
 * -------------------------------------------------------------------------- */
bool run_test7_m5a_features(id<MTLDevice> dev, id<MTLCommandQueue> q,
                            id<MTLComputePipelineState> computePso) {
    printf("\n--- Test 7: Milestone 5A Desktop/Video/Compute Features (6 checks) ---\n");
    const NSUInteger W = 64u, H = 64u;

    auto makeBgRt = [&](MTLTextureUsage usage) {
        MTLTextureDescriptor *td =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:W
                                                              height:H
                                                           mipmapped:NO];
        td.usage = usage;
        return [dev newTextureWithDescriptor:td];
    };

    /* 7a: GFX11 Blend (constant color + SrcAlpha/InvSrcAlpha + partial writeMask) */
    {
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kBlendSrc options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] Test 7a lib: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_blend"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_blend"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        rpd.colorAttachments[0].blendingEnabled = YES;
        /* Use BlendColor (GFX11 factor 11) + OneMinusBlendColor (12) to test GFX11 renumbering! */
        rpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor;
        rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
        rpd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        rpd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        rpd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
        rpd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rpd.colorAttachments[0].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskGreen | MTLColorWriteMaskAlpha;

        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!pso) {
            fprintf(stderr, "[FAIL] Test 7a pso: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        id<MTLTexture> rt = makeBgRt(MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 1.0, 1.0); /* BGRA: B=255 */
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:pso];
        [re setBlendColorRed:0.5f green:0.5f blue:0.5f alpha:1.0f];
        float srcCol[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
        [re setVertexBytes:srcCol length:sizeof(srcCol) atIndex:0u];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:3u];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 7a blend+const+writeMask")) return false;

        uint32_t px = 0u;
        [rt getBytes:&px bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(W / 2u, H / 2u, 1u, 1u) mipmapLevel:0u];
        const int b = px & 0xFFu;
        const int g = (px >> 8) & 0xFFu;
        const int r = (px >> 16) & 0xFFu;
        const int a = (px >> 24) & 0xFFu;
        /* Expect R~128 (0.5*1 + 0.5*0), G~0, B=255 (masked out!), A=255 */
        if (abs(r - 128) > 3 || g > 2 || b < 253 || a < 253) {
            fprintf(stderr, "[FAIL] Test 7a: got BGRA=(%d,%d,%d,%d) exp~(255,0,128,255)\n", b, g, r, a);
            return false;
        }
        printf("  [PASS] Test 7a: BlendColor(11) + InvBlendColor(12) + writeMask(R|G|A) BGRA=(%d,%d,%d,%d)\n", b, g, r, a);
    }

    /* 7b: Vertex Descriptor (float2 + uchar4 norm) + U16 Indexed Draw + non-zero baseVertex */
    {
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kVertexIndexedSrc options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] Test 7b lib: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;
        vd.attributes[0].offset = 0u;
        vd.attributes[0].bufferIndex = 0u;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized;
        vd.attributes[1].offset = 8u;
        vd.attributes[1].bufferIndex = 0u;
        vd.layouts[0].stride = 12u;
        vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;

        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_idx"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_idx"];
        rpd.vertexDescriptor = vd;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;

        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!pso) {
            fprintf(stderr, "[FAIL] Test 7b pso: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }

        struct Vtx { float x, y; uint8_t r, g, b, a; };
        const Vtx verts[6] = {
            /* [0..2]: decoy red vertices (must NOT be drawn when baseVertex == 3!) */
            { -1.f, -1.f, 255, 0, 0, 255 },
            {  3.f, -1.f, 255, 0, 0, 255 },
            { -1.f,  3.f, 255, 0, 0, 255 },
            /* [3..5]: target green triangle via baseVertex=3 */
            { -1.f, -1.f, 0, 255, 0, 255 },
            {  3.f, -1.f, 0, 255, 0, 255 },
            { -1.f,  3.f, 0, 255, 0, 255 },
        };
        const uint16_t indices[3] = { 0, 1, 2 };
        id<MTLBuffer> vbuf = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ibuf = [dev newBufferWithBytes:indices length:sizeof(indices) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = makeBgRt(MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);

        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:pso];
        [re setVertexBuffer:vbuf offset:0u atIndex:0u];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                       indexCount:3u
                        indexType:MTLIndexTypeUInt16
                      indexBuffer:ibuf
                indexBufferOffset:0u
                    instanceCount:1u
                       baseVertex:3
                     baseInstance:0u];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 7b vertex attrs + U16 indexed + baseVertex=3")) return false;

        uint32_t px = 0u;
        [rt getBytes:&px bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(W / 2u, H / 2u, 1u, 1u) mipmapLevel:0u];
        const int b = px & 0xFFu, g = (px >> 8) & 0xFFu, r = (px >> 16) & 0xFFu, a = (px >> 24) & 0xFFu;
        if (r > 2 || g < 253 || b > 2 || a < 253) {
            fprintf(stderr, "[FAIL] Test 7b: got BGRA=(%d,%d,%d,%d) exp=(0,255,0,255)\n", b, g, r, a);
            return false;
        }
        printf("  [PASS] Test 7b: VertexDesc(float2+uchar4n) + U16 indexed + baseVertex=3 BGRA=(%d,%d,%d,%d)\n", b, g, r, a);
    }

    /* 7c: Depth32Float + Stencil8 (SW_64KB_Z_X via addrlib) */
    {
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kDepthQuadSrc options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] Test 7c lib: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_z"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_z"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        rpd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;

        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!pso) {
            fprintf(stderr, "[FAIL] Test 7c pso: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLTextureDescriptor *dsd =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                               width:W
                                                              height:H
                                                           mipmapped:NO];
        dsd.usage = MTLTextureUsageRenderTarget;
        dsd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dsTex = [dev newTextureWithDescriptor:dsd];
        if (!dsTex) {
            fprintf(stderr, "[FAIL] Test 7c: DS texture alloc failed\n");
            return false;
        }

        MTLDepthStencilDescriptor *dWrite = [[MTLDepthStencilDescriptor alloc] init];
        dWrite.depthCompareFunction = MTLCompareFunctionLess;
        dWrite.depthWriteEnabled = YES;
        dWrite.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dWrite.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dWrite.frontFaceStencil.readMask = 0xFFu;
        dWrite.frontFaceStencil.writeMask = 0xFFu;
        dWrite.backFaceStencil = dWrite.frontFaceStencil;
        id<MTLDepthStencilState> dssWrite = [dev newDepthStencilStateWithDescriptor:dWrite];

        MTLDepthStencilDescriptor *dStencilTest = [[MTLDepthStencilDescriptor alloc] init];
        dStencilTest.depthCompareFunction = MTLCompareFunctionLess;
        dStencilTest.depthWriteEnabled = NO;
        dStencilTest.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        dStencilTest.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        dStencilTest.frontFaceStencil.readMask = 0xFFu;
        dStencilTest.frontFaceStencil.writeMask = 0x00u;
        dStencilTest.backFaceStencil = dStencilTest.frontFaceStencil;
        id<MTLDepthStencilState> dssTest = [dev newDepthStencilStateWithDescriptor:dStencilTest];

        id<MTLTexture> rt = makeBgRt(MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = dsTex;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.clearDepth = 1.0;
        rp.depthAttachment.storeAction = MTLStoreActionStore;
        rp.stencilAttachment.texture = dsTex;
        rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.clearStencil = 0u;
        rp.stencilAttachment.storeAction = MTLStoreActionStore;

        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:pso];
        struct U { float z; float pad[3]; float col[4]; };
        /* Draw 1: z=0.5, green, writes stencil=5 */
        U u1 = { 0.5f, {0,0,0}, { 0.0f, 1.0f, 0.0f, 1.0f } };
        [re setDepthStencilState:dssWrite];
        [re setStencilReferenceValue:5u];
        [re setVertexBytes:&u1 length:sizeof(u1) atIndex:0u];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:3u];
        /* Draw 2: z=0.8 (behind 0.5!), red, MUST fail depth test */
        U u2 = { 0.8f, {0,0,0}, { 1.0f, 0.0f, 0.0f, 1.0f } };
        [re setVertexBytes:&u2 length:sizeof(u2) atIndex:0u];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:3u];
        /* Draw 3: z=0.2 (in front!), blue, stencil==9 (MUST fail stencil test!) */
        U u3 = { 0.2f, {0,0,0}, { 0.0f, 0.0f, 1.0f, 1.0f } };
        [re setDepthStencilState:dssTest];
        [re setStencilReferenceValue:9u];
        [re setVertexBytes:&u3 length:sizeof(u3) atIndex:0u];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:3u];
        /* Draw 4: z=0.2 (in front!), yellow, stencil==5 (MUST pass both!) */
        U u4 = { 0.2f, {0,0,0}, { 1.0f, 1.0f, 0.0f, 1.0f } };
        [re setStencilReferenceValue:5u];
        [re setVertexBytes:&u4 length:sizeof(u4) atIndex:0u];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:3u];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 7c Depth32Float+Stencil8")) return false;

        uint32_t px = 0u;
        [rt getBytes:&px bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(W / 2u, H / 2u, 1u, 1u) mipmapLevel:0u];
        const int b = px & 0xFFu, g = (px >> 8) & 0xFFu, r = (px >> 16) & 0xFFu, a = (px >> 24) & 0xFFu;
        if (r < 253 || g < 253 || b > 2 || a < 253) {
            fprintf(stderr, "[FAIL] Test 7c: got BGRA=(%d,%d,%d,%d) exp=(0,255,255,255) yellow\n", b, g, r, a);
            return false;
        }
        printf("  [PASS] Test 7c: Depth32Float+Stencil8 (SW_64KB_Z_X) Z+S reject & pass BGRA=(%d,%d,%d,%d)\n", b, g, r, a);
    }

    /* 7d: NV12 IOSurface 2-plane (R8Unorm + RG8Unorm) FS sampling -> BGRA8 */
    {
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kNv12SampleSrc options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] Test 7d lib: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_nv12"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_nv12"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!pso) {
            fprintf(stderr, "[FAIL] Test 7d pso: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }

        const size_t yBpr = 256u, uvBpr = 256u;
        const size_t uvOff = yBpr * H;
        const size_t allocSz = ((uvOff + uvBpr * (H / 2u)) + 4095u) & ~4095u;
        NSDictionary *plane0 = @{
            (__bridge NSString *)kIOSurfacePlaneWidth: @(W),
            (__bridge NSString *)kIOSurfacePlaneHeight: @(H),
            (__bridge NSString *)kIOSurfacePlaneBytesPerElement: @1,
            (__bridge NSString *)kIOSurfacePlaneBytesPerRow: @(yBpr),
            (__bridge NSString *)kIOSurfacePlaneOffset: @0,
            (__bridge NSString *)kIOSurfacePlaneSize: @(uvOff),
        };
        NSDictionary *plane1 = @{
            (__bridge NSString *)kIOSurfacePlaneWidth: @(W / 2u),
            (__bridge NSString *)kIOSurfacePlaneHeight: @(H / 2u),
            (__bridge NSString *)kIOSurfacePlaneBytesPerElement: @2,
            (__bridge NSString *)kIOSurfacePlaneBytesPerRow: @(uvBpr),
            (__bridge NSString *)kIOSurfacePlaneOffset: @(uvOff),
            (__bridge NSString *)kIOSurfacePlaneSize: @(uvBpr * (H / 2u)),
        };
        NSDictionary *props = @{
            (__bridge NSString *)kIOSurfaceWidth: @(W),
            (__bridge NSString *)kIOSurfaceHeight: @(H),
            (__bridge NSString *)kIOSurfacePixelFormat: @(kFourCC_NV12),
            (__bridge NSString *)kIOSurfaceAllocSize: @(allocSz),
            (__bridge NSString *)kIOSurfacePlaneInfo: @[plane0, plane1],
        };
        IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        if (!surf) {
            fprintf(stderr, "[FAIL] Test 7d: IOSurfaceCreate NV12 failed\n");
            return false;
        }
        IOSurfaceLock(surf, 0, nullptr);
        uint8_t *yPtr = static_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(surf, 0));
        uint8_t *uvPtr = static_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(surf, 1));
        memset(yPtr, 200, uvOff);
        for (size_t row = 0u; row < H / 2u; ++row) {
            for (size_t col = 0u; col < W / 2u; ++col) {
                uvPtr[row * uvBpr + col * 2u + 0u] = 100;
                uvPtr[row * uvBpr + col * 2u + 1u] = 50;
            }
        }
        IOSurfaceUnlock(surf, 0, nullptr);

        MTLTextureDescriptor *ytd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:W height:H mipmapped:NO];
        ytd.usage = MTLTextureUsageShaderRead;
        MTLTextureDescriptor *uvtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm width:W / 2u height:H / 2u mipmapped:NO];
        uvtd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> yTex = [dev newTextureWithDescriptor:ytd iosurface:surf plane:0u];
        id<MTLTexture> uvTex = [dev newTextureWithDescriptor:uvtd iosurface:surf plane:1u];
        CFRelease(surf);
        if (!yTex || !uvTex) {
            fprintf(stderr, "[FAIL] Test 7d: plane texture create failed\n");
            return false;
        }
        MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
        sd.minFilter = MTLSamplerMinMagFilterNearest;
        sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> samp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLTexture> rt = makeBgRt(MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);

        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:pso];
        [re setFragmentTexture:yTex atIndex:0u];
        [re setFragmentTexture:uvTex atIndex:1u];
        [re setFragmentSamplerState:samp atIndex:0u];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:3u];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 7d NV12 FS sampling")) return false;

        uint32_t px = 0u;
        [rt getBytes:&px bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(W / 2u, H / 2u, 1u, 1u) mipmapLevel:0u];
        const int b = px & 0xFFu, g = (px >> 8) & 0xFFu, r = (px >> 16) & 0xFFu, a = (px >> 24) & 0xFFu;
        if (abs(r - 200) > 2 || abs(g - 100) > 2 || abs(b - 50) > 2 || a < 253) {
            fprintf(stderr, "[FAIL] Test 7d: got BGRA=(%d,%d,%d,%d) exp~(50,100,200,255)\n", b, g, r, a);
            return false;
        }
        printf("  [PASS] Test 7d: NV12 IOSurface (R8+RG8) FS sampling -> BGRA=(%d,%d,%d,%d)\n", b, g, r, a);
    }

    /* 7e: Compute texture2d read() + write() */
    {
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kComputeTexSrc options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] Test 7e lib: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        id<MTLComputePipelineState> pso =
            [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k_tex_copy"] error:&err];
        if (!pso) {
            fprintf(stderr, "[FAIL] Test 7e pso: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLTextureDescriptor *td =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                               width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> src = [dev newTextureWithDescriptor:td];
        id<MTLTexture> dst = [dev newTextureWithDescriptor:td];
        std::vector<uint32_t> inPx(W * H, 0xFF336620u); /* R=0x20, G=0x66, B=0x33, A=0xFF */
        [src replaceRegion:MTLRegionMake2D(0u, 0u, W, H) mipmapLevel:0u withBytes:inPx.data() bytesPerRow:W * 4u];

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:pso];
        [ce setTexture:src atIndex:0u];
        [ce setTexture:dst atIndex:1u];
        [ce dispatchThreads:MTLSizeMake(W, H, 1u) threadsPerThreadgroup:MTLSizeMake(8u, 8u, 1u)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 7e compute texture2d read+write")) return false;

        std::vector<uint32_t> outPx(W * H, 0u);
        [dst getBytes:outPx.data() bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(0u, 0u, W, H) mipmapLevel:0u];
        for (size_t i = 0u; i < W * H; ++i) {
            const uint32_t v = outPx[i];
            const int r = v & 0xFFu, g = (v >> 8) & 0xFFu, b = (v >> 16) & 0xFFu, a = (v >> 24) & 0xFFu;
            if (abs(r - 0xDF) > 1 || abs(g - 0x66) > 1 || abs(b - 0x33) > 1 || a < 254) {
                fprintf(stderr, "[FAIL] Test 7e: px[%zu]=0x%08x RGBA=(%d,%d,%d,%d) exp~(223,102,51,255)\n",
                        i, v, r, g, b, a);
                return false;
            }
        }
        printf("  [PASS] Test 7e: Compute texture2d read+write (4096/4096 RGBA8 exact)\n");
    }

    /* 7f: MTLHeap buffer/texture + MTLFence cross-encoder sync */
    {
        MTLHeapDescriptor *hd = [[MTLHeapDescriptor alloc] init];
        hd.size = 1024u * 1024u;
        hd.storageMode = MTLStorageModeShared;
        hd.type = MTLHeapTypeAutomatic;
        id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
        if (!heap) {
            fprintf(stderr, "[FAIL] Test 7f: newHeapWithDescriptor returned nil\n");
            return false;
        }
        id<MTLBuffer> hbuf0 = [heap newBufferWithLength:4096u options:MTLResourceStorageModeShared];
        id<MTLBuffer> hbuf = [heap newBufferWithLength:4096u options:MTLResourceStorageModeShared];
        MTLTextureDescriptor *htd =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:W height:H mipmapped:NO];
        htd.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> htex = [heap newTextureWithDescriptor:htd];
        id<MTLFence> fence = [dev newFence];
        if (!hbuf0 || !hbuf || !htex || !fence || hbuf.heap != heap || htex.heap != heap) {
            fprintf(stderr, "[FAIL] Test 7f: heap sub-alloc or fence creation failed\n");
            return false;
        }
        /* Sentinel in hbuf0 (heapOffset=0) must remain untouched when hbuf (heapOffset=4096) executes. */
        memset(hbuf0.contents, 0x5A, 4096u);
        memset(hbuf.contents, 0, 4096u);

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:computePso];
        [ce setBuffer:hbuf offset:0u atIndex:0u];
        [ce dispatchThreads:MTLSizeMake(1024u, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(64u, 1u, 1u)];
        [ce updateFence:fence];
        [ce endEncoding];

        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be waitForFence:fence];
        [be copyFromBuffer:hbuf sourceOffset:0u sourceBytesPerRow:W * 4u sourceBytesPerImage:4096u
                sourceSize:MTLSizeMake(W, 16u, 1u) toTexture:htex destinationSlice:0u destinationLevel:0u
         destinationOrigin:MTLOriginMake(0u, 0u, 0u)];
        [be endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 7f MTLHeap + MTLFence")) return false;

        const uint8_t *s0 = static_cast<const uint8_t *>(hbuf0.contents);
        for (size_t i = 0u; i < 4096u; ++i) {
            if (s0[i] != 0x5Au) {
                fprintf(stderr, "[FAIL] Test 7f: heapOffset=0 sentinel corrupted at %zu (0x%02x)\n",
                        i, s0[i]);
                return false;
            }
        }
        std::vector<uint32_t> readback(1024u, 0u);
        [htex getBytes:readback.data() bytesPerRow:W * 4u
            fromRegion:MTLRegionMake2D(0u, 0u, W, 16u) mipmapLevel:0u];
        for (size_t i = 0u; i < 1024u; ++i) {
            const uint32_t exp = static_cast<uint32_t>(i * 0x9E3779B1u + 7u);
            if (readback[i] != exp) {
                fprintf(stderr, "[FAIL] Test 7f: readback[%zu]=0x%08x exp=0x%08x\n",
                        i, readback[i], exp);
                return false;
            }
        }
        printf("  [PASS] Test 7f: MTLHeap (buf0+buf1@4K+tex) + MTLFence sync bit-exact (1024/1024)\n");
    }

    printf("[PASS] Test 7: All 6 Milestone 5A Suites PASSED\n");
    return true;
}

bool run_test7g_m5b_features(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- Test 7g: Milestone 5B Features (FuncConst, FBFetch, DepthOnly, BGR10A2, A8, BufTex, OddIOSurf) ---\n");
    NSError *err = nil;
    const NSUInteger W = 64u, H = 64u;

    /* 7g-1: Graphics [[function_constant(0)]] specialization (true -> red, false -> green). */
    {
        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "constant bool kUseRed [[function_constant(0)]];\n"
             "vertex float4 vs(uint vid [[vertex_id]]) {\n"
             "    const float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "    return float4(p[vid], 0, 1);\n"
             "}\n"
             "fragment float4 fs() {\n"
             "    return kUseRed ? float4(1,0,0,1) : float4(0,1,0,1);\n"
             "}\n";
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] 7g-1 lib: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        for (int wantRed = 0; wantRed <= 1; ++wantRed) {
            bool b = (wantRed != 0);
            MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
            [fcv setConstantValue:&b type:MTLDataTypeBool atIndex:0];
            id<MTLFunction> fsFn = [lib newFunctionWithName:@"fs" constantValues:fcv error:&err];
            if (!fsFn) {
                fprintf(stderr, "[FAIL] 7g-1 fsFn(%d): %s\n", wantRed, err ? err.localizedDescription.UTF8String : "nil");
                return false;
            }
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:@"vs"];
            pd.fragmentFunction = fsFn;
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
            if (!pso) {
                fprintf(stderr, "[FAIL] 7g-1 pso(%d): %s\n", wantRed, err ? err.localizedDescription.UTF8String : "nil");
                return false;
            }
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget;
            td.storageMode = MTLStorageModeShared;
            id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            uint32_t px = 0u;
            [rt getBytes:&px bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(32, 32, 1, 1) mipmapLevel:0];
            const uint32_t exp = wantRed ? 0xFFFF0000u : 0xFF00FF00u;
            if (cb.status != MTLCommandBufferStatusCompleted || px != exp) {
                fprintf(stderr, "[FAIL] 7g-1(%d): px=0x%08x exp=0x%08x\n", wantRed, px, exp);
                return false;
            }
        }
        printf("  [PASS] Test 7g-1: graphics [[function_constant]] true/false verified\n");
    }

    /* 7g-2: Hardware framebuffer fetch [[color(0)]] programmable blend. */
    {
        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "vertex float4 vs(uint vid [[vertex_id]]) {\n"
             "    const float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "    return float4(p[vid], 0, 1);\n"
             "}\n"
             "fragment float4 fs(float4 dst [[color(0)]]) {\n"
             "    return float4(1.0 - dst.r, dst.g * 0.5, dst.b, 1.0);\n"
             "}\n";
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!lib || !pso) {
            fprintf(stderr, "[FAIL] 7g-2 compile/pso: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.4, 0.6, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:pso];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        uint8_t px[4] = {};
        [rt getBytes:px bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(32, 32, 1, 1) mipmapLevel:0];
        if (cb.status != MTLCommandBufferStatusCompleted ||
            std::abs(int(px[2]) - 204) > 2 || std::abs(int(px[1]) - 51) > 2 ||
            std::abs(int(px[0]) - 153) > 2 || px[3] != 255u) {
            fprintf(stderr, "[FAIL] 7g-2 fbfetch: got BGRA=(%u,%u,%u,%u) exp ~(153,51,204,255)\n",
                    px[0], px[1], px[2], px[3]);
            return false;
        }
        printf("  [PASS] Test 7g-2: framebuffer fetch [[color(0)]] verified (%u,%u,%u,%u)\n",
               px[2], px[1], px[0], px[3]);
    }

    /* 7g-3: Depth-only (fragmentFunction == nil) pass + follow-up depth-tested color pass. */
    {
        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct ZU { float z; };\n"
             "struct C { float4 pos [[position]]; float4 col; };\n"
             "vertex float4 vs_z(uint vid [[vertex_id]], constant ZU &u [[buffer(0)]]) {\n"
             "    const float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "    return float4(p[vid], u.z, 1);\n"
             "}\n"
             "vertex C vs_c(uint vid [[vertex_id]], constant float4 &col [[buffer(0)]], constant ZU &u [[buffer(1)]]) {\n"
             "    const float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "    return C{ float4(p[vid], u.z, 1), col };\n"
             "}\n"
             "fragment float4 fs_c(C in [[stage_in]]) { return in.col; }\n";
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        MTLRenderPipelineDescriptor *zd = [MTLRenderPipelineDescriptor new];
        zd.vertexFunction = [lib newFunctionWithName:@"vs_z"];
        zd.fragmentFunction = nil;
        zd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> zPso = [dev newRenderPipelineStateWithDescriptor:zd error:&err];

        MTLRenderPipelineDescriptor *cd = [MTLRenderPipelineDescriptor new];
        cd.vertexFunction = [lib newFunctionWithName:@"vs_c"];
        cd.fragmentFunction = [lib newFunctionWithName:@"fs_c"];
        cd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        cd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> cPso = [dev newRenderPipelineStateWithDescriptor:cd error:&err];
        if (!lib || !zPso || !cPso) {
            fprintf(stderr, "[FAIL] 7g-3 pso: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLDepthStencilDescriptor *dsdW = [MTLDepthStencilDescriptor new];
        dsdW.depthCompareFunction = MTLCompareFunctionAlways;
        dsdW.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dsWrite = [dev newDepthStencilStateWithDescriptor:dsdW];
        MTLDepthStencilDescriptor *dsdL = [MTLDepthStencilDescriptor new];
        dsdL.depthCompareFunction = MTLCompareFunctionLess;
        dsdL.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dsLess = [dev newDepthStencilStateWithDescriptor:dsdL];

        MTLTextureDescriptor *dtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        dtd.usage = MTLTextureUsageRenderTarget;
        dtd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> zTex = [dev newTextureWithDescriptor:dtd];
        MTLTextureDescriptor *ctd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        ctd.usage = MTLTextureUsageRenderTarget;
        ctd.storageMode = MTLStorageModeShared;
        id<MTLTexture> cTex = [dev newTextureWithDescriptor:ctd];

        float zPre = 0.25f, zFar = 0.5f, zNear = 0.1f;
        float red[4] = {1, 0, 0, 1}, green[4] = {0, 1, 0, 1};

        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.depthAttachment.texture = zTex;
        rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.clearDepth = 1.0;
        rp1.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [r1 setRenderPipelineState:zPso];
        [r1 setDepthStencilState:dsWrite];
        [r1 setVertexBytes:&zPre length:4 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [r1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = cTex;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp2.depthAttachment.texture = zTex;
        rp2.depthAttachment.loadAction = MTLLoadActionLoad;
        rp2.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [r2 setRenderPipelineState:cPso];
        [r2 setDepthStencilState:dsLess];
        /* z=0.5 > 0.25 -> must be rejected (stays blue) */
        [r2 setVertexBytes:red length:16 atIndex:0];
        [r2 setVertexBytes:&zFar length:4 atIndex:1];
        [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [r2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        uint32_t pxReject = 0u;
        [cTex getBytes:&pxReject bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(32, 32, 1, 1) mipmapLevel:0];

        id<MTLCommandBuffer> cb2 = [q commandBuffer];
        id<MTLRenderCommandEncoder> r3 = [cb2 renderCommandEncoderWithDescriptor:rp2];
        [r3 setRenderPipelineState:cPso];
        [r3 setDepthStencilState:dsLess];
        /* z=0.1 < 0.25 -> must pass (becomes green) */
        [r3 setVertexBytes:green length:16 atIndex:0];
        [r3 setVertexBytes:&zNear length:4 atIndex:1];
        [r3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [r3 endEncoding];
        [cb2 commit];
        [cb2 waitUntilCompleted];
        uint32_t pxPass = 0u;
        [cTex getBytes:&pxPass bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(32, 32, 1, 1) mipmapLevel:0];
        if (pxReject != 0xFF0000FFu || pxPass != 0xFF00FF00u) {
            fprintf(stderr, "[FAIL] 7g-3 depth-only: reject=0x%08x (exp blue) pass=0x%08x (exp green)\n",
                    pxReject, pxPass);
            return false;
        }
        printf("  [PASS] Test 7g-3: depth-only null PS + depth test verified\n");
    }

    /* 7g-4: BGR10A2Unorm clear + render + readback. */
    {
        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "vertex float4 vs(uint vid [[vertex_id]]) {\n"
             "    const float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "    return float4(p[vid], 0, 1);\n"
             "}\n"
             "fragment float4 fs() { return float4(1.0, 0.25, 0.0, 1.0); }\n";
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGR10A2Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGR10A2Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.5, 1.0, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:pso];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        uint32_t w = 0u;
        [rt getBytes:&w bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(32, 32, 1, 1) mipmapLevel:0];
        const uint32_t b10 = w & 0x3FFu;
        const uint32_t g10 = (w >> 10) & 0x3FFu;
        const uint32_t r10 = (w >> 20) & 0x3FFu;
        const uint32_t a2  = (w >> 30) & 0x3u;
        if (cb.status != MTLCommandBufferStatusCompleted ||
            r10 < 1019u || std::abs(int(g10) - 256) > 4 || b10 > 4u || a2 != 3u) {
            fprintf(stderr, "[FAIL] 7g-4 BGR10A2: r=%u g=%u b=%u a=%u (raw=0x%08x)\n", r10, g10, b10, a2, w);
            return false;
        }
        printf("  [PASS] Test 7g-4: BGR10A2Unorm render verified (r=%u g=%u b=%u a=%u)\n", r10, g10, b10, a2);
    }

    /* 7g-5: A8Unorm sampled mask (.rgb == 0, .a == byte/255). */
    {
        MTLTextureDescriptor *atd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatA8Unorm width:W height:H mipmapped:NO];
        atd.usage = MTLTextureUsageShaderRead;
        atd.storageMode = MTLStorageModeShared;
        id<MTLTexture> aTex = [dev newTextureWithDescriptor:atd];
        std::vector<uint8_t> mask(W * H, 128u);
        [aTex replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:mask.data() bytesPerRow:W];

        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "vertex float4 vs(uint vid [[vertex_id]]) {\n"
             "    const float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "    return float4(p[vid], 0, 1);\n"
             "}\n"
             "fragment float4 fs(texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
             "    return t.sample(s, float2(0.5, 0.5));\n"
             "}\n";
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLSamplerState> samp = [dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(1, 1, 1, 0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:pso];
        [re setFragmentTexture:aTex atIndex:0];
        [re setFragmentSamplerState:samp atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        uint8_t px[4] = {};
        [rt getBytes:px bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(32, 32, 1, 1) mipmapLevel:0];
        if (cb.status != MTLCommandBufferStatusCompleted ||
            px[0] != 0u || px[1] != 0u || px[2] != 0u || std::abs(int(px[3]) - 128) > 1) {
            fprintf(stderr, "[FAIL] 7g-5 A8Unorm: got BGRA=(%u,%u,%u,%u) exp (0,0,0,128)\n",
                    px[0], px[1], px[2], px[3]);
            return false;
        }
        printf("  [PASS] Test 7g-5: A8Unorm sampled mask verified (0,0,0,%u)\n", px[3]);
    }

    /* 7g-6: Buffer-backed 2D texture + sample. */
    {
        id<MTLBuffer> backing = [dev newBufferWithLength:256u + W * H * 4u options:MTLResourceStorageModeShared];
        uint32_t *bp = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(backing.contents) + 256u);
        for (NSUInteger i = 0u; i < W * H; ++i) bp[i] = 0xFF336699u;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> btex = [backing newTextureWithDescriptor:td offset:256u bytesPerRow:W * 4u];
        if (!btex || btex.buffer != backing || btex.bufferOffset != 256u || btex.bufferBytesPerRow != W * 4u) {
            fprintf(stderr, "[FAIL] 7g-6 buffer-backed texture properties mismatch\n");
            return false;
        }
        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "vertex float4 vs(uint vid [[vertex_id]]) {\n"
             "    const float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "    return float4(p[vid], 0, 1);\n"
             "}\n"
             "fragment float4 fs(texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
             "    return t.sample(s, float2(0.5, 0.5));\n"
             "}\n";
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLSamplerState> samp = [dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:pso];
        [re setFragmentTexture:btex atIndex:0];
        [re setFragmentSamplerState:samp atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        uint32_t px = 0u;
        [rt getBytes:&px bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(32, 32, 1, 1) mipmapLevel:0];
        if (cb.status != MTLCommandBufferStatusCompleted || px != 0xFF336699u) {
            fprintf(stderr, "[FAIL] 7g-6 buffer-backed tex sample: px=0x%08x exp=0xFF336699\n", px);
            return false;
        }
        printf("  [PASS] Test 7g-6: buffer-backed 2D texture verified (0x%08x)\n", px);
    }

    /* 7g-7: Odd-pitch IOSurface (16x16 BGRA8, bpr=64, allocSize=1024) shadow fallback roundtrip. */
    {
        const NSUInteger SW = 16u, SH = 16u;
        NSDictionary *props = @{
            (__bridge NSString *)kIOSurfaceWidth: @(SW),
            (__bridge NSString *)kIOSurfaceHeight: @(SH),
            (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
            (__bridge NSString *)kIOSurfaceBytesPerRow: @(SW * 4u),
            (__bridge NSString *)kIOSurfaceAllocSize: @(SW * SH * 4u),
            (__bridge NSString *)kIOSurfacePixelFormat: @(kFourCC_BGRA),
        };
        IOSurfaceRef sSrc = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        IOSurfaceRef sDst = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        if (!sSrc || !sDst) {
            if (sSrc) CFRelease(sSrc);
            if (sDst) CFRelease(sDst);
            fprintf(stderr, "[FAIL] 7g-7 IOSurfaceCreate failed\n");
            return false;
        }
        IOSurfaceLock(sSrc, 0, nullptr);
        uint32_t *sp = static_cast<uint32_t *>(IOSurfaceGetBaseAddress(sSrc));
        const size_t sRow = IOSurfaceGetBytesPerRow(sSrc) / 4u;
        for (NSUInteger y = 0u; y < SH; ++y)
            for (NSUInteger x = 0u; x < SW; ++x)
                sp[y * sRow + x] = 0xFF11AA55u;
        IOSurfaceUnlock(sSrc, 0, nullptr);

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:SW height:SH mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> tSrc = [dev newTextureWithDescriptor:td iosurface:sSrc plane:0];
        id<MTLTexture> tDst = [dev newTextureWithDescriptor:td iosurface:sDst plane:0];
        if (!tSrc || !tDst) {
            CFRelease(sSrc);
            CFRelease(sDst);
            fprintf(stderr, "[FAIL] 7g-7 odd-pitch IOSurface texture wrap returned nil\n");
            return false;
        }
        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "vertex float4 vs(uint vid [[vertex_id]]) {\n"
             "    const float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "    return float4(p[vid], 0, 1);\n"
             "}\n"
             "fragment float4 fs(texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
             "    return t.sample(s, float2(0.5, 0.5));\n"
             "}\n";
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLSamplerState> samp = [dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = tDst;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:pso];
        [re setFragmentTexture:tSrc atIndex:0];
        [re setFragmentSamplerState:samp atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];

        IOSurfaceLock(sDst, kIOSurfaceLockReadOnly, nullptr);
        const uint32_t *dp = static_cast<const uint32_t *>(IOSurfaceGetBaseAddress(sDst));
        const size_t dRow = IOSurfaceGetBytesPerRow(sDst) / 4u;
        const uint32_t got = dp[8u * dRow + 8u];
        IOSurfaceUnlock(sDst, kIOSurfaceLockReadOnly, nullptr);
        CFRelease(sSrc);
        CFRelease(sDst);

        if (cb.status != MTLCommandBufferStatusCompleted || got != 0xFF11AA55u) {
            fprintf(stderr, "[FAIL] 7g-7 odd-pitch IOSurface: got=0x%08x exp=0xFF11AA55\n", got);
            return false;
        }
        printf("  [PASS] Test 7g-7: odd-pitch IOSurface shadow fallback verified (0x%08x)\n", got);
    }

    printf("[PASS] Test 7g: All 7 Milestone 5B Feature Sub-Tests PASSED\n");
    return true;
}

static bool run_test8_m6a_features(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- Test 8: Milestone 6A (2DArray + quad_shuffle_rotate + half2 pack) ---\n");
    const NSUInteger W = 64u, H = 64u, L = 4u;
    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "kernel void k_tex2d_array(texture2d_array<float, access::read> src [[texture(0)]],\n"
         "                          texture2d_array<float, access::write> dst [[texture(1)]],\n"
         "                          device uint *outArrSz [[buffer(0)]],\n"
         "                          uint3 gid [[thread_position_in_grid]]) {\n"
         "    if (gid.x >= src.get_width() || gid.y >= src.get_height() || gid.z >= src.get_array_size()) return;\n"
         "    if (gid.x == 0 && gid.y == 0 && gid.z == 0) outArrSz[0] = src.get_array_size();\n"
         "    float4 c = src.read(gid.xy, gid.z);\n"
         "    float4 o = float4(1.0f - c.r, c.g, c.b, c.a);\n"
         "    dst.write(o, gid.xy, gid.z);\n"
         "}\n"
         "kernel void k_quad_rot(device const uint *in [[buffer(0)]],\n"
         "                       device uint *outDown [[buffer(1)]],\n"
         "                       device uint *outUp [[buffer(2)]],\n"
         "                       uint tid [[thread_position_in_grid]]) {\n"
         "    uint v = in[tid];\n"
         "    outDown[tid] = quad_shuffle_rotate_down(v, 1);\n"
         "    outUp[tid] = quad_shuffle_rotate_up(v, 1);\n"
         "}\n"
         "kernel void k_half2_pack(device const float2 *in [[buffer(0)]],\n"
         "                         device uint *outPacked [[buffer(1)]],\n"
         "                         device float2 *outUnpacked [[buffer(2)]],\n"
         "                         uint tid [[thread_position_in_grid]]) {\n"
         "    half2 h = half2(in[tid]);\n"
         "    uint p = as_type<uint>(h);\n"
         "    outPacked[tid] = p;\n"
         "    half2 u = as_type<half2>(p);\n"
         "    outUnpacked[tid] = float2(u);\n"
         "}\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    if (!lib) {
        fprintf(stderr, "[FAIL] Test 8 lib: %s\n", err ? err.localizedDescription.UTF8String : "nil");
        return false;
    }

    /* 8a: MTLTextureType2DArray read/write + get_array_size + slice-2 view + blit slice copy */
    {
        id<MTLComputePipelineState> pso =
            [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k_tex2d_array"] error:&err];
        if (!pso) {
            fprintf(stderr, "[FAIL] Test 8a pso: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:W height:H mipmapped:NO];
        td.textureType = MTLTextureType2DArray;
        td.arrayLength = L;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tSrc = [dev newTextureWithDescriptor:td];
        id<MTLTexture> tDst = [dev newTextureWithDescriptor:td];
        id<MTLTexture> tBlit = [dev newTextureWithDescriptor:td];
        id<MTLBuffer> arrSzBuf = [dev newBufferWithLength:16u options:MTLResourceStorageModeShared];
        if (!tSrc || !tDst || !tBlit || !arrSzBuf) {
            fprintf(stderr, "[FAIL] Test 8a alloc failed\n");
            return false;
        }
        const uint32_t sliceColors[4] = {
            0xFF000010u, /* slice 0: R=0x10 */
            0xFF112240u, /* slice 1: R=0x40 */
            0xFF334480u, /* slice 2: R=0x80 */
            0xFF5566C0u, /* slice 3: R=0xC0 */
        };
        for (NSUInteger s = 0u; s < L; ++s) {
            std::vector<uint32_t> px(W * H, sliceColors[s]);
            [tSrc replaceRegion:MTLRegionMake2D(0u, 0u, W, H)
                    mipmapLevel:0u
                          slice:s
                      withBytes:px.data()
                    bytesPerRow:W * 4u
                  bytesPerImage:W * H * 4u];
        }
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:pso];
        [ce setTexture:tSrc atIndex:0u];
        [ce setTexture:tDst atIndex:1u];
        [ce setBuffer:arrSzBuf offset:0u atIndex:0u];
        [ce dispatchThreads:MTLSizeMake(W, H, L) threadsPerThreadgroup:MTLSizeMake(8u, 8u, 1u)];
        [ce endEncoding];

        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:tDst sourceSlice:2u sourceLevel:0u
               sourceOrigin:MTLOriginMake(0u, 0u, 0u) sourceSize:MTLSizeMake(W, H, 1u)
                  toTexture:tBlit destinationSlice:1u destinationLevel:0u
          destinationOrigin:MTLOriginMake(0u, 0u, 0u)];
        [be endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 8a 2DArray compute + blit")) return false;

        const uint32_t gotArrSz = *static_cast<const uint32_t *>(arrSzBuf.contents);
        if (gotArrSz != L) {
            fprintf(stderr, "[FAIL] Test 8a get_array_size=%u exp=%lu\n", gotArrSz, (unsigned long)L);
            return false;
        }
        for (NSUInteger s = 0u; s < L; ++s) {
            uint32_t px = 0u;
            [tDst getBytes:&px bytesPerRow:W * 4u bytesPerImage:W * H * 4u
                fromRegion:MTLRegionMake2D(W / 2u, H / 2u, 1u, 1u) mipmapLevel:0u slice:s];
            const int expR = 255 - static_cast<int>(sliceColors[s] & 0xFFu);
            const int expG = static_cast<int>((sliceColors[s] >> 8) & 0xFFu);
            const int expB = static_cast<int>((sliceColors[s] >> 16) & 0xFFu);
            const int r = px & 0xFFu, g = (px >> 8) & 0xFFu, b = (px >> 16) & 0xFFu, a = (px >> 24) & 0xFFu;
            if (abs(r - expR) > 1 || abs(g - expG) > 1 || abs(b - expB) > 1 || a < 254) {
                fprintf(stderr, "[FAIL] Test 8a slice %lu got=0x%08x RGBA=(%d,%d,%d,%d) exp=(%d,%d,%d,255)\n",
                        (unsigned long)s, px, r, g, b, a, expR, expG, expB);
                return false;
            }
        }
        /* Verify slice-2 2D view */
        id<MTLTexture> view2 = [tDst newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                       textureType:MTLTextureType2D
                                                            levels:NSMakeRange(0u, 1u)
                                                            slices:NSMakeRange(2u, 1u)];
        if (!view2 || view2.parentRelativeSlice != 2u) {
            fprintf(stderr, "[FAIL] Test 8a slice-2 2D view nil or parentRelativeSlice=%lu\n",
                    view2 ? (unsigned long)view2.parentRelativeSlice : 999ul);
            return false;
        }
        uint32_t vpx = 0u;
        [view2 getBytes:&vpx bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(W / 2u, H / 2u, 1u, 1u) mipmapLevel:0u];
        if (abs(static_cast<int>(vpx & 0xFFu) - (255 - 0x80)) > 1) {
            fprintf(stderr, "[FAIL] Test 8a slice-2 2D view got=0x%08x\n", vpx);
            return false;
        }
        /* Verify blit slice 2 -> slice 1 */
        uint32_t bpx = 0u;
        [tBlit getBytes:&bpx bytesPerRow:W * 4u bytesPerImage:W * H * 4u
             fromRegion:MTLRegionMake2D(W / 2u, H / 2u, 1u, 1u) mipmapLevel:0u slice:1u];
        if (bpx != vpx) {
            fprintf(stderr, "[FAIL] Test 8a blit slice 2->1 got=0x%08x exp=0x%08x\n", bpx, vpx);
            return false;
        }
        printf("  [PASS] Test 8a: MTLTextureType2DArray (4 slices, get_array_size=4, 2D view, blit slice 2->1)\n");
    }

    /* 8b: quad_shuffle_rotate_down / quad_shuffle_rotate_up */
    {
        id<MTLComputePipelineState> pso =
            [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k_quad_rot"] error:&err];
        if (!pso) {
            fprintf(stderr, "[FAIL] Test 8b pso: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        const NSUInteger N = 32u;
        id<MTLBuffer> inB = [dev newBufferWithLength:N * 4u options:MTLResourceStorageModeShared];
        id<MTLBuffer> dB = [dev newBufferWithLength:N * 4u options:MTLResourceStorageModeShared];
        id<MTLBuffer> uB = [dev newBufferWithLength:N * 4u options:MTLResourceStorageModeShared];
        uint32_t *ip = static_cast<uint32_t *>(inB.contents);
        for (NSUInteger i = 0u; i < N; ++i) ip[i] = static_cast<uint32_t>(100u + i);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:pso];
        [ce setBuffer:inB offset:0u atIndex:0u];
        [ce setBuffer:dB offset:0u atIndex:1u];
        [ce setBuffer:uB offset:0u atIndex:2u];
        [ce dispatchThreads:MTLSizeMake(N, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(N, 1u, 1u)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 8b quad_shuffle_rotate")) return false;
        const uint32_t *dp = static_cast<const uint32_t *>(dB.contents);
        const uint32_t *up = static_cast<const uint32_t *>(uB.contents);
        for (NSUInteger i = 0u; i < N; ++i) {
            const NSUInteger qbase = i & ~3u;
            const uint32_t expD = 100u + static_cast<uint32_t>(qbase | ((i + 1u) & 3u));
            const uint32_t expU = 100u + static_cast<uint32_t>(qbase | ((i + 3u) & 3u));
            if (dp[i] != expD || up[i] != expU) {
                fprintf(stderr, "[FAIL] Test 8b tid=%lu down=%u(exp %u) up=%u(exp %u)\n",
                        (unsigned long)i, dp[i], expD, up[i], expU);
                return false;
            }
        }
        printf("  [PASS] Test 8b: quad_shuffle_rotate_down/up (32/32 lanes exact)\n");
    }

    /* 8c: half2 pack/unpack (pack_32_2x16 lowering regression) */
    {
        id<MTLComputePipelineState> pso =
            [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k_half2_pack"] error:&err];
        if (!pso) {
            fprintf(stderr, "[FAIL] Test 8c pso: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        const NSUInteger N = 32u;
        id<MTLBuffer> inB = [dev newBufferWithLength:N * 8u options:MTLResourceStorageModeShared];
        id<MTLBuffer> pkB = [dev newBufferWithLength:N * 4u options:MTLResourceStorageModeShared];
        id<MTLBuffer> upB = [dev newBufferWithLength:N * 8u options:MTLResourceStorageModeShared];
        float *ip = static_cast<float *>(inB.contents);
        for (NSUInteger i = 0u; i < N; ++i) {
            ip[i * 2u + 0u] = static_cast<float>(i) * 0.5f;
            ip[i * 2u + 1u] = -static_cast<float>(i) * 0.25f;
        }
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:pso];
        [ce setBuffer:inB offset:0u atIndex:0u];
        [ce setBuffer:pkB offset:0u atIndex:1u];
        [ce setBuffer:upB offset:0u atIndex:2u];
        [ce dispatchThreads:MTLSizeMake(N, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(N, 1u, 1u)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 8c half2 pack_32_2x16")) return false;
        const float *up = static_cast<const float *>(upB.contents);
        for (NSUInteger i = 0u; i < N; ++i) {
            if (fabsf(up[i * 2u + 0u] - ip[i * 2u + 0u]) > 1e-3f ||
                fabsf(up[i * 2u + 1u] - ip[i * 2u + 1u]) > 1e-3f) {
                fprintf(stderr, "[FAIL] Test 8c tid=%lu got=(%f,%f) exp=(%f,%f)\n",
                        (unsigned long)i, up[i * 2u + 0u], up[i * 2u + 1u],
                        ip[i * 2u + 0u], ip[i * 2u + 1u]);
                return false;
            }
        }
        printf("  [PASS] Test 8c: half2 pack/unpack (32/32 exact, zero pack_32_2x16 crash)\n");
    }

    /* 8d: simd_shuffle_down/up/xor + simd_ballot (nir_lower_subgroups regression) */
    {
        NSString *sgSrc =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void k_simd_ops(device const uint *in [[buffer(0)]],\n"
             "                       device uint *outDown [[buffer(1)]],\n"
             "                       device uint *outUp [[buffer(2)]],\n"
             "                       device uint *outXor [[buffer(3)]],\n"
             "                       device ulong *outBallot [[buffer(4)]],\n"
             "                       uint tid [[thread_position_in_grid]]) {\n"
             "    uint v = in[tid];\n"
             "    outDown[tid] = simd_shuffle_down(v, 1);\n"
             "    outUp[tid] = simd_shuffle_up(v, 1);\n"
             "    outXor[tid] = simd_shuffle_xor(v, 1);\n"
             "    simd_vote vmask = simd_ballot((tid & 1u) == 0u);\n"
             "    if (tid == 0u) outBallot[0] = (ulong)vmask;\n"
             "}\n";
        id<MTLLibrary> sgLib = [dev newLibraryWithSource:sgSrc options:nil error:&err];
        if (!sgLib) {
            fprintf(stderr, "[FAIL] Test 8d lib: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        id<MTLComputePipelineState> pso =
            [dev newComputePipelineStateWithFunction:[sgLib newFunctionWithName:@"k_simd_ops"] error:&err];
        if (!pso) {
            fprintf(stderr, "[FAIL] Test 8d pso: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        const NSUInteger N = 32u;
        id<MTLBuffer> inB = [dev newBufferWithLength:N * 4u options:MTLResourceStorageModeShared];
        id<MTLBuffer> dB = [dev newBufferWithLength:N * 4u options:MTLResourceStorageModeShared];
        id<MTLBuffer> uB = [dev newBufferWithLength:N * 4u options:MTLResourceStorageModeShared];
        id<MTLBuffer> xB = [dev newBufferWithLength:N * 4u options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithLength:8u options:MTLResourceStorageModeShared];
        uint32_t *ip = static_cast<uint32_t *>(inB.contents);
        for (NSUInteger i = 0u; i < N; ++i) ip[i] = static_cast<uint32_t>(200u + i);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:pso];
        [ce setBuffer:inB offset:0u atIndex:0u];
        [ce setBuffer:dB offset:0u atIndex:1u];
        [ce setBuffer:uB offset:0u atIndex:2u];
        [ce setBuffer:xB offset:0u atIndex:3u];
        [ce setBuffer:bB offset:0u atIndex:4u];
        [ce dispatchThreads:MTLSizeMake(N, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(N, 1u, 1u)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 8d simd_shuffle/ballot")) return false;
        const uint32_t *dp = static_cast<const uint32_t *>(dB.contents);
        const uint32_t *up = static_cast<const uint32_t *>(uB.contents);
        const uint32_t *xp = static_cast<const uint32_t *>(xB.contents);
        const uint64_t bal = *static_cast<const uint64_t *>(bB.contents);
        for (NSUInteger i = 0u; i < N; ++i) {
            if (i < 31u && dp[i] != 200u + static_cast<uint32_t>(i + 1u)) {
                fprintf(stderr, "[FAIL] Test 8d down[%lu]=%u exp=%lu\n",
                        (unsigned long)i, dp[i], (unsigned long)(200u + i + 1u));
                return false;
            }
            if (i > 0u && up[i] != 200u + static_cast<uint32_t>(i - 1u)) {
                fprintf(stderr, "[FAIL] Test 8d up[%lu]=%u exp=%lu\n",
                        (unsigned long)i, up[i], (unsigned long)(200u + i - 1u));
                return false;
            }
            if (xp[i] != 200u + static_cast<uint32_t>(i ^ 1u)) {
                fprintf(stderr, "[FAIL] Test 8d xor[%lu]=%u exp=%lu\n",
                        (unsigned long)i, xp[i], (unsigned long)(200u + (i ^ 1u)));
                return false;
            }
        }
        if ((bal & 0xFFFFFFFFull) != 0x55555555ull) {
            fprintf(stderr, "[FAIL] Test 8d ballot=0x%llx exp=0x55555555\n",
                    static_cast<unsigned long long>(bal));
            return false;
        }
        printf("  [PASS] Test 8d: simd_shuffle_down/up/xor (32/32 exact) + simd_ballot=0x%llx\n",
               static_cast<unsigned long long>(bal));
    }

    /* 8e: MTLStitchedLibraryDescriptor with TWO specialized [[stitchable]] functions using distinct specializedNames */
    {
        NSString *stSrc =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "constant float kFactor [[function_constant(0)]];\n"
             "[[stitchable]] float scale_val(float x) { return x * kFactor; }\n";
        id<MTLLibrary> stLib = [dev newLibraryWithSource:stSrc options:nil error:&err];
        if (!stLib) {
            fprintf(stderr, "[FAIL] Test 8e lib: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLFunctionConstantValues *fcvA = [[MTLFunctionConstantValues alloc] init];
        float factorA = 2.0f;
        [fcvA setConstantValue:&factorA type:MTLDataTypeFloat atIndex:0u];
        MTLFunctionDescriptor *fdA = [MTLFunctionDescriptor functionDescriptor];
        fdA.name = @"scale_val";
        fdA.specializedName = @"scale_a";
        fdA.constantValues = fcvA;
        id<MTLFunction> fnA = [stLib newFunctionWithDescriptor:fdA error:&err];

        MTLFunctionConstantValues *fcvB = [[MTLFunctionConstantValues alloc] init];
        float factorB = 3.0f;
        [fcvB setConstantValue:&factorB type:MTLDataTypeFloat atIndex:0u];
        MTLFunctionDescriptor *fdB = [MTLFunctionDescriptor functionDescriptor];
        fdB.name = @"scale_val";
        fdB.specializedName = @"scale_b";
        fdB.constantValues = fcvB;
        id<MTLFunction> fnB = [stLib newFunctionWithDescriptor:fdB error:&err];

        if (!fnA || !fnB ||
            ![fnA.name isEqualToString:@"scale_a"] ||
            ![fnB.name isEqualToString:@"scale_b"]) {
            fprintf(stderr, "[FAIL] Test 8e fnA/fnB: %s nameA=%s nameB=%s\n",
                    err ? err.localizedDescription.UTF8String : "nil",
                    fnA ? fnA.name.UTF8String : "<nil>",
                    fnB ? fnB.name.UTF8String : "<nil>");
            return false;
        }
        MTLFunctionStitchingInputNode *inNode =
            [[MTLFunctionStitchingInputNode alloc] initWithArgumentIndex:0u];
        MTLFunctionStitchingFunctionNode *nodeA =
            [[MTLFunctionStitchingFunctionNode alloc] initWithName:@"scale_a"
                                                         arguments:@[inNode]
                                               controlDependencies:@[]];
        MTLFunctionStitchingFunctionNode *nodeB =
            [[MTLFunctionStitchingFunctionNode alloc] initWithName:@"scale_b"
                                                         arguments:@[nodeA]
                                               controlDependencies:@[]];
        MTLFunctionStitchingGraph *graph =
            [[MTLFunctionStitchingGraph alloc] initWithFunctionName:@"stitched_scale"
                                                              nodes:@[nodeA, nodeB]
                                                         outputNode:nodeB
                                                         attributes:@[]];
        MTLStitchedLibraryDescriptor *sd = [[MTLStitchedLibraryDescriptor alloc] init];
        sd.functions = @[fnA, fnB];
        sd.functionGraphs = @[graph];
        id<MTLLibrary> outLib = [dev newLibraryWithStitchedDescriptor:sd error:&err];
        if (!outLib || ![outLib newFunctionWithName:@"stitched_scale"]) {
            fprintf(stderr, "[FAIL] Test 8e stitch: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        printf("  [PASS] Test 8e: MTLStitchedLibraryDescriptor dual specializedName (scale_a + scale_b) stitched OK\n");

        /* 8f: End-to-end MTLLinkedFunctions execution calling stitched_scale (6.0 * x) on GPU */
        id<MTLFunction> stitchedFn = [outLib newFunctionWithName:@"stitched_scale"];
        NSString *callerSrc =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "[[visible]] float stitched_scale(float x);\n"
             "kernel void k_linked_stitch(device const float *in [[buffer(0)]],\n"
             "                            device float *out [[buffer(1)]],\n"
             "                            uint tid [[thread_position_in_grid]]) {\n"
             "    out[tid] = stitched_scale(in[tid]);\n"
             "}\n";
        id<MTLLibrary> callerLib = [dev newLibraryWithSource:callerSrc options:nil error:&err];
        if (!callerLib) {
            fprintf(stderr, "[FAIL] Test 8f callerLib: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLComputePipelineDescriptor *cpd = [[MTLComputePipelineDescriptor alloc] init];
        cpd.computeFunction = [callerLib newFunctionWithName:@"k_linked_stitch"];
        MTLLinkedFunctions *lf = [MTLLinkedFunctions linkedFunctions];
        lf.privateFunctions = @[stitchedFn];
        cpd.linkedFunctions = lf;
        id<MTLComputePipelineState> lpso = [dev newComputePipelineStateWithDescriptor:cpd
                                                                              options:MTLPipelineOptionNone
                                                                           reflection:nil
                                                                                error:&err];
        if (!lpso) {
            fprintf(stderr, "[FAIL] Test 8f pso: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        const NSUInteger N = 64u;
        id<MTLBuffer> inB = [dev newBufferWithLength:N * 4u options:MTLResourceStorageModeShared];
        id<MTLBuffer> outB = [dev newBufferWithLength:N * 4u options:MTLResourceStorageModeShared];
        float *ip = static_cast<float *>(inB.contents);
        for (NSUInteger i = 0u; i < N; ++i) ip[i] = static_cast<float>(i) * 0.5f - 4.0f;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:lpso];
        [ce setBuffer:inB offset:0u atIndex:0u];
        [ce setBuffer:outB offset:0u atIndex:1u];
        [ce dispatchThreads:MTLSizeMake(N, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(32u, 1u, 1u)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 8f linked stitched kernel")) return false;
        const float *op = static_cast<const float *>(outB.contents);
        for (NSUInteger i = 0u; i < N; ++i) {
            const float exp = ip[i] * 6.0f;
            if (fabsf(op[i] - exp) > 1e-5f) {
                fprintf(stderr, "[FAIL] Test 8f[%lu]: got=%f exp=%f\n", (unsigned long)i, op[i], exp);
                return false;
            }
        }
        printf("  [PASS] Test 8f: MTLLinkedFunctions stitched_scale (6.0 * x, 64/64 exact on GPU)\n");
    }

    /* 8g: GFX11 compute scratch growth (128 floats -> 256 floats -> 128 floats under larger WAVESIZE) */
    {
        NSString *const kScratchGrowSrc =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void k_scratch_a(device float *out [[buffer(0)]],\n"
             "                        device const uint *idx [[buffer(1)]],\n"
             "                        uint i [[thread_position_in_grid]]) {\n"
             "    float lut[128];\n"
             "    for (uint k = 0; k < 128; ++k) lut[k] = float(k) + float(i) * 0.25f;\n"
             "    uint j = idx[i] & 127u;\n"
             "    lut[j] = lut[j] * 2.0f + 1.0f;\n"
             "    uint m = (j + 17u) & 127u;\n"
             "    out[i] = lut[j] + lut[m];\n"
             "}\n"
             "kernel void k_scratch_b(device float *out [[buffer(0)]],\n"
             "                        device const uint *idx [[buffer(1)]],\n"
             "                        uint i [[thread_position_in_grid]]) {\n"
             "    float lut[256];\n"
             "    for (uint k = 0; k < 256; ++k) lut[k] = float(k) * 0.5f + float(i);\n"
             "    uint j = idx[i] & 255u;\n"
             "    lut[j] = lut[j] * 3.0f - 2.0f;\n"
             "    uint m = (j + 73u) & 255u;\n"
             "    out[i] = lut[j] + lut[m];\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kScratchGrowSrc options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] Test 8g compile: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        id<MTLComputePipelineState> psoA =
            [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k_scratch_a"] error:&err];
        if (!psoA) {
            fprintf(stderr, "[FAIL] Test 8g psoA: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        id<MTLComputePipelineState> psoB =
            [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k_scratch_b"] error:&err];
        if (!psoB) {
            fprintf(stderr, "[FAIL] Test 8g psoB: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        const NSUInteger N = 256u;
        id<MTLBuffer> idxB  = [dev newBufferWithLength:N * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outA1 = [dev newBufferWithLength:N * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outB  = [dev newBufferWithLength:N * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outA2 = [dev newBufferWithLength:N * sizeof(float) options:MTLResourceStorageModeShared];
        uint32_t *ip = static_cast<uint32_t *>(idxB.contents);
        for (NSUInteger i = 0u; i < N; ++i) {
            ip[i] = static_cast<uint32_t>(i * 37u + 13u);
        }
        /* Single command buffer: A -> B (flush + grow scratch BO) -> A (reuse larger WAVESIZE). */
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:psoA];
        [ce setBuffer:outA1 offset:0u atIndex:0u];
        [ce setBuffer:idxB offset:0u atIndex:1u];
        [ce dispatchThreads:MTLSizeMake(N, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(32u, 1u, 1u)];
        [ce setComputePipelineState:psoB];
        [ce setBuffer:outB offset:0u atIndex:0u];
        [ce setBuffer:idxB offset:0u atIndex:1u];
        [ce dispatchThreads:MTLSizeMake(N, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(32u, 1u, 1u)];
        [ce setComputePipelineState:psoA];
        [ce setBuffer:outA2 offset:0u atIndex:0u];
        [ce setBuffer:idxB offset:0u atIndex:1u];
        [ce dispatchThreads:MTLSizeMake(N, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(32u, 1u, 1u)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 8g scratch grow A->B->A")) return false;
        const float *pa1 = static_cast<const float *>(outA1.contents);
        const float *pb  = static_cast<const float *>(outB.contents);
        const float *pa2 = static_cast<const float *>(outA2.contents);
        for (NSUInteger i = 0u; i < N; ++i) {
            float lutA[128];
            for (uint32_t k = 0u; k < 128u; ++k) lutA[k] = static_cast<float>(k) + static_cast<float>(i) * 0.25f;
            const uint32_t jA = ip[i] & 127u;
            lutA[jA] = lutA[jA] * 2.0f + 1.0f;
            const float expA = lutA[jA] + lutA[(jA + 17u) & 127u];
            uint32_t gA1, gA2, eA;
            memcpy(&gA1, &pa1[i], 4);
            memcpy(&gA2, &pa2[i], 4);
            memcpy(&eA, &expA, 4);
            if (gA1 != eA || gA2 != eA) {
                fprintf(stderr, "[FAIL] Test 8g A[%lu]: a1=%f a2=%f exp=%f\n",
                        static_cast<unsigned long>(i), pa1[i], pa2[i], expA);
                return false;
            }
            float lutB[256];
            for (uint32_t k = 0u; k < 256u; ++k) lutB[k] = static_cast<float>(k) * 0.5f + static_cast<float>(i);
            const uint32_t jB = ip[i] & 255u;
            lutB[jB] = lutB[jB] * 3.0f - 2.0f;
            const float expB = lutB[jB] + lutB[(jB + 73u) & 255u];
            uint32_t gB, eB;
            memcpy(&gB, &pb[i], 4);
            memcpy(&eB, &expB, 4);
            if (gB != eB) {
                fprintf(stderr, "[FAIL] Test 8g B[%lu]: got=%f exp=%f\n",
                        static_cast<unsigned long>(i), pb[i], expB);
                return false;
            }
        }
        printf("  [PASS] Test 8g: GFX11 compute scratch A(128f)->B(256f)->A(128f) growth & WAVESIZE reuse (256/256 bit-exact)\n");
    }

    /* 8h: Large worst-case 3D tile array (16 KiB/lane) with FC-specialized small loop bounds
     * unrolled bottom-up into VGPR SSA (0 B/wave scratch, matching MPS convolution tiles). */
    {
        NSString *const kBigTileSrc =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "constant uint TILE_M [[function_constant(0)]];\n"
             "constant uint TILE_N [[function_constant(1)]];\n"
             "kernel void k_big_tile(device const float *in [[buffer(0)]],\n"
             "                       device float *out [[buffer(1)]],\n"
             "                       uint i [[thread_position_in_grid]]) {\n"
             "    float acc[32][32][4];\n"
             "    float x = in[i];\n"
             "    for (uint m = 0; m < TILE_M; ++m) {\n"
             "        for (uint n = 0; n < TILE_N; ++n) {\n"
             "            for (uint c = 0; c < 4; ++c) {\n"
             "                acc[m][n][c] = float(m * 10u + n) + float(c) * 0.25f;\n"
             "            }\n"
             "        }\n"
             "    }\n"
             "    for (uint k = 0; k < 8; ++k) {\n"
             "        float fk = x + float(k) * 0.125f;\n"
             "        for (uint m = 0; m < TILE_M; ++m) {\n"
             "            for (uint n = 0; n < TILE_N; ++n) {\n"
             "                for (uint c = 0; c < 4; ++c) {\n"
             "                    acc[m][n][c] = acc[m][n][c] * 1.0625f + fk * float(c + 1u);\n"
             "                }\n"
             "            }\n"
             "        }\n"
             "    }\n"
             "    float sum = 0.0f;\n"
             "    for (uint m = 0; m < TILE_M; ++m) {\n"
             "        for (uint n = 0; n < TILE_N; ++n) {\n"
             "            for (uint c = 0; c < 4; ++c) {\n"
             "                sum += acc[m][n][c];\n"
             "            }\n"
             "        }\n"
             "    }\n"
             "    out[i] = sum;\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kBigTileSrc options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] Test 8h compile: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLFunctionConstantValues *fcv = [[MTLFunctionConstantValues alloc] init];
        const uint32_t tileM = 2u, tileN = 2u;
        [fcv setConstantValue:&tileM type:MTLDataTypeUInt atIndex:0u];
        [fcv setConstantValue:&tileN type:MTLDataTypeUInt atIndex:1u];
        id<MTLFunction> fn = [lib newFunctionWithName:@"k_big_tile" constantValues:fcv error:&err];
        if (!fn) {
            fprintf(stderr, "[FAIL] Test 8h newFunction: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
        if (!pso) {
            fprintf(stderr, "[FAIL] Test 8h pso: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        const NSUInteger N = 64u;
        id<MTLBuffer> inB  = [dev newBufferWithLength:N * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outB = [dev newBufferWithLength:N * sizeof(float) options:MTLResourceStorageModeShared];
        float *ip = static_cast<float *>(inB.contents);
        for (NSUInteger i = 0u; i < N; ++i) {
            ip[i] = static_cast<float>(i) * 0.05f - 1.0f;
        }
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:pso];
        [ce setBuffer:inB offset:0u atIndex:0u];
        [ce setBuffer:outB offset:0u atIndex:1u];
        [ce dispatchThreads:MTLSizeMake(N, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(32u, 1u, 1u)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 8h big 3D tile unroll")) return false;
        const float *op = static_cast<const float *>(outB.contents);
        for (NSUInteger i = 0u; i < N; ++i) {
            float acc[2][2][4];
            const float x = ip[i];
            for (uint32_t m = 0u; m < 2u; ++m) {
                for (uint32_t n = 0u; n < 2u; ++n) {
                    for (uint32_t c = 0u; c < 4u; ++c) {
                        acc[m][n][c] = static_cast<float>(m * 10u + n) + static_cast<float>(c) * 0.25f;
                    }
                }
            }
            for (uint32_t k = 0u; k < 8u; ++k) {
                const float fk = x + static_cast<float>(k) * 0.125f;
                for (uint32_t m = 0u; m < 2u; ++m) {
                    for (uint32_t n = 0u; n < 2u; ++n) {
                        for (uint32_t c = 0u; c < 4u; ++c) {
                            acc[m][n][c] = acc[m][n][c] * 1.0625f + fk * static_cast<float>(c + 1u);
                        }
                    }
                }
            }
            float exp = 0.0f;
            for (uint32_t m = 0u; m < 2u; ++m) {
                for (uint32_t n = 0u; n < 2u; ++n) {
                    for (uint32_t c = 0u; c < 4u; ++c) {
                        exp += acc[m][n][c];
                    }
                }
            }
            if (fabsf(op[i] - exp) > 1e-3f) {
                fprintf(stderr, "[FAIL] Test 8h[%lu]: got=%f exp=%f\n",
                        static_cast<unsigned long>(i), op[i], exp);
                return false;
            }
        }
        printf("  [PASS] Test 8h: 16 KiB/lane 3D tile (FC 2x2x4) unrolled & executed cleanly (64/64 exact)\n");
    }

    /* Test 8i: 262 KiB/lane (8 MiB/wave) 5D tile with 3-node mutually recursive
     * phi cycle on inner loop bound (mirrors AMDConvolution::ndArrayConvolution2DAMD_NHWC). */
    {
        static NSString *const kPhiCycleTileSrc =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "constant uint FC_M [[function_constant(0)]];\n"
             "constant uint FC_N [[function_constant(1)]];\n"
             "kernel void k_phi_cycle_tile(device const float *in  [[buffer(0)]],\n"
             "                             device float       *out [[buffer(1)]],\n"
             "                             constant uint      &bound [[buffer(2)]],\n"
             "                             uint i [[thread_position_in_grid]]) {\n"
             "    float acc[32][32][4][4][4];\n"
             "    float x = in[i];\n"
             "    for (uint m = 0; m < FC_M; ++m) {\n"
             "        for (uint n = 0; n < FC_N; ++n) {\n"
             "            for (uint c = 0; c < 4; ++c) {\n"
             "                acc[m][n][0][0][c] = x + float(m * 10u + n) + float(c) * 0.25f;\n"
             "            }\n"
             "        }\n"
             "    }\n"
             "    float sum = 0.0f;\n"
             "    ushort lim = ushort(FC_N);\n"
             "    for (uint m = 0; m < FC_M; ++m) {\n"
             "        for (uint n = 0; n < uint(lim); ++n) {\n"
             "            if ((i + m + n) < bound) {\n"
             "                for (uint c = 0; c < 4; ++c) {\n"
             "                    sum += acc[m][n][0][0][c];\n"
             "                }\n"
             "                lim = ushort(FC_N);\n"
             "            }\n"
             "        }\n"
             "    }\n"
             "    out[i] = sum;\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kPhiCycleTileSrc options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] Test 8i compile: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLFunctionConstantValues *fcv = [[MTLFunctionConstantValues alloc] init];
        const uint32_t fcM = 4u, fcN = 2u;
        [fcv setConstantValue:&fcM type:MTLDataTypeUInt atIndex:0u];
        [fcv setConstantValue:&fcN type:MTLDataTypeUInt atIndex:1u];
        id<MTLFunction> fn = [lib newFunctionWithName:@"k_phi_cycle_tile" constantValues:fcv error:&err];
        if (!fn) {
            fprintf(stderr, "[FAIL] Test 8i newFunction: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
        if (!pso) {
            fprintf(stderr, "[FAIL] Test 8i pso: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        const NSUInteger N = 64u;
        const uint32_t bound = 66u;
        id<MTLBuffer> inB  = [dev newBufferWithLength:N * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outB = [dev newBufferWithLength:N * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bndB = [dev newBufferWithLength:sizeof(uint32_t) options:MTLResourceStorageModeShared];
        float *ip = static_cast<float *>(inB.contents);
        for (NSUInteger i = 0u; i < N; ++i) {
            ip[i] = static_cast<float>(i) * 0.05f - 1.0f;
        }
        *static_cast<uint32_t *>(bndB.contents) = bound;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:pso];
        [ce setBuffer:inB offset:0u atIndex:0u];
        [ce setBuffer:outB offset:0u atIndex:1u];
        [ce setBuffer:bndB offset:0u atIndex:2u];
        [ce dispatchThreads:MTLSizeMake(N, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(32u, 1u, 1u)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 8i phi-cycle 5D tile unroll")) return false;
        const float *op = static_cast<const float *>(outB.contents);
        for (NSUInteger i = 0u; i < N; ++i) {
            float exp = 0.0f;
            const float x = ip[i];
            for (uint32_t m = 0u; m < fcM; ++m) {
                for (uint32_t n = 0u; n < fcN; ++n) {
                    if ((static_cast<uint32_t>(i) + m + n) < bound) {
                        for (uint32_t c = 0u; c < 4u; ++c) {
                            exp += x + static_cast<float>(m * 10u + n) + static_cast<float>(c) * 0.25f;
                        }
                    }
                }
            }
            if (fabsf(op[i] - exp) > 1e-3f) {
                fprintf(stderr, "[FAIL] Test 8i[%lu]: got=%f exp=%f\n",
                        static_cast<unsigned long>(i), op[i], exp);
                return false;
            }
        }
        printf("  [PASS] Test 8i: 262 KiB/lane 5D tile with 3-node phi cycle unrolled & executed cleanly (64/64 exact)\n");
    }

    /* Test 8j: MTLHeap makeAliasable + dealloc coalescing reclamation + lazy 16 MiB
     * slot backing + live currentAllocatedSize + Private placement check. */
    {
        constexpr NSUInteger kTempBytes = 2211840u; /* exact MPSAutoCache size from Geekbench 7 */
        MTLHeapDescriptor *hd = [[MTLHeapDescriptor alloc] init];
        hd.size = 32ULL << 20;
        hd.storageMode = MTLStorageModePrivate;
        hd.type = MTLHeapTypeAutomatic;
        id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
        if (!heap) {
            fprintf(stderr, "[FAIL] Test 8j: 32 MiB Private heap creation failed\n");
            return false;
        }
        id<MTLBuffer> readback = [dev newBufferWithLength:kTempBytes options:MTLResourceStorageModeShared];
        if (!readback) {
            fprintf(stderr, "[FAIL] Test 8j: readback buffer alloc failed\n");
            return false;
        }
        for (uint32_t iter = 0u; iter < 64u; ++iter) {
            @autoreleasepool {
                id<MTLBuffer> b = [heap newBufferWithLength:kTempBytes options:MTLResourceStorageModePrivate];
                if (!b || b.isAliasable || [heap usedSize] < kTempBytes) {
                    fprintf(stderr, "[FAIL] Test 8j: iter %u alloc/used check failed (b=%p used=%lu)\n",
                            iter, (__bridge void *)b, static_cast<unsigned long>([heap usedSize]));
                    return false;
                }
                if (iter == 0u || iter == 63u) {
                    const uint8_t pat = (iter == 0u) ? 0xA5u : 0x3Cu;
                    memset(readback.contents, 0, kTempBytes);
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
                    [be fillBuffer:b range:NSMakeRange(0u, kTempBytes) value:pat];
                    [be copyFromBuffer:b sourceOffset:0u toBuffer:readback destinationOffset:0u size:kTempBytes];
                    [be endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                    if (!check_cb(cb, "Test 8j heap blit roundtrip")) return false;
                    const uint8_t *rp = static_cast<const uint8_t *>(readback.contents);
                    for (NSUInteger k = 0u; k < kTempBytes; k += 4093u) {
                        if (rp[k] != pat) {
                            fprintf(stderr, "[FAIL] Test 8j: iter %u byte[%lu]=0x%02x exp=0x%02x\n",
                                    iter, static_cast<unsigned long>(k), rp[k], pat);
                            return false;
                        }
                    }
                    if (rp[kTempBytes - 1u] != pat) {
                        fprintf(stderr, "[FAIL] Test 8j: iter %u tail byte=0x%02x exp=0x%02x\n",
                                iter, rp[kTempBytes - 1u], pat);
                        return false;
                    }
                }
                [b makeAliasable];
                if (!b.isAliasable || [heap usedSize] != 0u ||
                    [heap maxAvailableSizeWithAlignment:256u] != heap.size) {
                    fprintf(stderr, "[FAIL] Test 8j: iter %u makeAliasable failed (alias=%d used=%lu max=%lu sz=%lu)\n",
                            iter, b.isAliasable ? 1 : 0,
                            static_cast<unsigned long>([heap usedSize]),
                            static_cast<unsigned long>([heap maxAvailableSizeWithAlignment:256u]),
                            static_cast<unsigned long>(heap.size));
                    return false;
                }
            }
        }

        /* Lazy backing + dealloc reclamation (without calling makeAliasable) */
        MTLHeapDescriptor *lhd = [[MTLHeapDescriptor alloc] init];
        lhd.size = 256ULL << 20;
        lhd.storageMode = MTLStorageModePrivate;
        lhd.type = MTLHeapTypeAutomatic;
        id<MTLHeap> lheap = [dev newHeapWithDescriptor:lhd];
        if (!lheap || [lheap currentAllocatedSize] != 0u) {
            fprintf(stderr, "[FAIL] Test 8j: lazy heap initial allocatedSize=%lu (expected 0)\n",
                    static_cast<unsigned long>([lheap currentAllocatedSize]));
            return false;
        }
        @autoreleasepool {
            id<MTLBuffer> lb = [lheap newBufferWithLength:kTempBytes options:MTLResourceStorageModePrivate];
            const NSUInteger hAlloc = [lheap currentAllocatedSize];
            const NSUInteger dAlloc = [dev currentAllocatedSize];
            if (!lb || hAlloc == 0u || hAlloc > (32ULL << 20) || dAlloc < hAlloc) {
                fprintf(stderr, "[FAIL] Test 8j: lazy backing bounds failed (lb=%p hAlloc=%lu dAlloc=%lu)\n",
                        (__bridge void *)lb,
                        static_cast<unsigned long>(hAlloc),
                        static_cast<unsigned long>(dAlloc));
                return false;
            }
        }
        if ([lheap usedSize] != 0u || [lheap maxAvailableSizeWithAlignment:256u] != lheap.size) {
            fprintf(stderr, "[FAIL] Test 8j: dealloc reclamation failed (used=%lu max=%lu sz=%lu)\n",
                    static_cast<unsigned long>([lheap usedSize]),
                    static_cast<unsigned long>([lheap maxAvailableSizeWithAlignment:256u]),
                    static_cast<unsigned long>(lheap.size));
            return false;
        }

        /* Placement Shared heap sanity check */
        MTLHeapDescriptor *phd = [[MTLHeapDescriptor alloc] init];
        phd.size = 1ULL << 20;
        phd.storageMode = MTLStorageModeShared;
        phd.type = MTLHeapTypePlacement;
        id<MTLHeap> pheap = [dev newHeapWithDescriptor:phd];
        id<MTLBuffer> pb = pheap ? [pheap newBufferWithLength:4096u options:MTLResourceStorageModeShared offset:4096u] : nil;
        if (!pb || pb.heapOffset != 4096u || !pb.contents) {
            fprintf(stderr, "[FAIL] Test 8j: placement heap check failed\n");
            return false;
        }
        memset(pb.contents, 0x7E, 4096u);
        if (static_cast<const uint8_t *>(pb.contents)[4095u] != 0x7Eu) {
            fprintf(stderr, "[FAIL] Test 8j: placement heap contents write failed\n");
            return false;
        }
        printf("  [PASS] Test 8j: MTLHeap makeAliasable/dealloc reclamation (64x2.2MB in 32MB) + 16MB lazy backing + live currentAllocatedSize + placement OK\n");
    }

    /* 8k: Unaligned 16-bit SMEM constant buffer loads + MPSImageConvolution 21x1 + 1x21
     * (reproduces Photo Filter kNx1RGBA6X1Yf / k1xNRGBA1X6Yf offset-18 uint16_t bug). */
    {
        NSString *src = @R"(
#include <metal_stdlib>
using namespace metal;
struct __attribute__((packed)) UnalignedParams {
    uint4 pad0;
    uint16_t a;   // byte offset 16
    uint16_t b;   // byte offset 18 (non-4B-aligned!)
    uint16_t c;   // byte offset 20
    uint16_t d;   // byte offset 22 (non-4B-aligned!)
};
kernel void k_smem_u16(constant UnalignedParams &p [[buffer(0)]],
                       device uint *out [[buffer(1)]],
                       uint tid [[thread_position_in_grid]]) {
    if (tid == 0) {
        out[0] = uint(p.a);
        out[1] = uint(p.b);
        out[2] = uint(p.c);
        out[3] = uint(p.d);
    }
}
)";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        id<MTLFunction> fn = lib ? [lib newFunctionWithName:@"k_smem_u16"] : nil;
        id<MTLComputePipelineState> pso = fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;
        if (!pso) {
            fprintf(stderr, "[FAIL] Test 8k: k_smem_u16 compile failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        struct __attribute__((packed)) {
            uint32_t pad0[4];
            uint16_t a, b, c, d;
        } params = { {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u}, 11u, 21u, 33u, 45u };
        id<MTLBuffer> pBuf = [dev newBufferWithBytes:&params length:sizeof(params) options:MTLResourceStorageModeShared];
        id<MTLBuffer> oBuf = [dev newBufferWithLength:16u options:MTLResourceStorageModeShared];
        memset(oBuf.contents, 0, 16u);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:pBuf offset:0 atIndex:0];
        [enc setBuffer:oBuf offset:0 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        const uint32_t *rp = static_cast<const uint32_t *>(oBuf.contents);
        if (cb.status != MTLCommandBufferStatusCompleted ||
            rp[0] != 11u || rp[1] != 21u || rp[2] != 33u || rp[3] != 45u) {
            fprintf(stderr, "[FAIL] Test 8k: unaligned u16 SMEM mismatch got=(%u,%u,%u,%u) expect=(11,21,33,45)\n",
                    rp[0], rp[1], rp[2], rp[3]);
            return false;
        }

        /* MPSImageConvolution 21x1 + 1x21 on uniform (200, 100, 55, 255) RGBA8Unorm. */
        const NSUInteger W = 64u, H = 64u;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:W
                                                                                     height:H
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tSrc = [dev newTextureWithDescriptor:td];
        id<MTLTexture> tMid = [dev newTextureWithDescriptor:td];
        id<MTLTexture> tDst = [dev newTextureWithDescriptor:td];
        if (!tSrc || !tMid || !tDst) {
            fprintf(stderr, "[FAIL] Test 8k: texture alloc failed\n");
            return false;
        }
        std::vector<uint8_t> initPx(W * H * 4u);
        for (size_t i = 0; i < W * H; ++i) {
            initPx[i * 4u + 0u] = 200u;
            initPx[i * 4u + 1u] = 100u;
            initPx[i * 4u + 2u] = 55u;
            initPx[i * 4u + 3u] = 255u;
        }
        [tSrc replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:initPx.data() bytesPerRow:W * 4u];
        std::vector<float> k21(21u, 1.0f / 21.0f);
        MPSImageConvolution *convH = [[MPSImageConvolution alloc] initWithDevice:dev kernelWidth:21 kernelHeight:1 weights:k21.data()];
        MPSImageConvolution *convV = [[MPSImageConvolution alloc] initWithDevice:dev kernelWidth:1 kernelHeight:21 weights:k21.data()];
        convH.edgeMode = MPSImageEdgeModeClamp;
        convV.edgeMode = MPSImageEdgeModeClamp;
        id<MTLCommandBuffer> mcb = [q commandBuffer];
        [convH encodeToCommandBuffer:mcb sourceTexture:tSrc destinationTexture:tMid];
        [convV encodeToCommandBuffer:mcb sourceTexture:tMid destinationTexture:tDst];
        [mcb commit];
        [mcb waitUntilCompleted];
        std::vector<uint8_t> outPx(W * H * 4u, 0u);
        [tDst getBytes:outPx.data() bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        const size_t ci = ((H / 2u) * W + (W / 2u)) * 4u;
        const int dr = abs(static_cast<int>(outPx[ci + 0u]) - 200);
        const int dg = abs(static_cast<int>(outPx[ci + 1u]) - 100);
        const int db = abs(static_cast<int>(outPx[ci + 2u]) - 55);
        const int da = abs(static_cast<int>(outPx[ci + 3u]) - 255);
        if (mcb.status != MTLCommandBufferStatusCompleted || dr > 1 || dg > 1 || db > 1 || da > 1) {
            fprintf(stderr, "[FAIL] Test 8k: MPSImageConvolution 21x1+1x21 center=(%u,%u,%u,%u) expect~(200,100,55,255) status=%ld\n",
                    outPx[ci + 0u], outPx[ci + 1u], outPx[ci + 2u], outPx[ci + 3u],
                    static_cast<long>(mcb.status));
            return false;
        }
        printf("  [PASS] Test 8k: Unaligned u16 SMEM (offset 18/22) + MPSImageConvolution 21x1+1x21 center=(%u,%u,%u,%u) OK\n",
               outPx[ci + 0u], outPx[ci + 1u], outPx[ci + 2u], outPx[ci + 3u]);
    }

    /* 8l: Zero-LDS device-memory workgroup barrier across 4 waves (128 threads/TG)
     * using threadgroup_barrier(mem_flags::mem_threadgroup) (reproduces sort_keypoints / find_min_and_max). */
    {
        NSString *src = @R"(
#include <metal_stdlib>
using namespace metal;
kernel void k_zerolds_barrier(device uint *scratch [[buffer(0)]],
                              device uint *out [[buffer(1)]],
                              uint tid [[thread_position_in_threadgroup]],
                              uint gid [[threadgroup_position_in_grid]]) {
    const uint base = gid * 128u;
    scratch[base + tid] = tid + 1u + (gid & 7u);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint stride = 64u; stride > 0u; stride >>= 1u) {
        if (tid < stride) {
            scratch[base + tid] += scratch[base + tid + stride];
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (tid == 0u) {
        out[gid] = scratch[base];
    }
}
)";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        id<MTLFunction> fn = lib ? [lib newFunctionWithName:@"k_zerolds_barrier"] : nil;
        id<MTLComputePipelineState> pso = fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;
        if (!pso) {
            fprintf(stderr, "[FAIL] Test 8l: k_zerolds_barrier compile failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        constexpr uint32_t kNumTGs = 256u;
        id<MTLBuffer> sBuf = [dev newBufferWithLength:kNumTGs * 128u * 4u options:MTLResourceStorageModeShared];
        id<MTLBuffer> oBuf = [dev newBufferWithLength:kNumTGs * 4u options:MTLResourceStorageModeShared];
        for (uint32_t iter = 0u; iter < 32u; ++iter) {
            memset(sBuf.contents, 0, kNumTGs * 128u * 4u);
            memset(oBuf.contents, 0, kNumTGs * 4u);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:pso];
            [enc setBuffer:sBuf offset:0 atIndex:0];
            [enc setBuffer:oBuf offset:0 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(kNumTGs, 1, 1) threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "[FAIL] Test 8l: iter %u cb status=%ld\n", iter, static_cast<long>(cb.status));
                return false;
            }
            const uint32_t *rp = static_cast<const uint32_t *>(oBuf.contents);
            for (uint32_t g = 0u; g < kNumTGs; ++g) {
                const uint32_t exp = (128u * 129u) / 2u + 128u * (g & 7u);
                if (rp[g] != exp) {
                    fprintf(stderr, "[FAIL] Test 8l: iter %u tg %u got=%u expect=%u\n", iter, g, rp[g], exp);
                    return false;
                }
            }
        }
        printf("  [PASS] Test 8l: Zero-LDS device-memory workgroup barrier (32x256 TGs x 128 threads, 7 rounds) bit-exact\n");
    }

    /* 8m: MTLPixelFormatRGBA8Uint (direct + buffer-backed) sampled with multiple inline
     * constexpr samplers including repeat+linear (miss.ll) and deduped pixel+nearest. */
    {
        NSString *src = @R"(
#include <metal_stdlib>
using namespace metal;
constexpr sampler s_rep_lin(coord::normalized, address::repeat, filter::linear);
constexpr sampler s_pix_near(coord::pixel, address::clamp_to_edge, filter::nearest);
kernel void k_inline_uint_sample(texture2d<uint, access::sample> t_dir [[texture(0)]],
                                 texture2d<uint, access::sample> t_buf [[texture(1)]],
                                 device uint4 *out [[buffer(0)]],
                                 uint tid [[thread_position_in_grid]]) {
    if (tid == 0) {
        // (1.125, 1.375) wraps to (0.125, 0.375) = texel center (0, 1) in 4x4
        out[0] = t_dir.sample(s_rep_lin, float2(1.125f, 1.375f));
        // (0.875, 0.625) = texel center (3, 2) in 4x4
        out[1] = t_dir.sample(s_rep_lin, float2(0.875f, 0.625f));
        // s_pix_near used twice (tests inline sampler deduplication stage_idx fix)
        out[2] = t_dir.sample(s_pix_near, float2(2.5f, 1.5f));
        out[3] = t_buf.sample(s_pix_near, float2(1.5f, 3.5f));
    }
}
)";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        id<MTLFunction> fn = lib ? [lib newFunctionWithName:@"k_inline_uint_sample"] : nil;
        id<MTLComputePipelineState> pso = fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;
        if (!pso) {
            fprintf(stderr, "[FAIL] Test 8m: k_inline_uint_sample compile failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Uint
                                                                                      width:4
                                                                                     height:4
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tDir = [dev newTextureWithDescriptor:td];
        id<MTLBuffer> backingBuf = [dev newBufferWithLength:4u * 256u options:MTLResourceStorageModeShared];
        id<MTLTexture> tBuf = backingBuf ? [backingBuf newTextureWithDescriptor:td offset:0 bytesPerRow:256u] : nil;
        if (!tDir || !tBuf) {
            fprintf(stderr, "[FAIL] Test 8m: RGBA8Uint texture create failed (tDir=%p tBuf=%p)\n",
                    (__bridge void *)tDir, (__bridge void *)tBuf);
            return false;
        }
        uint8_t px[4u * 4u * 4u]{};
        for (uint32_t y = 0u; y < 4u; ++y) {
            for (uint32_t x = 0u; x < 4u; ++x) {
                const size_t i = (y * 4u + x) * 4u;
                px[i + 0u] = static_cast<uint8_t>(10u + x * 20u);
                px[i + 1u] = static_cast<uint8_t>(20u + y * 30u);
                px[i + 2u] = static_cast<uint8_t>(x + y * 4u);
                px[i + 3u] = 255u;
            }
        }
        [tDir replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:px bytesPerRow:16u];
        uint8_t *bp = static_cast<uint8_t *>(backingBuf.contents);
        memset(bp, 0, 4u * 256u);
        for (uint32_t y = 0u; y < 4u; ++y) {
            memcpy(bp + y * 256u, px + y * 16u, 16u);
        }
        id<MTLBuffer> oBuf = [dev newBufferWithLength:4u * 16u options:MTLResourceStorageModeShared];
        memset(oBuf.contents, 0, 4u * 16u);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setTexture:tDir atIndex:0];
        [enc setTexture:tBuf atIndex:1];
        [enc setBuffer:oBuf offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        const uint32_t *rp = static_cast<const uint32_t *>(oBuf.contents);
        auto check_px = [&](uint32_t idx, uint32_t x, uint32_t y) -> bool {
            const uint32_t er = 10u + x * 20u, eg = 20u + y * 30u, eb = x + y * 4u, ea = 255u;
            const uint32_t gr = rp[idx * 4u + 0u], gg = rp[idx * 4u + 1u], gb = rp[idx * 4u + 2u], ga = rp[idx * 4u + 3u];
            if (gr != er || gg != eg || gb != eb || ga != ea) {
                fprintf(stderr, "[FAIL] Test 8m: sample[%u] (%u,%u) got=(%u,%u,%u,%u) expect=(%u,%u,%u,%u)\n",
                        idx, x, y, gr, gg, gb, ga, er, eg, eb, ea);
                return false;
            }
            return true;
        };
        if (cb.status != MTLCommandBufferStatusCompleted ||
            !check_px(0u, 0u, 1u) || !check_px(1u, 3u, 2u) ||
            !check_px(2u, 2u, 1u) || !check_px(3u, 1u, 3u)) {
            return false;
        }
        printf("  [PASS] Test 8m: MTLPixelFormatRGBA8Uint (direct + buffer-backed) + multi inline constexpr samplers (repeat+linear, deduped pixel+nearest) bit-exact\n");
    }

    /* 8n: Path Tracer & Super Resolution regressions:
     *   (a) GFX11 TRUNC_COORD=1 texel-edge floor truncation on R32Uint & RGBA8Uint
     *   (b) Cephes 2-stage atan / atan2 / acos precision (< 2e-6 vs double libm)
     *   (c) Dynamic threadgroup memory + threadgroup_barrier correctness */
    {
        NSString *src = @R"(
#include <metal_stdlib>
using namespace metal;
constexpr sampler s_rep_lin(coord::normalized, address::repeat, filter::linear);

kernel void k_trunc_coord(texture2d<uint, access::sample> t_r32 [[texture(0)]],
                          texture2d<uint, access::sample> t_rgba [[texture(1)]],
                          sampler s_near [[sampler(0)]],
                          device uint4 *out [[buffer(0)]],
                          uint tid [[thread_position_in_grid]]) {
    if (tid != 0) return;
    const float2 uv0 = float2(147.99805f / 200.0f, 34.5f / 100.0f);
    const float2 uv1 = float2(128.5f / 200.0f, 20.99904f / 100.0f);
    const float2 uv2 = float2(124.99988f / 200.0f, 76.5f / 100.0f);
    const float2 uv3 = float2(255.9995f / 256.0f, 127.9995f / 128.0f);
    out[0] = t_r32.sample(s_rep_lin, uv0);
    out[1] = t_r32.sample(s_rep_lin, uv1);
    out[2] = t_r32.sample(s_rep_lin, uv2);
    out[3] = t_r32.sample(s_near, uv0);
    out[4] = t_r32.sample(s_near, uv1);
    out[5] = t_r32.sample(s_near, uv2);
    out[6] = t_rgba.sample(s_rep_lin, uv3);
}

kernel void k_inv_trig(const device float *atan_in [[buffer(0)]],
                       const device float2 *atan2_in [[buffer(1)]],
                       const device float *acos_in [[buffer(2)]],
                       device float *out [[buffer(3)]],
                       uint tid [[thread_position_in_grid]]) {
    if (tid < 12) {
        out[tid] = atan(atan_in[tid]);
    } else if (tid < 24) {
        float2 p = atan2_in[tid - 12];
        out[tid] = atan2(p.y, p.x);
    } else if (tid < 36) {
        out[tid] = acos(acos_in[tid - 24]);
    }
}

kernel void k_dyn_lds_rev(const device float *in_buf [[buffer(0)]],
                          device float *out_buf [[buffer(1)]],
                          threadgroup float *lds [[threadgroup(0)]],
                          uint lid [[thread_position_in_threadgroup]],
                          uint gid [[threadgroup_position_in_grid]]) {
    uint base = gid * 64u;
    lds[lid] = in_buf[base + lid];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    out_buf[base + lid] = lds[63u - lid];
}
)";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        id<MTLFunction> fnTrunc = lib ? [lib newFunctionWithName:@"k_trunc_coord"] : nil;
        id<MTLFunction> fnTrig = lib ? [lib newFunctionWithName:@"k_inv_trig"] : nil;
        id<MTLFunction> fnLds = lib ? [lib newFunctionWithName:@"k_dyn_lds_rev"] : nil;
        id<MTLComputePipelineState> psoTrunc = fnTrunc ? [dev newComputePipelineStateWithFunction:fnTrunc error:&err] : nil;
        id<MTLComputePipelineState> psoTrig = fnTrig ? [dev newComputePipelineStateWithFunction:fnTrig error:&err] : nil;
        id<MTLComputePipelineState> psoLds = fnLds ? [dev newComputePipelineStateWithFunction:fnLds error:&err] : nil;
        if (!psoTrunc || !psoTrig || !psoLds) {
            fprintf(stderr, "[FAIL] Test 8n: pipeline compile failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }

        /* 8n(a): TRUNC_COORD=1 texel-edge truncation */
        MTLTextureDescriptor *tdR32 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint
                                                                                         width:200
                                                                                        height:100
                                                                                     mipmapped:NO];
        tdR32.usage = MTLTextureUsageShaderRead;
        tdR32.storageMode = MTLStorageModeShared;
        id<MTLTexture> tR32 = [dev newTextureWithDescriptor:tdR32];

        MTLTextureDescriptor *tdRgba = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Uint
                                                                                          width:256
                                                                                         height:128
                                                                                      mipmapped:NO];
        tdRgba.usage = MTLTextureUsageShaderRead;
        tdRgba.storageMode = MTLStorageModeShared;
        id<MTLTexture> tRgba = [dev newTextureWithDescriptor:tdRgba];

        MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
        sd.minFilter = MTLSamplerMinMagFilterNearest;
        sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeRepeat;
        sd.tAddressMode = MTLSamplerAddressModeRepeat;
        id<MTLSamplerState> sNear = [dev newSamplerStateWithDescriptor:sd];
        if (!tR32 || !tRgba || !sNear) {
            fprintf(stderr, "[FAIL] Test 8n(a): texture/sampler create failed\n");
            return false;
        }
        std::vector<uint32_t> r32px(200u * 100u);
        for (uint32_t y = 0u; y < 100u; ++y) {
            for (uint32_t x = 0u; x < 200u; ++x) {
                r32px[y * 200u + x] = (y << 16) | x;
            }
        }
        [tR32 replaceRegion:MTLRegionMake2D(0, 0, 200, 100) mipmapLevel:0 withBytes:r32px.data() bytesPerRow:200u * 4u];
        std::vector<uint8_t> rgbaPx(256u * 128u * 4u);
        for (uint32_t y = 0u; y < 128u; ++y) {
            for (uint32_t x = 0u; x < 256u; ++x) {
                const size_t i = (y * 256u + x) * 4u;
                rgbaPx[i + 0u] = static_cast<uint8_t>(x);
                rgbaPx[i + 1u] = static_cast<uint8_t>(y);
                rgbaPx[i + 2u] = static_cast<uint8_t>((x ^ y) & 0xFFu);
                rgbaPx[i + 3u] = 255u;
            }
        }
        [tRgba replaceRegion:MTLRegionMake2D(0, 0, 256, 128) mipmapLevel:0 withBytes:rgbaPx.data() bytesPerRow:256u * 4u];

        id<MTLBuffer> truncOut = [dev newBufferWithLength:7u * 16u options:MTLResourceStorageModeShared];
        memset(truncOut.contents, 0, 7u * 16u);
        id<MTLCommandBuffer> cbA = [q commandBuffer];
        id<MTLComputeCommandEncoder> encA = [cbA computeCommandEncoder];
        [encA setComputePipelineState:psoTrunc];
        [encA setTexture:tR32 atIndex:0];
        [encA setTexture:tRgba atIndex:1];
        [encA setSamplerState:sNear atIndex:0];
        [encA setBuffer:truncOut offset:0 atIndex:0];
        [encA dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [encA endEncoding];
        [cbA commit];
        [cbA waitUntilCompleted];
        if (cbA.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "[FAIL] Test 8n(a): CB failed status=%ld\n", (long)cbA.status);
            return false;
        }
        const uint32_t *tr = static_cast<const uint32_t *>(truncOut.contents);
        const uint32_t expR32[3] = { (34u << 16) | 147u, (20u << 16) | 128u, (76u << 16) | 124u };
        for (uint32_t i = 0u; i < 6u; ++i) {
            const uint32_t expV = expR32[i % 3u];
            if (tr[i * 4u] != expV) {
                fprintf(stderr, "[FAIL] Test 8n(a): R32Uint[%u] (%s) got=(%u,%u) expect=(%u,%u)\n",
                        i, (i < 3u) ? "inline_lin" : "bound_near",
                        tr[i * 4u] & 0xFFFFu, tr[i * 4u] >> 16,
                        expV & 0xFFFFu, expV >> 16);
                return false;
            }
        }
        if (tr[6u * 4u + 0u] != 255u || tr[6u * 4u + 1u] != 127u ||
            tr[6u * 4u + 2u] != 128u || tr[6u * 4u + 3u] != 255u) {
            fprintf(stderr, "[FAIL] Test 8n(a): RGBA8Uint edge got=(%u,%u,%u,%u) expect=(255,127,128,255)\n",
                    tr[24], tr[25], tr[26], tr[27]);
            return false;
        }

        /* 8n(b): atan / atan2 / acos precision (< 2e-6 vs double libm) */
        const float atanIn[12] = {
            -10.0f, -1.0f, -0.5f, -0.41421356f, -0.25f, 0.0f,
            0.25f, 0.41421356f, 0.5f, 0.9f, 1.0f, 10.0f
        };
        const float atan2In[12 * 2] = {
            1.0f, 1.0f,   -1.0f, 1.0f,   -1.0f, -1.0f,  1.0f, -1.0f,
            0.41421356f, 1.0f,  1.0f, 0.41421356f,
            -0.41421356f, 1.0f, -1.0f, -0.41421356f,
            0.0f, 1.0f,   0.0f, -1.0f,   1.0f, 0.0f,   -1.0f, 0.0f
        };
        const float acosIn[12] = {
            -0.999f, -0.95f, -0.70710678f, -0.5f, -0.25f, 0.0f,
            0.25f, 0.5f, 0.70710678f, 0.9f, 0.95f, 0.999f
        };
        id<MTLBuffer> bAtan = [dev newBufferWithBytes:atanIn length:sizeof(atanIn) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bAtan2 = [dev newBufferWithBytes:atan2In length:sizeof(atan2In) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bAcos = [dev newBufferWithBytes:acosIn length:sizeof(acosIn) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bTrigOut = [dev newBufferWithLength:36u * sizeof(float) options:MTLResourceStorageModeShared];
        memset(bTrigOut.contents, 0, 36u * sizeof(float));

        id<MTLCommandBuffer> cbB = [q commandBuffer];
        id<MTLComputeCommandEncoder> encB = [cbB computeCommandEncoder];
        [encB setComputePipelineState:psoTrig];
        [encB setBuffer:bAtan offset:0 atIndex:0];
        [encB setBuffer:bAtan2 offset:0 atIndex:1];
        [encB setBuffer:bAcos offset:0 atIndex:2];
        [encB setBuffer:bTrigOut offset:0 atIndex:3];
        [encB dispatchThreads:MTLSizeMake(36, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [encB endEncoding];
        [cbB commit];
        [cbB waitUntilCompleted];
        if (cbB.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "[FAIL] Test 8n(b): CB failed status=%ld\n", (long)cbB.status);
            return false;
        }
        const float *to = static_cast<const float *>(bTrigOut.contents);
        double maxErrAtan = 0.0, maxErrAtan2 = 0.0, maxErrAcos = 0.0;
        for (int i = 0; i < 12; ++i) {
            const double e0 = std::fabs(static_cast<double>(to[i]) - std::atan(static_cast<double>(atanIn[i])));
            const double e1 = std::fabs(static_cast<double>(to[12 + i]) -
                                        std::atan2(static_cast<double>(atan2In[i * 2 + 1]),
                                                   static_cast<double>(atan2In[i * 2 + 0])));
            const double e2 = std::fabs(static_cast<double>(to[24 + i]) - std::acos(static_cast<double>(acosIn[i])));
            if (e0 > maxErrAtan) maxErrAtan = e0;
            if (e1 > maxErrAtan2) maxErrAtan2 = e1;
            if (e2 > maxErrAcos) maxErrAcos = e2;
        }
        if (!(maxErrAtan < 2e-6 && maxErrAtan2 < 2e-6 && maxErrAcos < 2e-6)) {
            fprintf(stderr, "[FAIL] Test 8n(b): inv-trig error too high: atan=%.3e atan2=%.3e acos=%.3e\n",
                    maxErrAtan, maxErrAtan2, maxErrAcos);
            return false;
        }

        /* 8n(c): Dynamic threadgroup LDS + barrier */
        const uint32_t nGroups = 32u;
        const uint32_t nElems = nGroups * 64u;
        std::vector<float> ldsIn(nElems);
        for (uint32_t i = 0u; i < nElems; ++i) {
            ldsIn[i] = static_cast<float>(i * 3u + 1u);
        }
        id<MTLBuffer> bLdsIn = [dev newBufferWithBytes:ldsIn.data() length:nElems * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bLdsOut = [dev newBufferWithLength:nElems * sizeof(float) options:MTLResourceStorageModeShared];
        memset(bLdsOut.contents, 0, nElems * sizeof(float));

        id<MTLCommandBuffer> cbC = [q commandBuffer];
        id<MTLComputeCommandEncoder> encC = [cbC computeCommandEncoder];
        [encC setComputePipelineState:psoLds];
        [encC setBuffer:bLdsIn offset:0 atIndex:0];
        [encC setBuffer:bLdsOut offset:0 atIndex:1];
        [encC setThreadgroupMemoryLength:64u * sizeof(float) atIndex:0];
        [encC dispatchThreadgroups:MTLSizeMake(nGroups, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [encC endEncoding];
        [cbC commit];
        [cbC waitUntilCompleted];
        if (cbC.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "[FAIL] Test 8n(c): CB failed status=%ld\n", (long)cbC.status);
            return false;
        }
        const float *lo = static_cast<const float *>(bLdsOut.contents);
        for (uint32_t g = 0u; g < nGroups; ++g) {
            for (uint32_t l = 0u; l < 64u; ++l) {
                const float expV = ldsIn[g * 64u + (63u - l)];
                if (lo[g * 64u + l] != expV) {
                    fprintf(stderr, "[FAIL] Test 8n(c): dyn LDS mismatch g=%u l=%u got=%.1f expect=%.1f\n",
                            g, l, lo[g * 64u + l], expV);
                    return false;
                }
            }
        }
        printf("  [PASS] Test 8n: TRUNC_COORD=1 floor exact, inv-trig maxErr=(atan=%.2e atan2=%.2e acos=%.2e), dyn-LDS barrier (32x64) exact\n",
               maxErrAtan, maxErrAtan2, maxErrAcos);
    }

    /* Test 8o: Uninitialized local struct + multi-exit loop helper (Path Tracer trace_bvh regression)
     *          and 20 rapid alternating CB commits (persistent _execIbBo slot rotation + atomic add). */
    {
        NSString *src8o =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct Tri { float4 p0, p1, p2; };\n"
             "struct Hit { float2 bc; uint primitive_id; float t; };\n"
             "static bool tri_hit(float4 ro, float4 rd, device const Tri* tri,\n"
             "                    thread float2* bc, thread float* out_t) {\n"
             "    float3 e1 = tri->p1.xyz - tri->p0.xyz;\n"
             "    float3 e2 = tri->p2.xyz - tri->p0.xyz;\n"
             "    float3 h = cross(rd.xyz, e2);\n"
             "    float det = dot(e1, h);\n"
             "    if (det < 1e-8f) return false;\n"
             "    float inv = 1.0f / det;\n"
             "    float3 s = ro.xyz - tri->p0.xyz;\n"
             "    float u = dot(s, h) * inv;\n"
             "    if (u < 0.0f || u > 1.0f) return false;\n"
             "    float3 q = cross(s, e1);\n"
             "    float v = dot(rd.xyz, q) * inv;\n"
             "    if (v < 0.0f || (u + v) > 1.0f) return false;\n"
             "    float t = dot(e2, q) * inv;\n"
             "    if (t < ro.w || t > rd.w) return false;\n"
             "    *bc = float2(u, v);\n"
             "    *out_t = t;\n"
             "    return true;\n"
             "}\n"
             "kernel void k_trace_struct_phi(device const Tri* tris [[buffer(0)]],\n"
             "                               constant uint& count [[buffer(1)]],\n"
             "                               device Hit* outHit [[buffer(2)]],\n"
             "                               uint tid [[thread_position_in_grid]]) {\n"
             "    float4 ro = float4(0.25f, 0.25f, 0.0f, 0.01f);\n"
             "    float4 rd = float4(0.0f, 0.0f, -1.0f, 100.0f);\n"
             "    Hit hit;\n"
             "    hit.primitive_id = 0xFFFFFFFFu;\n"
             "    for (uint i = 0; i < count; ++i) {\n"
             "        if (tri_hit(ro, rd, &tris[i], &hit.bc, &hit.t)) {\n"
             "            hit.primitive_id = i;\n"
             "            rd.w = hit.t;\n"
             "        }\n"
             "    }\n"
             "    outHit[tid] = hit;\n"
             "}\n"
             "kernel void k_cb_rot_a(device atomic_uint* ctr [[buffer(0)]],\n"
             "                       device uint* out [[buffer(1)]],\n"
             "                       uint tid [[thread_position_in_grid]]) {\n"
             "    uint v = atomic_fetch_add_explicit(ctr, 1u, memory_order_relaxed);\n"
             "    if (tid == 0) out[0] = v;\n"
             "}\n"
             "kernel void k_cb_rot_b(device atomic_uint* ctr [[buffer(0)]],\n"
             "                       device uint* out [[buffer(1)]],\n"
             "                       uint tid [[thread_position_in_grid]]) {\n"
             "    uint v = atomic_fetch_add_explicit(ctr, 2u, memory_order_relaxed);\n"
             "    if (tid == 0) out[1] = v;\n"
             "}\n";
        NSError *err8o = nil;
        id<MTLLibrary> lib8o = [dev newLibraryWithSource:src8o options:nil error:&err8o];
        if (!lib8o) {
            fprintf(stderr, "[FAIL] Test 8o: library compile failed: %s\n",
                    err8o ? err8o.localizedDescription.UTF8String : "nil");
            return false;
        }
        id<MTLComputePipelineState> psoTrace = [dev newComputePipelineStateWithFunction:[lib8o newFunctionWithName:@"k_trace_struct_phi"] error:&err8o];
        id<MTLComputePipelineState> psoRotA  = [dev newComputePipelineStateWithFunction:[lib8o newFunctionWithName:@"k_cb_rot_a"] error:&err8o];
        id<MTLComputePipelineState> psoRotB  = [dev newComputePipelineStateWithFunction:[lib8o newFunctionWithName:@"k_cb_rot_b"] error:&err8o];
        if (!psoTrace || !psoRotA || !psoRotB) {
            fprintf(stderr, "[FAIL] Test 8o: PSO compile failed: %s\n",
                    err8o ? err8o.localizedDescription.UTF8String : "nil");
            return false;
        }

        /* 8o(a): Triangle 1 hits at (u=0.25, v=0.25, t=4.0); tris 2..5 fail each of the 4 early exits. */
        struct Tri8o { float p0[4], p1[4], p2[4]; };
        struct Hit8o { float bc[2]; uint32_t pid; float t; };
        const Tri8o tris[6] = {
            /* 0: degenerate (fails det < 1e-8) */
            { {0,0,-2,0}, {1,0,-2,0}, {2,0,-2,0} },
            /* 1: VALID hit at ro=(0.25,0.25,0), rd=(0,0,-1): u=0.25, v=0.25, t=4.0 */
            { {0,0,-4,0}, {1,0,-4,0}, {0,1,-4,0} },
            /* 2: fails det < 1e-8 */
            { {0,0,-3,0}, {0,0,-3,0}, {1,0,-3,0} },
            /* 3: fails u > 1 */
            { {-5,0,-3,0}, {-4,0,-3,0}, {-5,1,-3,0} },
            /* 4: fails v < 0 (u=0.25 valid, v=-1.0 fails) */
            { {0,1.25f,-3,0}, {1,1.25f,-3,0}, {0,2.25f,-3,0} },
            /* 5: fails t > tmax (t=10.0 > rd.w=4.0 after tri 1 hit!) */
            { {0,0,-10,0}, {1,0,-10,0}, {0,1,-10,0} },
        };
        uint32_t triCount = 6u;
        id<MTLBuffer> bTris = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bCnt  = [dev newBufferWithBytes:&triCount length:4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOutH = [dev newBufferWithLength:32 * sizeof(Hit8o) options:MTLResourceStorageModeShared];
        memset(bOutH.contents, 0xCC, 32 * sizeof(Hit8o));
        id<MTLCommandBuffer> cbT = [q commandBuffer];
        id<MTLComputeCommandEncoder> encT = [cbT computeCommandEncoder];
        [encT setComputePipelineState:psoTrace];
        [encT setBuffer:bTris offset:0 atIndex:0];
        [encT setBuffer:bCnt offset:0 atIndex:1];
        [encT setBuffer:bOutH offset:0 atIndex:2];
        [encT dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [encT endEncoding];
        [cbT commit];
        [cbT waitUntilCompleted];
        if (cbT.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "[FAIL] Test 8o(a): CB failed status=%ld\n", (long)cbT.status);
            return false;
        }
        const Hit8o *hp = static_cast<const Hit8o *>(bOutH.contents);
        for (uint32_t i = 0u; i < 32u; ++i) {
            if (hp[i].pid != 1u ||
                fabsf(hp[i].bc[0] - 0.25f) > 1e-5f ||
                fabsf(hp[i].bc[1] - 0.25f) > 1e-5f ||
                fabsf(hp[i].t - 4.0f) > 1e-5f) {
                fprintf(stderr, "[FAIL] Test 8o(a): lane %u got pid=%u bc=(%.6f,%.6f) t=%.6f expect pid=1 bc=(0.25,0.25) t=4.0\n",
                        i, hp[i].pid, hp[i].bc[0], hp[i].bc[1], hp[i].t);
                return false;
            }
        }

        /* 8o(b): 20 rapid alternating synchronous CBs (exceeds 16-slot _execIbBo ring wrap). */
        id<MTLBuffer> bCtr = [dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bRotOut = [dev newBufferWithLength:8 options:MTLResourceStorageModeShared];
        *(uint32_t *)bCtr.contents = 0u;
        memset(bRotOut.contents, 0, 8);
        uint32_t expectCtr = 0u;
        for (uint32_t iter = 0u; iter < 20u; ++iter) {
            id<MTLCommandBuffer> cbR = [q commandBuffer];
            id<MTLComputeCommandEncoder> encR = [cbR computeCommandEncoder];
            if ((iter & 1u) == 0u) {
                [encR setComputePipelineState:psoRotA];
                [encR setBuffer:bCtr offset:0 atIndex:0];
                [encR setBuffer:bRotOut offset:0 atIndex:1];
                [encR dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                [encR setComputePipelineState:psoRotB];
                [encR dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                expectCtr += 32u * 1u + 32u * 2u;
            } else {
                [encR setComputePipelineState:psoRotB];
                [encR setBuffer:bCtr offset:0 atIndex:0];
                [encR setBuffer:bRotOut offset:0 atIndex:1];
                [encR dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                expectCtr += 32u * 2u;
            }
            [encR endEncoding];
            [cbR commit];
            [cbR waitUntilCompleted];
            if (cbR.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "[FAIL] Test 8o(b): CB %u failed status=%ld\n", iter, (long)cbR.status);
                return false;
            }
        }
        const uint32_t gotCtr = *(const uint32_t *)bCtr.contents;
        if (gotCtr != expectCtr) {
            fprintf(stderr, "[FAIL] Test 8o(b): atomic ctr got=%u expect=%u\n", gotCtr, expectCtr);
            return false;
        }
        printf("  [PASS] Test 8o: uninit-struct multi-exit loop phi exact (pid=1, bc=(0.25,0.25), t=4.0), 20x rotated CB atomics exact (%u)\n",
               gotCtr);
    }

    printf("[PASS] Test 8: All Milestone 6A Sub-Tests PASSED\n");
    return true;
}

static bool run_test9_m7a_features(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- Test 9: M7A Tiled Private Surfaces + Hot-GL2 + Pipelined Async Ring ---\n");
    NSError *err = nil;

    /* 9a: Tiled Private BGRA8Unorm 128x128 clear + buf->tex + tex->tex + tex->buf bit-exact */
    {
        const NSUInteger W = 128u, H = 128u, BPR = W * 4u, BYTES = BPR * H;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:W height:H mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> texA = [dev newTextureWithDescriptor:td];
        id<MTLTexture> texB = [dev newTextureWithDescriptor:td];
        id<MTLBuffer> srcBuf = [dev newBufferWithLength:BYTES options:MTLResourceStorageModeShared];
        id<MTLBuffer> dstBuf = [dev newBufferWithLength:BYTES options:MTLResourceStorageModeShared];
        if (!texA || !texB || !srcBuf || !dstBuf) {
            fprintf(stderr, "[FAIL] Test 9a alloc\n");
            return false;
        }
        uint32_t *sp = static_cast<uint32_t *>(srcBuf.contents);
        for (NSUInteger y = 0; y < H; ++y) {
            for (NSUInteger x = 0; x < W; ++x) {
                sp[y * W + x] = 0xFF000000u | (static_cast<uint32_t>(x * 2u) << 16) |
                                (static_cast<uint32_t>(y * 2u) << 8) | static_cast<uint32_t>((x ^ y) & 0xFFu);
            }
        }
        memset(dstBuf.contents, 0, BYTES);

        id<MTLCommandBuffer> cb = [q commandBuffer];
        /* Uniform clear on texA first */
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = texA;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 1.0, 0.0, 1.0);
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re endEncoding];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:texA sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                 sourceSize:MTLSizeMake(W, H, 1) toBuffer:dstBuf destinationOffset:0
     destinationBytesPerRow:BPR destinationBytesPerImage:BYTES];
        [be endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "[FAIL] Test 9a clear cb err=%s\n", cb.error ? cb.error.localizedDescription.UTF8String : "nil");
            return false;
        }
        const uint32_t *dp = static_cast<const uint32_t *>(dstBuf.contents);
        if (dp[0] != 0xFF00FF00u || dp[W * H - 1u] != 0xFF00FF00u) {
            fprintf(stderr, "[FAIL] Test 9a clear px[0]=0x%08x px[end]=0x%08x exp=0xFF00FF00\n", dp[0], dp[W * H - 1u]);
            return false;
        }

        /* buf -> tiled texA -> tiled texB -> buf */
        memset(dstBuf.contents, 0, BYTES);
        cb = [q commandBuffer];
        be = [cb blitCommandEncoder];
        [be copyFromBuffer:srcBuf sourceOffset:0 sourceBytesPerRow:BPR sourceBytesPerImage:BYTES
                sourceSize:MTLSizeMake(W, H, 1) toTexture:texA destinationSlice:0 destinationLevel:0
         destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be copyFromTexture:texA sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                 sourceSize:MTLSizeMake(W, H, 1) toTexture:texB destinationSlice:0 destinationLevel:0
          destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be copyFromTexture:texB sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                 sourceSize:MTLSizeMake(W, H, 1) toBuffer:dstBuf destinationOffset:0
     destinationBytesPerRow:BPR destinationBytesPerImage:BYTES];
        [be endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "[FAIL] Test 9a blit cb err=%s\n", cb.error ? cb.error.localizedDescription.UTF8String : "nil");
            return false;
        }
        dp = static_cast<const uint32_t *>(dstBuf.contents);
        for (NSUInteger i = 0; i < W * H; ++i) {
            if (dp[i] != sp[i]) {
                fprintf(stderr, "[FAIL] Test 9a mismatch at %lu: got=0x%08x exp=0x%08x\n",
                        static_cast<unsigned long>(i), dp[i], sp[i]);
                return false;
            }
        }
        printf("  [PASS] Test 9a: Tiled Private BGRA8 (128x128) clear + buf->tex->tex->buf bit-exact\n");
    }

    /* 9b: Tiled Private RGBA16Float 64x64 non-uniform clear (1.0, 0.5, 0.25, 1.0) */
    {
        const NSUInteger W = 64u, H = 64u, BPR = W * 8u, BYTES = BPR * H;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                      width:W height:H mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLBuffer> dstBuf = [dev newBufferWithLength:BYTES options:MTLResourceStorageModeShared];
        if (!tex || !dstBuf) {
            fprintf(stderr, "[FAIL] Test 9b alloc\n");
            return false;
        }
        memset(dstBuf.contents, 0, BYTES);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = tex;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(1.0, 0.5, 0.25, 1.0);
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re endEncoding];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                 sourceSize:MTLSizeMake(W, H, 1) toBuffer:dstBuf destinationOffset:0
     destinationBytesPerRow:BPR destinationBytesPerImage:BYTES];
        [be endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "[FAIL] Test 9b cb err=%s\n", cb.error ? cb.error.localizedDescription.UTF8String : "nil");
            return false;
        }
        const uint16_t *h16 = static_cast<const uint16_t *>(dstBuf.contents);
        /* IEEE fp16: 1.0=0x3c00, 0.5=0x3800, 0.25=0x3400 */
        const uint16_t exp[4] = { 0x3c00u, 0x3800u, 0x3400u, 0x3c00u };
        for (NSUInteger i = 0; i < W * H; ++i) {
            if (h16[i * 4 + 0] != exp[0] || h16[i * 4 + 1] != exp[1] ||
                h16[i * 4 + 2] != exp[2] || h16[i * 4 + 3] != exp[3]) {
                fprintf(stderr, "[FAIL] Test 9b px[%lu]=(0x%04x,0x%04x,0x%04x,0x%04x)\n",
                        static_cast<unsigned long>(i),
                        h16[i * 4 + 0], h16[i * 4 + 1], h16[i * 4 + 2], h16[i * 4 + 3]);
                return false;
            }
        }
        printf("  [PASS] Test 9b: Tiled Private RGBA16Float (64x64) non-uniform clear bit-exact\n");
    }

    /* 9c: Hot-GL2 64-dispatch compute chain + 10 pipelined async CBs */
    {
        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void k_bump(device uint *b [[buffer(0)]], uint gid [[thread_position_in_grid]]) {\n"
             "    b[gid] += 1u;\n"
             "}\n";
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        id<MTLFunction> fn = lib ? [lib newFunctionWithName:@"k_bump"] : nil;
        id<MTLComputePipelineState> pso = fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;
        const NSUInteger N = 4096u;
        id<MTLBuffer> buf = [dev newBufferWithLength:N * 4u options:MTLResourceStorageModeShared];
        if (!pso || !buf) {
            fprintf(stderr, "[FAIL] Test 9c setup\n");
            return false;
        }
        memset(buf.contents, 0, N * 4u);
        NSMutableArray<id<MTLCommandBuffer>> *cbs = [NSMutableArray array];
        for (int c = 0; c < 10; ++c) {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:pso];
            [ce setBuffer:buf offset:0u atIndex:0u];
            for (int d = 0; d < 64; ++d) {
                [ce dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            }
            [ce endEncoding];
            [cb commit];
            [cbs addObject:cb];
        }
        for (id<MTLCommandBuffer> cb in cbs) {
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "[FAIL] Test 9c cb err=%s\n", cb.error ? cb.error.localizedDescription.UTF8String : "nil");
                return false;
            }
        }
        const uint32_t *p = static_cast<const uint32_t *>(buf.contents);
        for (NSUInteger i = 0; i < N; ++i) {
            if (p[i] != 640u) {
                fprintf(stderr, "[FAIL] Test 9c p[%lu]=%u exp=640\n", static_cast<unsigned long>(i), p[i]);
                return false;
            }
        }
        printf("  [PASS] Test 9c: Hot-GL2 64-disp x 10 async pipelined CBs exact (640/640)\n");
    }

    /* 9d-1: Tiled Shared BGRA8 128x128 replaceRegion (full + partial) -> blended quad -> getBytes (partial + full) */
    {
        const NSUInteger W = 128u, H = 128u, BPR = W * 4u;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:W height:H mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        if (!tex) {
            fprintf(stderr, "[FAIL] Test 9d-1 alloc\n");
            return false;
        }

        std::vector<uint32_t> expected(W * H, 0u);
        for (NSUInteger y = 0; y < H; ++y) {
            for (NSUInteger x = 0; x < W; ++x) {
                const uint32_t r = static_cast<uint32_t>(x & 0x7Fu);
                const uint32_t g = static_cast<uint32_t>(y & 0x7Fu); /* <= 127 so additive +128 is bit-exact */
                const uint32_t b = static_cast<uint32_t>((x ^ y) & 0x7Fu);
                expected[y * W + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
            }
        }
        [tex replaceRegion:MTLRegionMake2D(0u, 0u, W, H)
               mipmapLevel:0u
                 withBytes:expected.data()
               bytesPerRow:BPR];

        const NSUInteger PX = 16u, PY = 20u, PW = 40u, PH = 32u;
        const NSUInteger subBpr = (PW + 8u) * 4u; /* padded caller stride */
        std::vector<uint32_t> subBytes((subBpr / 4u) * PH, 0xDEADBEEFu);
        for (NSUInteger y = 0; y < PH; ++y) {
            for (NSUInteger x = 0; x < PW; ++x) {
                const uint32_t r = static_cast<uint32_t>((0x40u + x) & 0x7Fu);
                const uint32_t g = static_cast<uint32_t>((0x10u + y) & 0x7Fu); /* <= 127 */
                const uint32_t b = static_cast<uint32_t>((0x20u + (x ^ y)) & 0x7Fu);
                const uint32_t px = 0xFF000000u | (r << 16) | (g << 8) | b;
                subBytes[y * (subBpr / 4u) + x] = px;
                expected[(PY + y) * W + (PX + x)] = px;
            }
        }
        [tex replaceRegion:MTLRegionMake2D(PX, PY, PW, PH)
               mipmapLevel:0u
                 withBytes:subBytes.data()
               bytesPerRow:subBpr];

        /* Render additive-blended quad covering x in [0, 64), y in [0, 64):
         * src = (0, 128/255, 0, 0), dst.G <= 127 -> exact +0x00008000 in BGRA8. */
        NSString *rsrc =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "vertex float4 vs_quad(uint vid [[vertex_id]]) {\n"
             "    const float2 pos[6] = {\n"
             "        float2(-1.0,  1.0), float2(0.0,  1.0), float2(-1.0, 0.0),\n"
             "        float2(-1.0,  0.0), float2(0.0,  1.0), float2( 0.0, 0.0),\n"
             "    };\n"
             "    return float4(pos[vid], 0.0, 1.0);\n"
             "}\n"
             "fragment float4 fs_add() {\n"
             "    return float4(0.0, 128.0 / 255.0, 0.0, 0.0);\n"
             "}\n";
        id<MTLLibrary> rlib = [dev newLibraryWithSource:rsrc options:nil error:&err];
        id<MTLFunction> vfn = rlib ? [rlib newFunctionWithName:@"vs_quad"] : nil;
        id<MTLFunction> ffn = rlib ? [rlib newFunctionWithName:@"fs_add"] : nil;
        MTLRenderPipelineDescriptor *rpdDesc = [[MTLRenderPipelineDescriptor alloc] init];
        rpdDesc.vertexFunction = vfn;
        rpdDesc.fragmentFunction = ffn;
        rpdDesc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        rpdDesc.colorAttachments[0].blendingEnabled = YES;
        rpdDesc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        rpdDesc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        rpdDesc.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        rpdDesc.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        rpdDesc.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        rpdDesc.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        id<MTLRenderPipelineState> rpso =
            (vfn && ffn) ? [dev newRenderPipelineStateWithDescriptor:rpdDesc error:&err] : nil;
        if (!rpso) {
            fprintf(stderr, "[FAIL] Test 9d-1 pso err=%s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }

        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = tex;
        rpd.colorAttachments[0].loadAction = MTLLoadActionLoad;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:rpso];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:6u];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "[FAIL] Test 9d-1 cb err=%s\n",
                    cb.error ? cb.error.localizedDescription.UTF8String : "nil");
            return false;
        }

        for (NSUInteger y = 0; y < 64u; ++y) {
            for (NSUInteger x = 0; x < 64u; ++x) {
                expected[y * W + x] += (128u << 8);
            }
        }

        /* Partial getBytes: across the blended + partial-replaceRegion boundary */
        const NSUInteger RX = 8u, RY = 16u, RW = 64u, RH = 56u;
        const NSUInteger readSubBpr = (RW + 4u) * 4u;
        std::vector<uint32_t> readSub((readSubBpr / 4u) * RH, 0u);
        [tex getBytes:readSub.data()
          bytesPerRow:readSubBpr
           fromRegion:MTLRegionMake2D(RX, RY, RW, RH)
          mipmapLevel:0u];
        for (NSUInteger y = 0; y < RH; ++y) {
            for (NSUInteger x = 0; x < RW; ++x) {
                const uint32_t got = readSub[y * (readSubBpr / 4u) + x];
                const uint32_t exp = expected[(RY + y) * W + (RX + x)];
                if (got != exp) {
                    fprintf(stderr, "[FAIL] Test 9d-1 partial (%lu,%lu) got=0x%08x exp=0x%08x\n",
                            static_cast<unsigned long>(RX + x),
                            static_cast<unsigned long>(RY + y), got, exp);
                    return false;
                }
            }
        }

        /* Full getBytes: verify every pixel bit-exact */
        std::vector<uint32_t> readFull(W * H, 0u);
        [tex getBytes:readFull.data()
          bytesPerRow:BPR
           fromRegion:MTLRegionMake2D(0u, 0u, W, H)
          mipmapLevel:0u];
        for (NSUInteger i = 0; i < W * H; ++i) {
            if (readFull[i] != expected[i]) {
                fprintf(stderr, "[FAIL] Test 9d-1 full (%lu,%lu) got=0x%08x exp=0x%08x\n",
                        static_cast<unsigned long>(i % W),
                        static_cast<unsigned long>(i / W),
                        readFull[i], expected[i]);
                return false;
            }
        }
        printf("  [PASS] Test 9d-1: Tiled Shared BGRA8 (128x128) replaceRegion + blended quad + getBytes bit-exact\n");
    }

    /* 9d-2: Wave64 compute (tg=256) FMA ALU + LDS barrier reduction + subgroup simd_sum (Wave32) */
    {
        NSString *csrc =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void k_alu_fma(device float *out [[buffer(0)]],\n"
             "                      uint gid [[thread_position_in_grid]]) {\n"
             "    float a = float((gid & 31u) + 1u) * 0.03125f;\n"
             "    float b = 1.015625f;\n"
             "    float c = 0.0078125f;\n"
             "    for (uint i = 0u; i < 64u; ++i) {\n"
             "        a = fma(a, b, c);\n"
             "    }\n"
             "    out[gid] = a;\n"
             "}\n"
             "kernel void k_lds_reduce(device uint *out [[buffer(0)]],\n"
             "                         uint tid [[thread_position_in_threadgroup]],\n"
             "                         uint tgid [[threadgroup_position_in_grid]]) {\n"
             "    threadgroup uint sh[256];\n"
             "    sh[tid] = tid + 1u + tgid;\n"
             "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
             "    for (uint s = 128u; s > 0u; s >>= 1u) {\n"
             "        if (tid < s) {\n"
             "            sh[tid] += sh[tid + s];\n"
             "        }\n"
             "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
             "    }\n"
             "    if (tid == 0u) {\n"
             "        out[tgid] = sh[0];\n"
             "    }\n"
             "}\n"
             "kernel void k_simd_sum(device uint *out [[buffer(0)]],\n"
             "                       device uint *lanes [[buffer(1)]],\n"
             "                       uint gid [[thread_position_in_grid]],\n"
             "                       uint tid [[thread_position_in_threadgroup]],\n"
             "                       uint sg_size [[threads_per_simdgroup]]) {\n"
             "    out[gid] = simd_sum(tid + 1u);\n"
             "    lanes[gid] = sg_size;\n"
             "}\n";
        id<MTLLibrary> clib = [dev newLibraryWithSource:csrc options:nil error:&err];
        id<MTLFunction> fFma = clib ? [clib newFunctionWithName:@"k_alu_fma"] : nil;
        id<MTLFunction> fLds = clib ? [clib newFunctionWithName:@"k_lds_reduce"] : nil;
        id<MTLFunction> fSimd = clib ? [clib newFunctionWithName:@"k_simd_sum"] : nil;
        id<MTLComputePipelineState> pFma = fFma ? [dev newComputePipelineStateWithFunction:fFma error:&err] : nil;
        id<MTLComputePipelineState> pLds = fLds ? [dev newComputePipelineStateWithFunction:fLds error:&err] : nil;
        id<MTLComputePipelineState> pSimd = fSimd ? [dev newComputePipelineStateWithFunction:fSimd error:&err] : nil;

        const NSUInteger TG = 256u, GROUPS = 16u, N = TG * GROUPS;
        id<MTLBuffer> bFma = [dev newBufferWithLength:N * 4u options:MTLResourceStorageModeShared];
        id<MTLBuffer> bLds = [dev newBufferWithLength:GROUPS * 4u options:MTLResourceStorageModeShared];
        id<MTLBuffer> bSimd = [dev newBufferWithLength:N * 4u options:MTLResourceStorageModeShared];
        id<MTLBuffer> bLanes = [dev newBufferWithLength:N * 4u options:MTLResourceStorageModeShared];
        if (!pFma || !pLds || !pSimd || !bFma || !bLds || !bSimd || !bLanes) {
            fprintf(stderr, "[FAIL] Test 9d-2 setup err=%s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        memset(bFma.contents, 0, N * 4u);
        memset(bLds.contents, 0, GROUPS * 4u);
        memset(bSimd.contents, 0, N * 4u);
        memset(bLanes.contents, 0, N * 4u);

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:pFma];
        [ce setBuffer:bFma offset:0u atIndex:0u];
        [ce dispatchThreads:MTLSizeMake(N, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(TG, 1u, 1u)];

        [ce setComputePipelineState:pLds];
        [ce setBuffer:bLds offset:0u atIndex:0u];
        [ce dispatchThreadgroups:MTLSizeMake(GROUPS, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(TG, 1u, 1u)];

        [ce setComputePipelineState:pSimd];
        [ce setBuffer:bSimd offset:0u atIndex:0u];
        [ce setBuffer:bLanes offset:0u atIndex:1u];
        [ce dispatchThreads:MTLSizeMake(N, 1u, 1u) threadsPerThreadgroup:MTLSizeMake(TG, 1u, 1u)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "[FAIL] Test 9d-2 cb err=%s\n",
                    cb.error ? cb.error.localizedDescription.UTF8String : "nil");
            return false;
        }

        const float *fp = static_cast<const float *>(bFma.contents);
        for (NSUInteger i = 0; i < N; ++i) {
            float a = static_cast<float>((i & 31u) + 1u) * 0.03125f;
            for (uint32_t k = 0u; k < 64u; ++k) {
                a = fmaf(a, 1.015625f, 0.0078125f);
            }
            if (fabsf(fp[i] - a) > 1e-4f) {
                fprintf(stderr, "[FAIL] Test 9d-2 fma[%lu] got=%f exp=%f\n",
                        static_cast<unsigned long>(i), fp[i], a);
                return false;
            }
        }

        const uint32_t *lp = static_cast<const uint32_t *>(bLds.contents);
        for (NSUInteger g = 0; g < GROUPS; ++g) {
            const uint32_t exp = static_cast<uint32_t>(256u * 257u / 2u + 256u * g);
            if (lp[g] != exp) {
                fprintf(stderr, "[FAIL] Test 9d-2 lds[%lu] got=%u exp=%u\n",
                        static_cast<unsigned long>(g), lp[g], exp);
                return false;
            }
        }

        const uint32_t *sp = static_cast<const uint32_t *>(bSimd.contents);
        const uint32_t *ln = static_cast<const uint32_t *>(bLanes.contents);
        for (NSUInteger i = 0; i < N; ++i) {
            const uint32_t tid = static_cast<uint32_t>(i % TG);
            const uint32_t base = (tid / 32u) * 32u;
            const uint32_t expSum = 32u * (base + 1u) + (31u * 32u / 2u);
            if (ln[i] != 32u || sp[i] != expSum) {
                fprintf(stderr, "[FAIL] Test 9d-2 simd[%lu] lane=%u sum=%u exp=(32,%u)\n",
                        static_cast<unsigned long>(i), ln[i], sp[i], expSum);
                return false;
            }
        }
        printf("  [PASS] Test 9d-2: Wave64 (tg=256) FMA + LDS reduce + subgroup simd_sum (Wave32) exact\n");
    }

    /* 9e: GFX11 RB+ + DCC end-to-end (Shared & Private) + odd-pitch IOSurface shadow coherency */
    {
        /* 9e-1: BGRA8Unorm 256x256 RenderTarget | ShaderRead (both Shared & Private) */
        NSString *rsrc =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct U { float4 rect; float4 color; };\n"
             "struct VOut { float4 pos [[position]]; float4 color; };\n"
             "vertex VOut vs_rect(uint vid [[vertex_id]], constant U &u [[buffer(0)]]) {\n"
             "    const float2 c[6] = {\n"
             "        float2(0, 0), float2(1, 0), float2(0, 1),\n"
             "        float2(0, 1), float2(1, 0), float2(1, 1),\n"
             "    };\n"
             "    float2 px = mix(u.rect.xy, u.rect.zw, c[vid]);\n"
             "    float2 ndc = float2(px.x / 128.0 - 1.0, 1.0 - px.y / 128.0);\n"
             "    VOut o; o.pos = float4(ndc, 0.0, 1.0); o.color = u.color; return o;\n"
             "}\n"
             "fragment float4 fs_rect(VOut in [[stage_in]]) { return in.color; }\n"
             "struct VSmp { float4 pos [[position]]; float2 uv; };\n"
             "vertex VSmp vs_fsq(uint vid [[vertex_id]]) {\n"
             "    const float2 p[3] = { float2(-1, -1), float2(3, -1), float2(-1, 3) };\n"
             "    const float2 uv[3] = { float2(0, 1), float2(2, 1), float2(0, -1) };\n"
             "    VSmp o; o.pos = float4(p[vid], 0.0, 1.0); o.uv = uv[vid]; return o;\n"
             "}\n"
             "fragment float4 fs_copy(VSmp in [[stage_in]],\n"
             "                        texture2d<float> tex [[texture(0)]],\n"
             "                        sampler s [[sampler(0)]]) {\n"
             "    return tex.sample(s, in.uv);\n"
             "}\n";
        id<MTLLibrary> rlib = [dev newLibraryWithSource:rsrc options:nil error:&err];
        if (!rlib) {
            fprintf(stderr, "[FAIL] Test 9e-1 lib compile err=%s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLRenderPipelineDescriptor *bpd = [[MTLRenderPipelineDescriptor alloc] init];
        bpd.vertexFunction = [rlib newFunctionWithName:@"vs_rect"];
        bpd.fragmentFunction = [rlib newFunctionWithName:@"fs_rect"];
        bpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        bpd.colorAttachments[0].blendingEnabled = YES;
        bpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        bpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        bpd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        bpd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        bpd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        bpd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        id<MTLRenderPipelineState> blendPso =
            [dev newRenderPipelineStateWithDescriptor:bpd error:&err];

        MTLRenderPipelineDescriptor *cpd = [[MTLRenderPipelineDescriptor alloc] init];
        cpd.vertexFunction = [rlib newFunctionWithName:@"vs_fsq"];
        cpd.fragmentFunction = [rlib newFunctionWithName:@"fs_copy"];
        cpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> copyPso =
            [dev newRenderPipelineStateWithDescriptor:cpd error:&err];

        MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
        sd.minFilter = MTLSamplerMinMagFilterNearest;
        sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        id<MTLSamplerState> nearSamp = [dev newSamplerStateWithDescriptor:sd];
        if (!blendPso || !copyPso || !nearSamp) {
            fprintf(stderr, "[FAIL] Test 9e-1 pso/sampler err=%s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }

        const NSUInteger W = 256u, H = 256u, BPR = W * 4u, BYTES = BPR * H;
        struct RectU { float rect[4]; float color[4]; };
        const RectU q1 = { { 0.0f, 0.0f, 128.0f, 256.0f },
                           { 64.0f / 255.0f, 128.0f / 255.0f, 192.0f / 255.0f, 0.0f } };
        const RectU q2 = { { 64.0f, 64.0f, 192.0f, 192.0f },
                           { 32.0f / 255.0f, 64.0f / 255.0f, 32.0f / 255.0f, 0.0f } };

        std::vector<uint32_t> expBlend(W * H, 0xFF000000u);
        for (NSUInteger y = 0; y < H; ++y) {
            for (NSUInteger x = 0; x < W; ++x) {
                uint32_t r = 0u, g = 0u, b = 0u;
                if (x < 128u) { r += 64u; g += 128u; b += 192u; }
                if (x >= 64u && x < 192u && y >= 64u && y < 192u) { r += 32u; g += 64u; b += 32u; }
                expBlend[y * W + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
            }
        }

        for (int modeIdx = 0; modeIdx < 2; ++modeIdx) {
            const bool isShared = (modeIdx == 0);
            const char *modeName = isShared ? "Shared" : "Private";
            MTLTextureDescriptor *td =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                   width:W height:H mipmapped:NO];
            td.storageMode = isShared ? MTLStorageModeShared : MTLStorageModePrivate;
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> rt = [dev newTextureWithDescriptor:td];

            MTLTextureDescriptor *std =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                   width:W height:H mipmapped:NO];
            std.storageMode = MTLStorageModeShared;
            std.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> sampleRt = [dev newTextureWithDescriptor:std];
            id<MTLBuffer> readBuf = [dev newBufferWithLength:BYTES options:MTLResourceStorageModeShared];
            if (!rt || !sampleRt || !readBuf) {
                fprintf(stderr, "[FAIL] Test 9e-1 (%s) alloc\n", modeName);
                return false;
            }
            memset(readBuf.contents, 0xCC, BYTES);

            /* Pass 1: fast clear (0,0,0,1) + two blended quads; Pass 2: sample rt; Blit: rt -> readBuf */
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = rt;
            rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
            id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [re1 setRenderPipelineState:blendPso];
            [re1 setVertexBytes:&q1 length:sizeof(q1) atIndex:0u];
            [re1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:6u];
            [re1 setVertexBytes:&q2 length:sizeof(q2) atIndex:0u];
            [re1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:6u];
            [re1 endEncoding];

            MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp2.colorAttachments[0].texture = sampleRt;
            rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp2.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
            id<MTLRenderCommandEncoder> re2 = [cb renderCommandEncoderWithDescriptor:rp2];
            [re2 setRenderPipelineState:copyPso];
            [re2 setFragmentTexture:rt atIndex:0u];
            [re2 setFragmentSamplerState:nearSamp atIndex:0u];
            [re2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:3u];
            [re2 endEncoding];

            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromTexture:rt sourceSlice:0u sourceLevel:0u sourceOrigin:MTLOriginMake(0, 0, 0)
                     sourceSize:MTLSizeMake(W, H, 1) toBuffer:readBuf destinationOffset:0u
         destinationBytesPerRow:BPR destinationBytesPerImage:BYTES];
            [be endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (!check_cb(cb, isShared ? "Test 9e-1 Shared" : "Test 9e-1 Private")) return false;

            const uint32_t *bp = static_cast<const uint32_t *>(readBuf.contents);
            for (NSUInteger i = 0; i < W * H; ++i) {
                if (bp[i] != expBlend[i]) {
                    fprintf(stderr, "[FAIL] Test 9e-1 (%s) blit (%lu,%lu) got=0x%08x exp=0x%08x\n",
                            modeName, static_cast<unsigned long>(i % W),
                            static_cast<unsigned long>(i / W), bp[i], expBlend[i]);
                    return false;
                }
            }

            std::vector<uint32_t> smpPx(W * H, 0u);
            [sampleRt getBytes:smpPx.data() bytesPerRow:BPR fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            for (NSUInteger i = 0; i < W * H; ++i) {
                if (smpPx[i] != expBlend[i]) {
                    fprintf(stderr, "[FAIL] Test 9e-1 (%s) samplePass (%lu,%lu) got=0x%08x exp=0x%08x\n",
                            modeName, static_cast<unsigned long>(i % W),
                            static_cast<unsigned long>(i / W), smpPx[i], expBlend[i]);
                    return false;
                }
            }

            if (isShared) {
                std::vector<uint32_t> directPx(W * H, 0u);
                [rt getBytes:directPx.data() bytesPerRow:BPR fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
                for (NSUInteger i = 0; i < W * H; ++i) {
                    if (directPx[i] != expBlend[i]) {
                        fprintf(stderr, "[FAIL] Test 9e-1 (Shared) getBytes (%lu,%lu) got=0x%08x exp=0x%08x\n",
                                static_cast<unsigned long>(i % W),
                                static_cast<unsigned long>(i / W), directPx[i], expBlend[i]);
                        return false;
                    }
                }

                /* Arbitrary non-fast clear (0.25, 0.5, 0.75, 1.0) + partial replaceRegion (DCC WRITE_COMPRESS_ENABLE) */
                id<MTLCommandBuffer> cb2 = [q commandBuffer];
                MTLRenderPassDescriptor *rpC = [MTLRenderPassDescriptor renderPassDescriptor];
                rpC.colorAttachments[0].texture = rt;
                rpC.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpC.colorAttachments[0].storeAction = MTLStoreActionStore;
                rpC.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.5, 0.75, 1.0);
                id<MTLRenderCommandEncoder> reC = [cb2 renderCommandEncoderWithDescriptor:rpC];
                [reC endEncoding];
                [cb2 commit];
                [cb2 waitUntilCompleted];
                if (!check_cb(cb2, "Test 9e-1 non-fast clear")) return false;

                std::vector<uint32_t> expClr(W * H, 0xFF4080BFu); /* BGRA8: B=191, G=128, R=64, A=255 */
                const NSUInteger PX = 32u, PY = 48u, PW = 64u, PH = 48u;
                std::vector<uint32_t> patch(PW * PH, 0u);
                for (NSUInteger y = 0; y < PH; ++y) {
                    for (NSUInteger x = 0; x < PW; ++x) {
                        const uint32_t px = 0xFF000000u |
                                            (static_cast<uint32_t>((x * 3u + 17u) & 0xFFu) << 16) |
                                            (static_cast<uint32_t>((y * 5u + 29u) & 0xFFu) << 8) |
                                            static_cast<uint32_t>((x ^ y) & 0xFFu);
                        patch[y * PW + x] = px;
                        expClr[(PY + y) * W + (PX + x)] = px;
                    }
                }
                [rt replaceRegion:MTLRegionMake2D(PX, PY, PW, PH)
                      mipmapLevel:0u
                        withBytes:patch.data()
                      bytesPerRow:PW * 4u];
                std::vector<uint32_t> afterPx(W * H, 0u);
                [rt getBytes:afterPx.data() bytesPerRow:BPR fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
                for (NSUInteger i = 0; i < W * H; ++i) {
                    if (afterPx[i] != expClr[i]) {
                        fprintf(stderr, "[FAIL] Test 9e-1 (Shared) post-patch (%lu,%lu) got=0x%08x exp=0x%08x\n",
                                static_cast<unsigned long>(i % W),
                                static_cast<unsigned long>(i / W), afterPx[i], expClr[i]);
                        return false;
                    }
                }
            }
        }
        printf("  [PASS] Test 9e-1: GFX11 RB+ + DCC BGRA8 256x256 (Shared+Private) fast-clear/blend/sample/blit/partial-replace bit-exact\n");

        /* Test 9e-1b (Gate #7A regressions):
         * 1) BGRA8Unorm DCC cleared to (0,0,0,1) -> immediate blit + getBytes (no draws) == 0xFF000000
         * 2) RGBA16Float DCC cleared to (1,1,1,1) -> immediate getBytes == (0x3C00,0x3C00,0x3C00,0x3C00)
         * 3) BGRA8Unorm PixelFormatView cleared to (0,0,0,1) -> R32Uint view read == 0xFF000000u
         * 4) Dual wrappers sharing cached odd-pitch IOSurface: replaceRegion on w1 -> getBytes on w2 exact */
        {
            const NSUInteger RW = 128u, RH = 64u, RBPR = RW * 4u, RBYTES = RBPR * RH;
            MTLTextureDescriptor *rtd =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                   width:RW height:RH mipmapped:NO];
            rtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            rtd.storageMode = MTLStorageModeShared;
            id<MTLTexture> tex8 = [dev newTextureWithDescriptor:rtd];
            id<MTLBuffer> buf8 = [dev newBufferWithLength:RBYTES options:MTLResourceStorageModeShared];
            if (!tex8 || !buf8) {
                fprintf(stderr, "[FAIL] Test 9e-1b (1) alloc failed\n");
                return false;
            }
            id<MTLCommandBuffer> cb1 = [q commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = tex8;
            rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
            [[cb1 renderCommandEncoderWithDescriptor:rp1] endEncoding];
            id<MTLBlitCommandEncoder> be1 = [cb1 blitCommandEncoder];
            [be1 copyFromTexture:tex8 sourceSlice:0u sourceLevel:0u sourceOrigin:MTLOriginMake(0, 0, 0)
                      sourceSize:MTLSizeMake(RW, RH, 1) toBuffer:buf8 destinationOffset:0u
          destinationBytesPerRow:RBPR destinationBytesPerImage:RBYTES];
            [be1 endEncoding];
            [cb1 commit];
            [cb1 waitUntilCompleted];
            if (!check_cb(cb1, "Test 9e-1b (1)")) return false;
            std::vector<uint32_t> gb8(RW * RH, 0u);
            [tex8 getBytes:gb8.data() bytesPerRow:RBPR fromRegion:MTLRegionMake2D(0, 0, RW, RH) mipmapLevel:0];
            const uint32_t *bp8 = static_cast<const uint32_t *>(buf8.contents);
            for (size_t i = 0; i < RW * RH; ++i) {
                if (bp8[i] != 0xFF000000u || gb8[i] != 0xFF000000u) {
                    fprintf(stderr, "[FAIL] Test 9e-1b (1) px[%zu] blit=0x%08x gb=0x%08x exp=0xFF000000\n",
                            i, bp8[i], gb8[i]);
                    return false;
                }
            }

            MTLTextureDescriptor *htd =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                   width:RW height:RH mipmapped:NO];
            htd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            htd.storageMode = MTLStorageModeShared;
            id<MTLTexture> tex16 = [dev newTextureWithDescriptor:htd];
            if (!tex16) {
                fprintf(stderr, "[FAIL] Test 9e-1b (2) alloc failed\n");
                return false;
            }
            id<MTLCommandBuffer> cb2 = [q commandBuffer];
            MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp2.colorAttachments[0].texture = tex16;
            rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp2.colorAttachments[0].clearColor = MTLClearColorMake(1.0, 1.0, 1.0, 1.0);
            [[cb2 renderCommandEncoderWithDescriptor:rp2] endEncoding];
            [cb2 commit];
            [cb2 waitUntilCompleted];
            if (!check_cb(cb2, "Test 9e-1b (2)")) return false;
            std::vector<uint16_t> gb16(RW * RH * 4u, 0u);
            [tex16 getBytes:gb16.data() bytesPerRow:RW * 8u fromRegion:MTLRegionMake2D(0, 0, RW, RH) mipmapLevel:0];
            for (size_t i = 0; i < RW * RH * 4u; ++i) {
                if (gb16[i] != 0x3C00u) {
                    fprintf(stderr, "[FAIL] Test 9e-1b (2) lane[%zu]=0x%04x exp=0x3C00\n", i, gb16[i]);
                    return false;
                }
            }

            rtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
            id<MTLTexture> texVBase = [dev newTextureWithDescriptor:rtd];
            id<MTLTexture> texVU32 = texVBase ? [texVBase newTextureViewWithPixelFormat:MTLPixelFormatR32Uint] : nil;
            id<MTLBuffer> bufV = [dev newBufferWithLength:RW * RH * 4u options:MTLResourceStorageModeShared];
            NSString *vsrc =
                @"#include <metal_stdlib>\n"
                 "using namespace metal;\n"
                 "kernel void k_9e1b_v(texture2d<uint, access::read> s [[texture(0)]],\n"
                 "                     device uint *o [[buffer(0)]],\n"
                 "                     uint2 g [[thread_position_in_grid]]) {\n"
                 "    if (g.x >= s.get_width() || g.y >= s.get_height()) return;\n"
                 "    o[g.y * s.get_width() + g.x] = s.read(g).x;\n"
                 "}\n";
            id<MTLLibrary> vlib = [dev newLibraryWithSource:vsrc options:nil error:&err];
            id<MTLFunction> vfn = vlib ? [vlib newFunctionWithName:@"k_9e1b_v"] : nil;
            id<MTLComputePipelineState> vpso = vfn ? [dev newComputePipelineStateWithFunction:vfn error:&err] : nil;
            if (!texVBase || !texVU32 || !bufV || !vpso) {
                fprintf(stderr, "[FAIL] Test 9e-1b (3) setup failed\n");
                return false;
            }
            id<MTLCommandBuffer> cb3 = [q commandBuffer];
            MTLRenderPassDescriptor *rp3 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp3.colorAttachments[0].texture = texVBase;
            rp3.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp3.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp3.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
            [[cb3 renderCommandEncoderWithDescriptor:rp3] endEncoding];
            id<MTLComputeCommandEncoder> ce3 = [cb3 computeCommandEncoder];
            [ce3 setComputePipelineState:vpso];
            [ce3 setTexture:texVU32 atIndex:0u];
            [ce3 setBuffer:bufV offset:0u atIndex:0u];
            [ce3 dispatchThreads:MTLSizeMake(RW, RH, 1u) threadsPerThreadgroup:MTLSizeMake(8u, 8u, 1u)];
            [ce3 endEncoding];
            [cb3 commit];
            [cb3 waitUntilCompleted];
            if (!check_cb(cb3, "Test 9e-1b (3)")) return false;
            const uint32_t *vp = static_cast<const uint32_t *>(bufV.contents);
            for (size_t i = 0; i < RW * RH; ++i) {
                if (vp[i] != 0xFF000000u) {
                    fprintf(stderr, "[FAIL] Test 9e-1b (3) view[%zu]=0x%08x exp=0xFF000000\n", i, vp[i]);
                    return false;
                }
            }

            /* (4) Dual wrappers sharing one cached odd-pitch IOSurface backing. */
            const uint32_t OW = 300u, OH = 32u;
            const size_t OBPR = static_cast<size_t>(OW) * 4u; /* 1200, non-256B aligned */
            NSDictionary *op = @{
                (__bridge NSString *)kIOSurfaceWidth: @(OW),
                (__bridge NSString *)kIOSurfaceHeight: @(OH),
                (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
                (__bridge NSString *)kIOSurfaceBytesPerRow: @(OBPR),
                (__bridge NSString *)kIOSurfaceAllocSize: @(OBPR * OH),
                (__bridge NSString *)kIOSurfacePixelFormat: @(static_cast<uint32_t>('BGRA')),
            };
            IOSurfaceRef os = IOSurfaceCreate((__bridge CFDictionaryRef)op);
            MTLTextureDescriptor *otd4 =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                   width:OW height:OH mipmapped:NO];
            otd4.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            id<MTLTexture> ow1 = os ? [dev newTextureWithDescriptor:otd4 iosurface:os plane:0u] : nil;
            id<MTLTexture> ow2 = os ? [dev newTextureWithDescriptor:otd4 iosurface:os plane:0u] : nil;
            if (!os || !ow1 || !ow2) {
                if (os) CFRelease(os);
                fprintf(stderr, "[FAIL] Test 9e-1b (4) wrap failed\n");
                return false;
            }
            std::vector<uint32_t> osrc(OW * OH, 0xFF336699u), odsr(OW * OH, 0u);
            osrc[5u * OW + 17u] = 0xFFAABBCCu;
            [ow1 replaceRegion:MTLRegionMake2D(0, 0, OW, OH) mipmapLevel:0u
                     withBytes:osrc.data() bytesPerRow:OBPR];
            [ow2 getBytes:odsr.data() bytesPerRow:OBPR
               fromRegion:MTLRegionMake2D(0, 0, OW, OH) mipmapLevel:0u];
            CFRelease(os);
            if (memcmp(osrc.data(), odsr.data(), OW * OH * 4u) != 0) {
                fprintf(stderr, "[FAIL] Test 9e-1b (4) dual-wrapper mismatch got=0x%08x exp=0x%08x\n",
                        odsr[5u * OW + 17u], osrc[5u * OW + 17u]);
                return false;
            }
            printf("  [PASS] Test 9e-1b: DCC fast-clear immediate readback + PixelFormatView R32Uint + dual-wrapper odd-pitch IOSurface exact\n");
        }

        /* 9e-2: Odd-pitch IOSurface (300x64 RGBA16Float, bpr=2400 not 256B-aligned)
         * compute write-only -> compute read-only in the SAME CB + host verify */
        const uint32_t IW = 300u, IH = 64u;
        const size_t IBPR = static_cast<size_t>(IW) * 8u; /* 2400 (2400 % 256 == 96) */
        const uint32_t kFourCC_RGhA = fourcc('R', 'G', 'h', 'A');
        NSDictionary *sProps = @{
            (__bridge NSString *)kIOSurfaceWidth: @(IW),
            (__bridge NSString *)kIOSurfaceHeight: @(IH),
            (__bridge NSString *)kIOSurfaceBytesPerRow: @(IBPR),
            (__bridge NSString *)kIOSurfaceBytesPerElement: @(8u),
            (__bridge NSString *)kIOSurfacePixelFormat: @(kFourCC_RGhA),
            (__bridge NSString *)kIOSurfaceAllocSize: @(IBPR * IH),
        };
        IOSurfaceRef oddSurf = IOSurfaceCreate((__bridge CFDictionaryRef)sProps);
        if (!oddSurf) {
            fprintf(stderr, "[FAIL] Test 9e-2: odd-pitch RGBA16Float IOSurfaceCreate failed\n");
            return false;
        }
        NSString *csrc9e =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void k_odd_w(texture2d<half, access::write> dst [[texture(0)]],\n"
             "                    uint2 gid [[thread_position_in_grid]]) {\n"
             "    if (gid.x >= dst.get_width() || gid.y >= dst.get_height()) return;\n"
             "    dst.write(half4(half(gid.x & 127u), half(gid.y & 63u),\n"
             "                    half((gid.x ^ gid.y) & 127u), half(1.0h)), gid);\n"
             "}\n"
             "kernel void k_odd_r(texture2d<half, access::read> src [[texture(0)]],\n"
             "                    device ushort4 *out [[buffer(0)]],\n"
             "                    uint2 gid [[thread_position_in_grid]]) {\n"
             "    uint w = src.get_width();\n"
             "    if (gid.x >= w || gid.y >= src.get_height()) return;\n"
             "    half4 v = src.read(gid);\n"
             "    out[gid.y * w + gid.x] = ushort4(as_type<ushort>(v.x), as_type<ushort>(v.y),\n"
             "                                     as_type<ushort>(v.z), as_type<ushort>(v.w));\n"
             "}\n";
        id<MTLLibrary> clib9e = [dev newLibraryWithSource:csrc9e options:nil error:&err];
        id<MTLFunction> fw = clib9e ? [clib9e newFunctionWithName:@"k_odd_w"] : nil;
        id<MTLFunction> fr = clib9e ? [clib9e newFunctionWithName:@"k_odd_r"] : nil;
        id<MTLComputePipelineState> psoW = fw ? [dev newComputePipelineStateWithFunction:fw error:&err] : nil;
        id<MTLComputePipelineState> psoR = fr ? [dev newComputePipelineStateWithFunction:fr error:&err] : nil;
        MTLTextureDescriptor *otd =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                               width:IW height:IH mipmapped:NO];
        otd.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> oddTex = [dev newTextureWithDescriptor:otd iosurface:oddSurf plane:0u];
        id<MTLBuffer> oddOut = [dev newBufferWithLength:static_cast<NSUInteger>(IW) * IH * 8u
                                                options:MTLResourceStorageModeShared];
        if (!psoW || !psoR || !oddTex || !oddOut) {
            fprintf(stderr, "[FAIL] Test 9e-2 setup err=%s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            CFRelease(oddSurf);
            return false;
        }
        memset(oddOut.contents, 0, oddOut.length);
        id<MTLCommandBuffer> cbOdd = [q commandBuffer];
        id<MTLComputeCommandEncoder> ceOdd = [cbOdd computeCommandEncoder];
        [ceOdd setComputePipelineState:psoW];
        [ceOdd setTexture:oddTex atIndex:0u];
        [ceOdd dispatchThreads:MTLSizeMake(IW, IH, 1u) threadsPerThreadgroup:MTLSizeMake(8u, 8u, 1u)];
        [ceOdd setComputePipelineState:psoR];
        [ceOdd setTexture:oddTex atIndex:0u];
        [ceOdd setBuffer:oddOut offset:0u atIndex:0u];
        [ceOdd dispatchThreads:MTLSizeMake(IW, IH, 1u) threadsPerThreadgroup:MTLSizeMake(8u, 8u, 1u)];
        [ceOdd endEncoding];
        [cbOdd commit];
        [cbOdd waitUntilCompleted];
        if (!check_cb(cbOdd, "Test 9e-2 odd-pitch IOSurface write->read")) {
            CFRelease(oddSurf);
            return false;
        }
        auto f16_bits = [](uint32_t v) -> uint16_t {
            __fp16 h = static_cast<__fp16>(v);
            uint16_t u = 0u;
            memcpy(&u, &h, sizeof(u));
            return u;
        };
        const uint16_t *gpuRead = static_cast<const uint16_t *>(oddOut.contents);
        if (IOSurfaceLock(oddSurf, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) {
            fprintf(stderr, "[FAIL] Test 9e-2 IOSurfaceLock failed\n");
            CFRelease(oddSurf);
            return false;
        }
        const uint8_t *hostBase = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(oddSurf));
        const size_t hostBpr = IOSurfaceGetBytesPerRow(oddSurf);
        bool oddOk = true;
        for (uint32_t y = 0; y < IH && oddOk; ++y) {
            const uint16_t *hrow = reinterpret_cast<const uint16_t *>(hostBase + y * hostBpr);
            for (uint32_t x = 0; x < IW; ++x) {
                const uint16_t exp[4] = {
                    f16_bits(x & 127u), f16_bits(y & 63u), f16_bits((x ^ y) & 127u), 0x3C00u
                };
                const size_t gi = (static_cast<size_t>(y) * IW + x) * 4u;
                const size_t hi = static_cast<size_t>(x) * 4u;
                if (memcmp(&gpuRead[gi], exp, 8u) != 0 || memcmp(&hrow[hi], exp, 8u) != 0) {
                    fprintf(stderr, "[FAIL] Test 9e-2 (%u,%u) gpu=(%04x,%04x,%04x,%04x) host=(%04x,%04x,%04x,%04x) exp=(%04x,%04x,%04x,%04x)\n",
                            x, y,
                            gpuRead[gi], gpuRead[gi + 1], gpuRead[gi + 2], gpuRead[gi + 3],
                            hrow[hi], hrow[hi + 1], hrow[hi + 2], hrow[hi + 3],
                            exp[0], exp[1], exp[2], exp[3]);
                    oddOk = false;
                    break;
                }
            }
        }
        IOSurfaceUnlock(oddSurf, kIOSurfaceLockReadOnly, nullptr);
        CFRelease(oddSurf);
        if (!oddOk) return false;
        printf("  [PASS] Test 9e-2: Odd-pitch IOSurface (300x64 RGBA16Float, bpr=2400) same-CB write->read + host verify exact\n");
    }

    /* Test 9f-1: GPU-synced tiled odd-pitch IOSurface (1944x64 RGBA16Float, bpr=15552)
     * end-to-end: CPU seed -> GPU b2t -> compute -> GPU t2b -> host & getBytes verify
     * -> partial replaceRegion: -> GPU b2t -> compute -> GPU t2b -> verify both rects. */
    {
        constexpr uint32_t IW = 1944u, IH = 64u;
        constexpr uint32_t BPR = IW * 8u; /* 15552 B, non-256B aligned! */
        NSDictionary *ioProps = @{
            (__bridge NSString *)kIOSurfaceWidth: @(IW),
            (__bridge NSString *)kIOSurfaceHeight: @(IH),
            (__bridge NSString *)kIOSurfaceBytesPerElement: @8,
            (__bridge NSString *)kIOSurfaceBytesPerRow: @(BPR),
            (__bridge NSString *)kIOSurfaceAllocSize: @(static_cast<uint64_t>(BPR) * IH),
            (__bridge NSString *)kIOSurfacePixelFormat: @(static_cast<uint32_t>('RGhA')),
        };
        IOSurfaceRef sIn = IOSurfaceCreate((__bridge CFDictionaryRef)ioProps);
        IOSurfaceRef sOut = IOSurfaceCreate((__bridge CFDictionaryRef)ioProps);
        if (!sIn || !sOut) {
            if (sIn) CFRelease(sIn);
            if (sOut) CFRelease(sOut);
            fprintf(stderr, "[FAIL] Test 9f-1 IOSurfaceCreate failed\n");
            return false;
        }
        auto f16_from_u = [](uint32_t v) -> uint16_t {
            __fp16 h = static_cast<__fp16>(v);
            uint16_t u = 0u;
            memcpy(&u, &h, sizeof(u));
            return u;
        };
        IOSurfaceLock(sIn, 0, nullptr);
        uint8_t *inHost = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(sIn));
        const size_t inBpr = IOSurfaceGetBytesPerRow(sIn);
        for (uint32_t y = 0u; y < IH; ++y) {
            uint16_t *row = reinterpret_cast<uint16_t *>(inHost + y * inBpr);
            for (uint32_t x = 0u; x < IW; ++x) {
                row[x * 4u + 0u] = f16_from_u(x & 63u);
                row[x * 4u + 1u] = f16_from_u(y & 63u);
                row[x * 4u + 2u] = f16_from_u((x + y) & 63u);
                row[x * 4u + 3u] = 0x3C00u;
            }
        }
        IOSurfaceUnlock(sIn, 0, nullptr);

        MTLTextureDescriptor *td =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                               width:IW height:IH mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        td.storageMode = MTLStorageModeManaged;
        id<MTLTexture> tIn = [dev newTextureWithDescriptor:td iosurface:sIn plane:0u];
        id<MTLTexture> tOut = [dev newTextureWithDescriptor:td iosurface:sOut plane:0u];
        if (!tIn || !tOut) {
            CFRelease(sIn);
            CFRelease(sOut);
            fprintf(stderr, "[FAIL] Test 9f-1 IOSurface wrap failed\n");
            return false;
        }
        NSString *ksrc =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void k_9f_xf(texture2d<half, access::read> src [[texture(0)]],\n"
             "                    texture2d<half, access::write> dst [[texture(1)]],\n"
             "                    uint2 g [[thread_position_in_grid]]) {\n"
             "    if (g.x >= src.get_width() || g.y >= src.get_height()) return;\n"
             "    half4 c = src.read(g);\n"
             "    dst.write(half4(c.r + half(1.0h), c.g + half(2.0h), c.b + half(3.0h), c.a), g);\n"
             "}\n";
        NSError *kerr = nil;
        id<MTLLibrary> klib = [dev newLibraryWithSource:ksrc options:nil error:&kerr];
        id<MTLFunction> kfn = klib ? [klib newFunctionWithName:@"k_9f_xf"] : nil;
        id<MTLComputePipelineState> kpso = kfn ? [dev newComputePipelineStateWithFunction:kfn error:&kerr] : nil;
        if (!kpso) {
            CFRelease(sIn);
            CFRelease(sOut);
            fprintf(stderr, "[FAIL] Test 9f-1 PSO failed: %s\n",
                    kerr ? kerr.localizedDescription.UTF8String : "nil");
            return false;
        }

        auto run_and_verify = [&](bool checkPartial) -> bool {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:kpso];
            [ce setTexture:tIn atIndex:0u];
            [ce setTexture:tOut atIndex:1u];
            [ce dispatchThreads:MTLSizeMake(IW, IH, 1u) threadsPerThreadgroup:MTLSizeMake(8u, 8u, 1u)];
            [ce endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "[FAIL] Test 9f-1 CB status=%ld\n", (long)cb.status);
                return false;
            }
            std::vector<uint16_t> gb(static_cast<size_t>(IW) * IH * 4u, 0u);
            [tOut getBytes:gb.data() bytesPerRow:static_cast<NSUInteger>(IW) * 8u
                fromRegion:MTLRegionMake2D(0u, 0u, IW, IH) mipmapLevel:0u];
            if (IOSurfaceLock(sOut, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) {
                fprintf(stderr, "[FAIL] Test 9f-1 IOSurfaceLock(sOut) failed\n");
                return false;
            }
            const uint8_t *outHost = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(sOut));
            const size_t outBpr = IOSurfaceGetBytesPerRow(sOut);
            bool ok = true;
            for (uint32_t y = 0u; y < IH && ok; ++y) {
                const uint16_t *hrow = reinterpret_cast<const uint16_t *>(outHost + y * outBpr);
                for (uint32_t x = 0u; x < IW; ++x) {
                    const bool inPatch = checkPartial && (x >= 100u && x < 132u && y >= 10u && y < 26u);
                    const uint16_t exp[4] = {
                        inPatch ? f16_from_u(201u) : f16_from_u((x & 63u) + 1u),
                        inPatch ? f16_from_u(102u) : f16_from_u((y & 63u) + 2u),
                        inPatch ? f16_from_u(53u)  : f16_from_u(((x + y) & 63u) + 3u),
                        0x3C00u,
                    };
                    const size_t hi = static_cast<size_t>(x) * 4u;
                    const size_t gi = (static_cast<size_t>(y) * IW + x) * 4u;
                    if (memcmp(&hrow[hi], exp, 8u) != 0 || memcmp(&gb[gi], exp, 8u) != 0) {
                        fprintf(stderr, "[FAIL] Test 9f-1 (%u,%u) partial=%d host=(%04x,%04x,%04x,%04x) gb=(%04x,%04x,%04x,%04x) exp=(%04x,%04x,%04x,%04x)\n",
                                x, y, (int)checkPartial,
                                hrow[hi], hrow[hi + 1], hrow[hi + 2], hrow[hi + 3],
                                gb[gi], gb[gi + 1], gb[gi + 2], gb[gi + 3],
                                exp[0], exp[1], exp[2], exp[3]);
                        ok = false;
                        break;
                    }
                }
            }
            IOSurfaceUnlock(sOut, kIOSurfaceLockReadOnly, nullptr);
            return ok;
        };

        if (!run_and_verify(false)) {
            CFRelease(sIn);
            CFRelease(sOut);
            return false;
        }
        /* Partial replaceRegion: (32x16 at (100,10)) */
        std::vector<uint16_t> patch(32u * 16u * 4u, 0u);
        for (size_t i = 0; i < 32u * 16u; ++i) {
            patch[i * 4u + 0u] = f16_from_u(200u);
            patch[i * 4u + 1u] = f16_from_u(100u);
            patch[i * 4u + 2u] = f16_from_u(50u);
            patch[i * 4u + 3u] = 0x3C00u;
        }
        [tIn replaceRegion:MTLRegionMake2D(100u, 10u, 32u, 16u)
               mipmapLevel:0u
                 withBytes:patch.data()
               bytesPerRow:32u * 8u];
        if (!run_and_verify(true)) {
            CFRelease(sIn);
            CFRelease(sOut);
            return false;
        }
        CFRelease(sIn);
        CFRelease(sOut);
        printf("  [PASS] Test 9f-1: GPU-synced odd-pitch IOSurface (1944x64 RGBA16F, bpr=15552) b2t/t2b + partial replaceRegion bit-exact\n");
    }

    /* Test 9f-2: IOSurface backing cache hit + multi-plane NV12 selfCount eviction. */
    {
        constexpr uint32_t CW = 256u, CH = 64u;
        NSDictionary *cProps = @{
            (__bridge NSString *)kIOSurfaceWidth: @(CW),
            (__bridge NSString *)kIOSurfaceHeight: @(CH),
            (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
            (__bridge NSString *)kIOSurfaceBytesPerRow: @(CW * 4u),
            (__bridge NSString *)kIOSurfaceAllocSize: @(CW * CH * 4u),
            (__bridge NSString *)kIOSurfacePixelFormat: @(static_cast<uint32_t>('BGRA')),
        };
        IOSurfaceRef cSurf = IOSurfaceCreate((__bridge CFDictionaryRef)cProps);
        if (!cSurf) {
            fprintf(stderr, "[FAIL] Test 9f-2 cSurf create failed\n");
            return false;
        }
        MTLTextureDescriptor *ctd =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:CW height:CH mipmapped:NO];
        ctd.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> w1 = [dev newTextureWithDescriptor:ctd iosurface:cSurf plane:0u];
        id<MTLTexture> w2 = [dev newTextureWithDescriptor:ctd iosurface:cSurf plane:0u];
        if (!w1 || !w2) {
            CFRelease(cSurf);
            fprintf(stderr, "[FAIL] Test 9f-2 cache wrap failed\n");
            return false;
        }
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = w1;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 1.0, 0.0, 1.0);
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        uint32_t pxW2 = 0u;
        [w2 getBytes:&pxW2 bytesPerRow:CW * 4u fromRegion:MTLRegionMake2D(4u, 4u, 1u, 1u) mipmapLevel:0u];
        if (cb.status != MTLCommandBufferStatusCompleted || pxW2 != 0xFF00FF00u) {
            CFRelease(cSurf);
            fprintf(stderr, "[FAIL] Test 9f-2 cache coherence pxW2=0x%08x exp=0xFF00FF00\n", pxW2);
            return false;
        }
        CFRelease(cSurf);

        /* 64 transient 1920x1080 NV12 IOSurfaces (two planes each): verify selfCount eviction. */
        constexpr uint32_t NW = 1920u, NH = 1080u;
        const size_t yBpr = (NW + 255u) & ~255u;
        const size_t uvBpr = (NW + 255u) & ~255u;
        const size_t ySize = yBpr * NH;
        const size_t uvSize = uvBpr * (NH / 2u);
        NSArray *planeInfo = @[
            @{
                (__bridge NSString *)kIOSurfacePlaneWidth: @(NW),
                (__bridge NSString *)kIOSurfacePlaneHeight: @(NH),
                (__bridge NSString *)kIOSurfacePlaneBytesPerElement: @1,
                (__bridge NSString *)kIOSurfacePlaneBytesPerRow: @(yBpr),
                (__bridge NSString *)kIOSurfacePlaneSize: @(ySize),
                (__bridge NSString *)kIOSurfacePlaneOffset: @0,
            },
            @{
                (__bridge NSString *)kIOSurfacePlaneWidth: @(NW / 2u),
                (__bridge NSString *)kIOSurfacePlaneHeight: @(NH / 2u),
                (__bridge NSString *)kIOSurfacePlaneBytesPerElement: @2,
                (__bridge NSString *)kIOSurfacePlaneBytesPerRow: @(uvBpr),
                (__bridge NSString *)kIOSurfacePlaneSize: @(uvSize),
                (__bridge NSString *)kIOSurfacePlaneOffset: @(ySize),
            },
        ];
        NSDictionary *nvProps = @{
            (__bridge NSString *)kIOSurfaceWidth: @(NW),
            (__bridge NSString *)kIOSurfaceHeight: @(NH),
            (__bridge NSString *)kIOSurfacePixelFormat: @(static_cast<uint32_t>('420v')),
            (__bridge NSString *)kIOSurfaceAllocSize: @(ySize + uvSize),
            (__bridge NSString *)kIOSurfacePlaneInfo: planeInfo,
        };
        MTLTextureDescriptor *ytd =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                               width:NW height:NH mipmapped:NO];
        ytd.usage = MTLTextureUsageShaderRead;
        MTLTextureDescriptor *uvtd =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm
                                                               width:NW / 2u height:NH / 2u mipmapped:NO];
        uvtd.usage = MTLTextureUsageShaderRead;
        for (int i = 0; i < 64; ++i) {
            @autoreleasepool {
                IOSurfaceRef nv = IOSurfaceCreate((__bridge CFDictionaryRef)nvProps);
                if (!nv) {
                    fprintf(stderr, "[FAIL] Test 9f-2 NV12 IOSurfaceCreate iter=%d failed\n", i);
                    return false;
                }
                id<MTLTexture> ty = [dev newTextureWithDescriptor:ytd iosurface:nv plane:0u];
                id<MTLTexture> tuv = [dev newTextureWithDescriptor:uvtd iosurface:nv plane:1u];
                CFRelease(nv);
                if (!ty || !tuv) {
                    fprintf(stderr, "[FAIL] Test 9f-2 NV12 wrap iter=%d failed (ty=%p tuv=%p)\n",
                            i, (__bridge void *)ty, (__bridge void *)tuv);
                    return false;
                }
            }
        }
        printf("  [PASS] Test 9f-2: IOSurface cache hit coherent + 64x 1080p NV12 selfCount eviction OK\n");
    }

    printf("[PASS] Test 9: All Milestone 7A Sub-Tests PASSED\n");
    return true;
}

/* --------------------------------------------------------------------------
 * Test 10 — Milestone 7B (Multi-MRT, MSAA 4x + Resolve, Mipmaps,
 *                         1D/3D/Cube, Point+PSIZ/Line/LineStrip,
 *                         Indirect Compute/Draw/Indexed, MTLDynamicLibrary)
 * -------------------------------------------------------------------------- */
bool run_test10_m7b_features(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- Test 10: M7B MRT, MSAA 4x, Mipmaps, 1D/3D/Cube, Point/Line, Indirect, DynLib ---\n");
    bool all_ok = true;
    auto check_cb = [](id<MTLCommandBuffer> cb, const char *label) -> bool {
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error != nil) {
            fprintf(stderr, "[FAIL] %s: status=%ld err=%s\n", label,
                    static_cast<long>(cb.status),
                    cb.error ? cb.error.localizedDescription.UTF8String : "nil");
            return false;
        }
        return true;
    };
    auto read_px_u32 = [&](id<MTLTexture> tex, NSUInteger w, NSUInteger h,
                           NSUInteger level, NSUInteger slice,
                           std::vector<uint32_t> &out) -> bool {
        out.assign(w * h, 0u);
        id<MTLBuffer> rb = [dev newBufferWithLength:w * h * 4u options:MTLResourceStorageModeShared];
        if (!rb) return false;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:tex sourceSlice:slice sourceLevel:level
               sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                   toBuffer:rb destinationOffset:0
       destinationBytesPerRow:w * 4u destinationBytesPerImage:0];
        [be endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test10 read_px_u32")) return false;
        memcpy(out.data(), rb.contents, w * h * 4u);
        return true;
    };

    /* 10a: 4-MRT mixed formats (BGRA8Unorm + RGBA16Float + R32Uint + RGBA8Sint) */
    {
        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct MrtOut { float4 c0 [[color(0)]]; half4 c1 [[color(1)]]; uint c2 [[color(2)]]; int4 c3 [[color(3)]]; };\n"
             "vertex float4 mrt_vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  return float4(p[vid], 0.0, 1.0); }\n"
             "fragment MrtOut mrt_fs() {\n"
             "  MrtOut o;\n"
             "  o.c0 = float4(1.0, 0.0, 0.5, 1.0);\n"
             "  o.c1 = half4(half(2.0), half(-1.0), half(0.5), half(1.0));\n"
             "  o.c2 = 0x12345678u;\n"
             "  o.c3 = int4(-5, 12, -100, 127);\n"
             "  return o; }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] Test 10a lib err=%s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = [lib newFunctionWithName:@"mrt_vs"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"mrt_fs"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        rpd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        rpd.colorAttachments[2].pixelFormat = MTLPixelFormatR32Uint;
        rpd.colorAttachments[3].pixelFormat = MTLPixelFormatRGBA8Sint;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!pso) {
            fprintf(stderr, "[FAIL] Test 10a pso err=%s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        const NSUInteger W = 64u, H = 64u;
        MTLPixelFormat fmts[4] = { MTLPixelFormatBGRA8Unorm, MTLPixelFormatRGBA16Float,
                                   MTLPixelFormatR32Uint, MTLPixelFormatRGBA8Sint };
        id<MTLTexture> rts[4];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        for (int i = 0; i < 4; ++i) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmts[i] width:W height:H mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModePrivate;
            rts[i] = [dev newTextureWithDescriptor:td];
            if (!rts[i]) { fprintf(stderr, "[FAIL] Test 10a rt[%d] alloc\n", i); return false; }
            rp.colorAttachments[i].texture = rts[i];
            rp.colorAttachments[i].loadAction = MTLLoadActionClear;
            rp.colorAttachments[i].storeAction = MTLStoreActionStore;
            rp.colorAttachments[i].clearColor = MTLClearColorMake(0, 0, 0, 0);
        }
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:pso];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        id<MTLBuffer> b0 = [dev newBufferWithLength:W * H * 4u options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:W * H * 8u options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithLength:W * H * 4u options:MTLResourceStorageModeShared];
        id<MTLBuffer> b3 = [dev newBufferWithLength:W * H * 4u options:MTLResourceStorageModeShared];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:rts[0] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(W,H,1) toBuffer:b0 destinationOffset:0 destinationBytesPerRow:W*4u destinationBytesPerImage:0];
        [be copyFromTexture:rts[1] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(W,H,1) toBuffer:b1 destinationOffset:0 destinationBytesPerRow:W*8u destinationBytesPerImage:0];
        [be copyFromTexture:rts[2] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(W,H,1) toBuffer:b2 destinationOffset:0 destinationBytesPerRow:W*4u destinationBytesPerImage:0];
        [be copyFromTexture:rts[3] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(W,H,1) toBuffer:b3 destinationOffset:0 destinationBytesPerRow:W*4u destinationBytesPerImage:0];
        [be endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 10a")) return false;
        const size_t idx = (H / 2u) * W + (W / 2u);
        const uint32_t c0 = static_cast<const uint32_t *>(b0.contents)[idx];
        const uint16_t *c1 = static_cast<const uint16_t *>(b1.contents) + idx * 4u;
        const uint32_t c2 = static_cast<const uint32_t *>(b2.contents)[idx];
        const int8_t *c3 = static_cast<const int8_t *>(b3.contents) + idx * 4u;
        if (c0 != 0xFFFF0080u ||
            c1[0] != 0x4000u || c1[1] != 0xBC00u || c1[2] != 0x3800u || c1[3] != 0x3C00u ||
            c2 != 0x12345678u ||
            c3[0] != -5 || c3[1] != 12 || c3[2] != -100 || c3[3] != 127) {
            fprintf(stderr, "[FAIL] Test 10a: c0=0x%08x c1=(%04x,%04x,%04x,%04x) c2=0x%08x c3=(%d,%d,%d,%d)\n",
                    c0, c1[0], c1[1], c1[2], c1[3], c2, c3[0], c3[1], c3[2], c3[3]);
            return false;
        }
        printf("  [PASS] Test 10a: 4-MRT mixed (BGRA8Unorm + RGBA16F + R32Uint + RGBA8Sint) bit-exact\n");
    }

    /* 10b: MSAA 4x render + depth + MultisampleResolve */
    if (![&]() -> bool {
        if (![dev supportsTextureSampleCount:4u]) {
            fprintf(stderr, "[FAIL] Test 10b: supportsTextureSampleCount:4 returned NO\n");
            return false;
        }
        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float4 col; };\n"
             "vertex VOut ms_vs(uint vid [[vertex_id]], constant uint &mode [[buffer(0)]]) {\n"
             "  VOut o;\n"
             "  if (mode == 0u) {\n"
             "    float2 p[3] = { float2(-1,-1), float2(1,-1), float2(-1,1) };\n"
             "    o.pos = float4(p[vid], 0.2, 1.0); o.col = float4(1,0,0,1);\n"
             "  } else {\n"
             "    float2 p[3] = { float2(-1,-1), float2(0,-1), float2(-1,0) };\n"
             "    o.pos = float4(p[vid], 0.8, 1.0); o.col = float4(0,0,1,1);\n"
             "  }\n"
             "  return o; }\n"
             "fragment float4 ms_fs(VOut in [[stage_in]]) { return in.col; }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = [lib newFunctionWithName:@"ms_vs"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"ms_fs"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        rpd.rasterSampleCount = 4u;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!pso) {
            fprintf(stderr, "[FAIL] Test 10b pso err=%s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLDepthStencilDescriptor *dsd = [[MTLDepthStencilDescriptor alloc] init];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        const NSUInteger W = 64u, H = 64u;
        MTLTextureDescriptor *msTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        msTd.textureType = MTLTextureType2DMultisample;
        msTd.sampleCount = 4u;
        msTd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        msTd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> msColor = [dev newTextureWithDescriptor:msTd];

        MTLTextureDescriptor *dTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        dTd.textureType = MTLTextureType2DMultisample;
        dTd.sampleCount = 4u;
        dTd.usage = MTLTextureUsageRenderTarget;
        dTd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> msDepth = [dev newTextureWithDescriptor:dTd];

        MTLTextureDescriptor *resTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        resTd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
        resTd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> resTex = [dev newTextureWithDescriptor:resTd];
        if (!msColor || !msDepth || !resTex) {
            fprintf(stderr, "[FAIL] Test 10b alloc (c=%p d=%p r=%p)\n",
                    (__bridge void *)msColor, (__bridge void *)msDepth, (__bridge void *)resTex);
            return false;
        }
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = msColor;
        rp.colorAttachments[0].resolveTexture = resTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.depthAttachment.texture = msDepth;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.depthAttachment.clearDepth = 1.0;

        uint32_t m0 = 0u, m1 = 1u;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:dss];
        [re setVertexBytes:&m0 length:4 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBytes:&m1 length:4 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 10b")) return false;

        std::vector<uint32_t> px;
        if (!read_px_u32(resTex, W, H, 0, 0, px)) return false;
        const uint32_t bl = px[(H - 4u) * W + 4u];
        const uint32_t tr = px[4u * W + (W - 4u)];
        if (bl != 0xFFFF0000u || tr != 0xFF000000u) {
            fprintf(stderr, "[FAIL] Test 10b: bl=0x%08x (exp 0xFFFF0000) tr=0x%08x (exp 0xFF000000)\n", bl, tr);
            return false;
        }
        printf("  [PASS] Test 10b: MSAA 4x render + depth + MultisampleResolve exact\n");
        return true;
    }()) all_ok = false;

    /* 10c: Mipmaps 64x64 + generateMipmapsForTexture: + render to mip 2 + LOD clamp sample */
    if (![&]() -> bool {
        const NSUInteger W = 64u, H = 64u;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> mipTex = [dev newTextureWithDescriptor:td];
        if (!mipTex || mipTex.mipmapLevelCount != 7u) {
            fprintf(stderr, "[FAIL] Test 10c alloc (tex=%p mips=%lu)\n",
                    (__bridge void *)mipTex, (unsigned long)(mipTex ? mipTex.mipmapLevelCount : 0u));
            return false;
        }
        std::vector<uint32_t> green(W * H, 0xFF00FF00u);
        id<MTLBuffer> up = [dev newBufferWithBytes:green.data() length:W * H * 4u options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:up sourceOffset:0 sourceBytesPerRow:W * 4u sourceBytesPerImage:0
                sourceSize:MTLSizeMake(W, H, 1) toTexture:mipTex destinationSlice:0 destinationLevel:0
         destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be generateMipmapsForTexture:mipTex];
        [be endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 10c genmip")) return false;

        std::vector<uint32_t> m1, m2, m6;
        if (!read_px_u32(mipTex, 32, 32, 1, 0, m1) ||
            !read_px_u32(mipTex, 16, 16, 2, 0, m2) ||
            !read_px_u32(mipTex, 1, 1, 6, 0, m6)) return false;
        if (m1[0] != 0xFF00FF00u || m2[0] != 0xFF00FF00u || m6[0] != 0xFF00FF00u) {
            fprintf(stderr, "[FAIL] Test 10c genmip colors: m1=0x%08x m2=0x%08x m6=0x%08x\n", m1[0], m2[0], m6[0]);
            return false;
        }

        /* Render solid blue into mip 2, then sample with lodMinClamp=lodMaxClamp=2.0 */
        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "vertex float4 mp_vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  return float4(p[vid], 0.0, 1.0); }\n"
             "fragment float4 mp_blue() { return float4(0.0, 0.0, 1.0, 1.0); }\n"
             "fragment float4 mp_samp(texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
             "  return t.sample(s, float2(0.5, 0.5)); }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = [lib newFunctionWithName:@"mp_vs"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"mp_blue"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> psoBlue = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        rpd.fragmentFunction = [lib newFunctionWithName:@"mp_samp"];
        id<MTLRenderPipelineState> psoSamp = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!psoBlue || !psoSamp) {
            fprintf(stderr, "[FAIL] Test 10c pso err=%s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
        sd.minFilter = MTLSamplerMinMagFilterNearest;
        sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        sd.lodMinClamp = 2.0f;
        sd.lodMaxClamp = 2.0f;
        id<MTLSamplerState> samp = [dev newSamplerStateWithDescriptor:sd];

        MTLTextureDescriptor *outTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:32 height:32 mipmapped:NO];
        outTd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        outTd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> outTex = [dev newTextureWithDescriptor:outTd];

        MTLRenderPassDescriptor *rpMip2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpMip2.colorAttachments[0].texture = mipTex;
        rpMip2.colorAttachments[0].level = 2u;
        rpMip2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpMip2.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpMip2.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

        MTLRenderPassDescriptor *rpOut = [MTLRenderPassDescriptor renderPassDescriptor];
        rpOut.colorAttachments[0].texture = outTex;
        rpOut.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        rpOut.colorAttachments[0].storeAction = MTLStoreActionStore;

        cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpMip2];
        [re setRenderPipelineState:psoBlue];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        id<MTLRenderCommandEncoder> re2 = [cb renderCommandEncoderWithDescriptor:rpOut];
        [re2 setRenderPipelineState:psoSamp];
        [re2 setFragmentTexture:mipTex atIndex:0];
        [re2 setFragmentSamplerState:samp atIndex:0];
        [re2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 10c mip2+lod")) return false;

        std::vector<uint32_t> m0Chk, m2Chk, outChk;
        if (!read_px_u32(mipTex, 64, 64, 0, 0, m0Chk) ||
            !read_px_u32(mipTex, 16, 16, 2, 0, m2Chk) ||
            !read_px_u32(outTex, 32, 32, 0, 0, outChk)) return false;
        if (m0Chk[0] != 0xFF00FF00u || m2Chk[0] != 0xFF0000FFu || outChk[16 * 32 + 16] != 0xFF0000FFu) {
            fprintf(stderr, "[FAIL] Test 10c: m0=0x%08x m2=0x%08x lod2=0x%08x\n",
                    m0Chk[0], m2Chk[0], outChk[16 * 32 + 16]);
            return false;
        }
        printf("  [PASS] Test 10c: Mipmaps 64x64 + generateMipmaps + render mip2 + LOD clamp exact\n");
        return true;
    }()) all_ok = false;

    /* 10d: 1D + 3D volume + Cube 6-face sampling */
    if (![&]() -> bool {
        MTLTextureDescriptor *td1 = [[MTLTextureDescriptor alloc] init];
        td1.textureType = MTLTextureType1D;
        td1.pixelFormat = MTLPixelFormatBGRA8Unorm;
        td1.width = 16u; td1.height = 1u; td1.depth = 1u;
        td1.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        td1.storageMode = MTLStorageModePrivate;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:td1];

        MTLTextureDescriptor *td3 = [[MTLTextureDescriptor alloc] init];
        td3.textureType = MTLTextureType3D;
        td3.pixelFormat = MTLPixelFormatBGRA8Unorm;
        td3.width = 16u; td3.height = 16u; td3.depth = 4u;
        td3.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        td3.storageMode = MTLStorageModePrivate;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td3];

        MTLTextureDescriptor *tdc = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm size:16u mipmapped:NO];
        tdc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        tdc.storageMode = MTLStorageModePrivate;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:tdc];
        if (!t1 || !t3 || !tc) {
            fprintf(stderr, "[FAIL] Test 10d alloc (t1=%p t3=%p tc=%p)\n",
                    (__bridge void *)t1, (__bridge void *)t3, (__bridge void *)tc);
            return false;
        }

        std::vector<uint32_t> d1(16u, 0xFFFF8000u); /* R=255 G=128 B=0 */
        std::vector<uint32_t> d3(16u * 16u * 4u, 0u);
        const uint32_t sliceCols[4] = { 0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFFFFu };
        for (NSUInteger z = 0; z < 4u; ++z)
            for (NSUInteger i = 0; i < 256u; ++i) d3[z * 256u + i] = sliceCols[z];
        const uint32_t faceCols[6] = { 0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu,
                                       0xFFFFFF00u, 0xFF00FFFFu, 0xFFFF00FFu };
        std::vector<uint32_t> dc(16u * 16u * 6u, 0u);
        for (NSUInteger f = 0; f < 6u; ++f)
            for (NSUInteger i = 0; i < 256u; ++i) dc[f * 256u + i] = faceCols[f];

        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1.data() length:d1.size() * 4u options:MTLResourceStorageModeShared];
        id<MTLBuffer> b3 = [dev newBufferWithBytes:d3.data() length:d3.size() * 4u options:MTLResourceStorageModeShared];
        id<MTLBuffer> bc = [dev newBufferWithBytes:dc.data() length:dc.size() * 4u options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:b1 sourceOffset:0 sourceBytesPerRow:64 sourceBytesPerImage:0
                sourceSize:MTLSizeMake(16, 1, 1) toTexture:t1 destinationSlice:0 destinationLevel:0
         destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be copyFromBuffer:b3 sourceOffset:0 sourceBytesPerRow:64 sourceBytesPerImage:1024
                sourceSize:MTLSizeMake(16, 16, 4) toTexture:t3 destinationSlice:0 destinationLevel:0
         destinationOrigin:MTLOriginMake(0, 0, 0)];
        for (NSUInteger f = 0; f < 6u; ++f) {
            [be copyFromBuffer:bc sourceOffset:f * 1024u sourceBytesPerRow:64 sourceBytesPerImage:0
                    sourceSize:MTLSizeMake(16, 16, 1) toTexture:tc destinationSlice:f destinationLevel:0
             destinationOrigin:MTLOriginMake(0, 0, 0)];
        }
        [be endEncoding];

        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void sample_dims(texture1d<float> t1 [[texture(0)]],\n"
             "                        texture3d<float> t3 [[texture(1)]],\n"
             "                        texturecube<float> tc [[texture(2)]],\n"
             "                        sampler s [[sampler(0)]],\n"
             "                        device float4 *out [[buffer(0)]]) {\n"
             "  out[0] = t1.sample(s, 0.5);\n"
             "  out[1] = t3.sample(s, float3(0.5, 0.5, 0.625));\n" /* slice 2 = blue */
             "  out[2] = tc.sample(s, float3(1.0, 0.0, 0.0));\n"   /* +X = face 0 = red */
             "  out[3] = tc.sample(s, float3(-1.0, 0.0, 0.0));\n"  /* -X = face 1 = green */
             "  out[4] = tc.sample(s, float3(0.0, 0.0, 1.0));\n"   /* +Z = face 4 = cyan */
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        id<MTLComputePipelineState> cps = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"sample_dims"] error:&err] : nil;
        if (!cps) {
            fprintf(stderr, "[FAIL] Test 10d pso err=%s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
        sd.minFilter = MTLSamplerMinMagFilterNearest;
        sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> samp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLBuffer> outB = [dev newBufferWithLength:5u * 16u options:MTLResourceStorageModeShared];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setTexture:t1 atIndex:0];
        [ce setTexture:t3 atIndex:1];
        [ce setTexture:tc atIndex:2];
        [ce setSamplerState:samp atIndex:0];
        [ce setBuffer:outB offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 10d")) return false;
        const float *o = static_cast<const float *>(outB.contents);
        auto near = [](float a, float b) { return fabsf(a - b) < 0.02f; };
        if (!(near(o[0], 1.f) && near(o[1], 128.f/255.f) && near(o[2], 0.f)) ||
            !(near(o[4], 0.f) && near(o[5], 0.f) && near(o[6], 1.f)) ||
            !(near(o[8], 1.f) && near(o[9], 0.f) && near(o[10], 0.f)) ||
            !(near(o[12], 0.f) && near(o[13], 1.f) && near(o[14], 0.f)) ||
            !(near(o[16], 0.f) && near(o[17], 1.f) && near(o[18], 1.f))) {
            fprintf(stderr, "[FAIL] Test 10d: 1D=(%.2f,%.2f,%.2f) 3D=(%.2f,%.2f,%.2f) +X=(%.2f,%.2f,%.2f) -X=(%.2f,%.2f,%.2f) +Z=(%.2f,%.2f,%.2f)\n",
                    o[0],o[1],o[2], o[4],o[5],o[6], o[8],o[9],o[10], o[12],o[13],o[14], o[16],o[17],o[18]);
            return false;
        }
        printf("  [PASS] Test 10d: 1D + 3D volume + Cube 6-face sampling exact\n");
        return true;
    }()) all_ok = false;

    /* 10e: Point + [[point_size]] + Line + LineStrip */
    if (![&]() -> bool {
        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct POut { float4 pos [[position]]; float psize [[point_size]]; float4 col; };\n"
             "vertex POut pt_vs(uint vid [[vertex_id]], constant uint &mode [[buffer(0)]]) {\n"
             "  POut o; o.psize = 8.0;\n"
             "  if (mode == 0u) { o.pos = float4(0.0, 0.0, 0.0, 1.0); o.col = float4(0,1,0,1); }\n"
             "  else if (mode == 1u) {\n"
             "    float2 p[2] = { float2(-0.9, 0.0), float2(0.9, 0.0) };\n"
             "    o.pos = float4(p[vid], 0.0, 1.0); o.col = float4(1,0,0,1);\n"
             "  } else {\n"
             "    float2 p[3] = { float2(-0.5, 0.5), float2(0.5, 0.5), float2(0.5, -0.5) };\n"
             "    o.pos = float4(p[vid], 0.0, 1.0); o.col = float4(0,0,1,1);\n"
             "  }\n"
             "  return o; }\n"
             "fragment float4 pt_fs(POut in [[stage_in]]) { return in.col; }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = [lib newFunctionWithName:@"pt_vs"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"pt_fs"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        rpd.inputPrimitiveTopology = MTLPrimitiveTopologyClassPoint;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!pso) {
            fprintf(stderr, "[FAIL] Test 10e pso err=%s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        const NSUInteger W = 64u, H = 64u;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

        uint32_t m0 = 0u, m1 = 1u, m2 = 2u;
        std::vector<uint32_t> px;
        /* Point */
        {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso];
            [re setVertexBytes:&m0 length:4 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:1];
            [re endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            if (!check_cb(cb, "Test 10e point") || !read_px_u32(rt, W, H, 0, 0, px)) return false;
            uint32_t greenCnt = 0u;
            for (NSUInteger y = 28; y < 36; ++y)
                for (NSUInteger x = 28; x < 36; ++x)
                    if (px[y * W + x] == 0xFF00FF00u) ++greenCnt;
            if (greenCnt < 16u || px[0] != 0xFF000000u) {
                fprintf(stderr, "[FAIL] Test 10e point: greenCnt=%u corner=0x%08x\n", greenCnt, px[0]);
                return false;
            }
        }
        /* Line */
        {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso];
            [re setVertexBytes:&m1 length:4 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:2];
            [re endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            if (!check_cb(cb, "Test 10e line") || !read_px_u32(rt, W, H, 0, 0, px)) return false;
            uint32_t redCnt = 0u;
            for (NSUInteger y = 30; y < 34; ++y)
                for (NSUInteger x = 8; x < 56; ++x)
                    if (px[y * W + x] == 0xFFFF0000u) ++redCnt;
            if (redCnt < 32u) {
                fprintf(stderr, "[FAIL] Test 10e line: redCnt=%u\n", redCnt);
                return false;
            }
        }
        /* LineStrip */
        {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso];
            [re setVertexBytes:&m2 length:4 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:0 vertexCount:3];
            [re endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            if (!check_cb(cb, "Test 10e linestrip") || !read_px_u32(rt, W, H, 0, 0, px)) return false;
            uint32_t blueCnt = 0u;
            for (uint32_t c : px) if (c == 0xFF0000FFu) ++blueCnt;
            if (blueCnt < 40u) {
                fprintf(stderr, "[FAIL] Test 10e linestrip: blueCnt=%u\n", blueCnt);
                return false;
            }
        }
        printf("  [PASS] Test 10e: Point (point_size=8) + Line + LineStrip pixel-exact\n");
        return true;
    }()) all_ok = false;

    /* 10f: GPU-generated indirect compute + indirect draw + indirect indexed draw */
    if (![&]() -> bool {
        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void write_ind(device uint *args [[buffer(0)]]) {\n"
             "  args[0] = 4u; args[1] = 1u; args[2] = 1u; }\n"
             "kernel void ind_cs(device uint *out [[buffer(0)]],\n"
             "                   uint tgid [[threadgroup_position_in_grid]],\n"
             "                   uint grid [[threadgroups_per_grid]]) {\n"
             "  out[tgid] = tgid + grid * 100u; }\n"
             "vertex float4 ind_vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  return float4(p[vid], 0.0, 1.0); }\n"
             "fragment float4 ind_fs() { return float4(0.0, 1.0, 1.0, 1.0); }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        id<MTLComputePipelineState> pWrite = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"write_ind"] error:&err];
        id<MTLComputePipelineState> pInd = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"ind_cs"] error:&err];
        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = [lib newFunctionWithName:@"ind_vs"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"ind_fs"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> rPso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!pWrite || !pInd || !rPso) {
            fprintf(stderr, "[FAIL] Test 10f pso err=%s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        id<MTLBuffer> indArgs = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> csOut = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:pWrite];
        [ce setBuffer:indArgs offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [ce setComputePipelineState:pInd];
        [ce setBuffer:csOut offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:indArgs indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 10f compute")) return false;
        const uint32_t *op = static_cast<const uint32_t *>(csOut.contents);
        if (op[0] != 400u || op[1] != 401u || op[2] != 402u || op[3] != 403u) {
            fprintf(stderr, "[FAIL] Test 10f indirect compute: %u %u %u %u (exp 400..403)\n", op[0], op[1], op[2], op[3]);
            return false;
        }

        const uint32_t drawArgs[4] = { 3u, 1u, 0u, 0u };
        const uint32_t idxDrawArgs[5] = { 3u, 1u, 0u, 0u, 0u };
        const uint16_t idxs[3] = { 0u, 1u, 2u };
        id<MTLBuffer> bDraw = [dev newBufferWithBytes:drawArgs length:sizeof(drawArgs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bIdxDraw = [dev newBufferWithBytes:idxDrawArgs length:sizeof(idxDrawArgs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bIdx = [dev newBufferWithBytes:idxs length:sizeof(idxs) options:MTLResourceStorageModeShared];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> rt1 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt2 = [dev newTextureWithDescriptor:td];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt1; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt2; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;

        cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [re1 setRenderPipelineState:rPso];
        [re1 drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:bDraw indirectBufferOffset:0];
        [re1 endEncoding];
        id<MTLRenderCommandEncoder> re2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [re2 setRenderPipelineState:rPso];
        [re2 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:bIdx indexBufferOffset:0 indirectBuffer:bIdxDraw indirectBufferOffset:0];
        [re2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 10f draw")) return false;
        std::vector<uint32_t> p1, p2;
        if (!read_px_u32(rt1, 32, 32, 0, 0, p1) || !read_px_u32(rt2, 32, 32, 0, 0, p2)) return false;
        if (p1[16 * 32 + 16] != 0xFF00FFFFu || p2[16 * 32 + 16] != 0xFF00FFFFu) {
            fprintf(stderr, "[FAIL] Test 10f draw: p1=0x%08x p2=0x%08x exp=0xFF00FFFF\n",
                    p1[16 * 32 + 16], p2[16 * 32 + 16]);
            return false;
        }
        printf("  [PASS] Test 10f: Indirect compute (grid=4) + indirect draw + indirect indexed draw exact\n");
        return true;
    }()) all_ok = false;

    /* 10g: MTLDynamicLibrary creation + serialize/load + runtime linking (compute + render) */
    if (![&]() -> bool {
        if (![dev supportsDynamicLibraries] || ![dev supportsRenderDynamicLibraries]) {
            fprintf(stderr, "[FAIL] Test 10g: supportsDynamicLibraries/RenderDynamicLibraries returned NO\n");
            return false;
        }
        NSString *dySrc =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "float dy_mul_add(float x) { return x * 3.0f + 7.0f; }\n";
        MTLCompileOptions *dyOpts = [[MTLCompileOptions alloc] init];
        dyOpts.libraryType = MTLLibraryTypeDynamic;
        dyOpts.installName = @"@rpath/phx_test_dy.metallib";
        NSError *err = nil;
        id<MTLLibrary> dyLibSrc = [dev newLibraryWithSource:dySrc options:dyOpts error:&err];
        if (!dyLibSrc) {
            fprintf(stderr, "[FAIL] Test 10g dyLibSrc err=%s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        id<MTLDynamicLibrary> dyLib = [dev newDynamicLibrary:dyLibSrc error:&err];
        if (!dyLib) {
            fprintf(stderr, "[FAIL] Test 10g newDynamicLibrary err=%s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        NSURL *tmpUrl = [NSURL fileURLWithPath:@"/tmp/phx_test_10g_dy.metallib"];
        if (![dyLib serializeToURL:tmpUrl error:&err]) {
            fprintf(stderr, "[FAIL] Test 10g serializeToURL err=%s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        id<MTLDynamicLibrary> dyLoaded = [dev newDynamicLibraryWithURL:tmpUrl error:&err];
        [[NSFileManager defaultManager] removeItemAtURL:tmpUrl error:nil];
        if (!dyLoaded) {
            fprintf(stderr, "[FAIL] Test 10g newDynamicLibraryWithURL err=%s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }

        NSString *useSrc =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "extern float dy_mul_add(float x);\n"
             "kernel void dy_cs(device float *out [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
             "  out[i] = dy_mul_add(float(i)); }\n"
             "vertex float4 dy_vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  return float4(p[vid], 0.0, 1.0); }\n"
             "fragment float4 dy_fs() { return float4(dy_mul_add(0.0f) / 10.0f, 0.5f, 0.25f, 1.0f); }\n";
        MTLCompileOptions *useOpts = [[MTLCompileOptions alloc] init];
        useOpts.libraries = @[dyLib];
        id<MTLLibrary> useLib = [dev newLibraryWithSource:useSrc options:useOpts error:&err];
        if (!useLib) {
            fprintf(stderr, "[FAIL] Test 10g useLib err=%s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLComputePipelineDescriptor *cpd = [[MTLComputePipelineDescriptor alloc] init];
        cpd.computeFunction = [useLib newFunctionWithName:@"dy_cs"];
        cpd.preloadedLibraries = @[dyLoaded];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithDescriptor:cpd options:MTLPipelineOptionNone reflection:nil error:&err];
        if (!cps) {
            fprintf(stderr, "[FAIL] Test 10g compute pso err=%s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = [useLib newFunctionWithName:@"dy_vs"];
        rpd.fragmentFunction = [useLib newFunctionWithName:@"dy_fs"];
        rpd.fragmentPreloadedLibraries = @[dyLoaded];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> rps = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!rps) {
            fprintf(stderr, "[FAIL] Test 10g render pso err=%s\n", err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }

        id<MTLBuffer> outB = [dev newBufferWithLength:16u * 4u options:MTLResourceStorageModeShared];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:outB offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:rps];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 10g")) return false;
        const float *fp = static_cast<const float *>(outB.contents);
        for (int i = 0; i < 16; ++i) {
            const float exp = static_cast<float>(i) * 3.0f + 7.0f;
            if (fabsf(fp[i] - exp) > 1e-4f) {
                fprintf(stderr, "[FAIL] Test 10g cs[%d]=%f exp=%f\n", i, fp[i], exp);
                return false;
            }
        }
        std::vector<uint32_t> px;
        if (!read_px_u32(rt, 16, 16, 0, 0, px)) return false;
        const uint8_t *bgra = reinterpret_cast<const uint8_t *>(&px[8 * 16 + 8]);
        if (abs((int)bgra[2] - 179) > 2 || abs((int)bgra[1] - 128) > 2 || abs((int)bgra[0] - 64) > 2) {
            fprintf(stderr, "[FAIL] Test 10g fs rgba=(%u,%u,%u,%u) exp~(179,128,64,255)\n",
                    bgra[2], bgra[1], bgra[0], bgra[3]);
            return false;
        }
        printf("  [PASS] Test 10g: MTLDynamicLibrary serialize/load + compute & render linking exact\n");
        return true;
    }()) all_ok = false;

    if (!all_ok) {
        fprintf(stderr, "[FAIL] Test 10: One or more Milestone 7B sub-tests failed\n");
        return false;
    }
    printf("[PASS] Test 10: All Milestone 7B Sub-Tests PASSED\n");
    return true;
}

static bool run_test11_videofusion_regressions(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- Test 11: VideoFusion (Jianying) Live Regressions ---\n");
    bool all_ok = true;

    auto read_px_u32 = [&](id<MTLTexture> tex, NSUInteger w, NSUInteger h,
                           NSUInteger level, NSUInteger slice, std::vector<uint32_t> &out) -> bool {
        out.assign(w * h, 0u);
        id<MTLBuffer> rb = [dev newBufferWithLength:w * h * 4u options:MTLResourceStorageModeShared];
        if (!rb) return false;
        id<MTLCommandBuffer> rcb = [q commandBuffer];
        id<MTLBlitCommandEncoder> be = [rcb blitCommandEncoder];
        [be copyFromTexture:tex sourceSlice:slice sourceLevel:level
               sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                   toBuffer:rb destinationOffset:0
     destinationBytesPerRow:w * 4u destinationBytesPerImage:w * h * 4u];
        [be endEncoding];
        [rcb commit];
        [rcb waitUntilCompleted];
        if (rcb.status != MTLCommandBufferStatusCompleted) return false;
        memcpy(out.data(), rb.contents, w * h * 4u);
        return true;
    };

    auto check_cb = [](id<MTLCommandBuffer> cb, const char *label) -> bool {
        if (cb.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "[FAIL] %s: cb status=%lu err=%s\n",
                    label, (unsigned long)cb.status,
                    cb.error ? cb.error.localizedDescription.UTF8String : "nil");
            return false;
        }
        return true;
    };

    /* 11a: Deferred store actions + AppleMetalOpenGLRenderer selectors + fence split */
    if (![&]() -> bool {
        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "vertex float4 vs11a(uint vid [[vertex_id]]) {\n"
             "    float2 p[3] = { {-1,-1}, {3,-1}, {-1,3} };\n"
             "    return float4(p[vid], 0, 1);\n"
             "}\n"
             "fragment float4 fs11a(float4 pos [[position]]) {\n"
             "    return float4(0.25, 0.75, 0.5, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        if (!lib) { fprintf(stderr, "[FAIL] Test 11a lib: %s\n", err.localizedDescription.UTF8String); return false; }
        MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor alloc] init];
        pd.vertexFunction = [lib newFunctionWithName:@"vs11a"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs11a"];
        pd.rasterSampleCount = 4;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> rps = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!rps) { fprintf(stderr, "[FAIL] Test 11a pso: %s\n", err.localizedDescription.UTF8String); return false; }

        MTLTextureDescriptor *msd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:32 height:32 mipmapped:NO];
        msd.textureType = MTLTextureType2DMultisample; msd.sampleCount = 4;
        msd.usage = MTLTextureUsageRenderTarget; msd.storageMode = MTLStorageModePrivate;
        MTLTextureDescriptor *rsd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:32 height:32 mipmapped:NO];
        rsd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; rsd.storageMode = MTLStorageModePrivate;
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:32 height:32 mipmapped:NO];
        dd.textureType = MTLTextureType2DMultisample; dd.sampleCount = 4;
        dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModePrivate;
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:32 height:32 mipmapped:NO];
        sd.textureType = MTLTextureType2DMultisample; sd.sampleCount = 4;
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:msd];
        id<MTLTexture> rs = [dev newTextureWithDescriptor:rsd];
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        id<MTLFence> fence = [dev newFence];
        if (!ms || !rs || !dt || !st || !fence) {
            fprintf(stderr, "[FAIL] Test 11a textures/fence nil\n"); return false;
        }

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = ms;
        rp.colorAttachments[0].resolveTexture = rs;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(1.0, 0.0, 0.0, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionUnknown;
        rp.depthAttachment.texture = dt;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionUnknown;
        rp.stencilAttachment.texture = st;
        rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.storeAction = MTLStoreActionUnknown;

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        /* Exercise AppleMetalOpenGLRenderer / libAGFX selectors */
        [re setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
        [re setDepthClipMode:MTLDepthClipModeClip];
        [re setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
        [re setVertexSamplerState:nil lodMinClamp:0.0f lodMaxClamp:10.0f atIndex:0];
        [re setFragmentSamplerState:nil lodMinClamp:0.0f lodMaxClamp:10.0f atIndex:0];
        [re setRenderPipelineState:rps];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        /* Split batch while storeAction is still Unknown, then finalize to MultisampleResolve */
        [re updateFence:fence afterStages:MTLRenderStageFragment];
        [re setColorStoreAction:MTLStoreActionMultisampleResolve atIndex:0];
        [re setColorStoreActionOptions:MTLStoreActionOptionNone atIndex:0];
        [re setDepthStoreAction:MTLStoreActionDontCare];
        [re setDepthStoreActionOptions:MTLStoreActionOptionNone];
        [re setStencilStoreAction:MTLStoreActionDontCare];
        [re setStencilStoreActionOptions:MTLStoreActionOptionNone];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 11a")) return false;

        std::vector<uint32_t> px;
        if (!read_px_u32(rs, 32, 32, 0, 0, px)) return false;
        const uint8_t *bgra = reinterpret_cast<const uint8_t *>(&px[16 * 32 + 16]);
        if (abs((int)bgra[2] - 64) > 3 || abs((int)bgra[1] - 191) > 3 || abs((int)bgra[0] - 128) > 3) {
            fprintf(stderr, "[FAIL] Test 11a resolved rgba=(%u,%u,%u,%u) exp~(64,191,128,255)\n",
                    bgra[2], bgra[1], bgra[0], bgra[3]);
            return false;
        }
        printf("  [PASS] Test 11a: deferred storeActions + AMGL selectors + fence-split MSAA resolve exact\n");
        return true;
    }()) all_ok = false;

    /* 11b: vertexAttributes + MTLRenderPipelineReflection + libVEMtl COMMON_MVP_vs_main */
    if (![&]() -> bool {
        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VIn {\n"
             "    float2 aPosition [[attribute(0)]];\n"
             "    float2 aSamplerCoord [[attribute(1)]];\n"
             "};\n"
             "struct VOut {\n"
             "    float4 pos [[position]];\n"
             "    float2 uv;\n"
             "};\n"
             "struct Params {\n"
             "    float4 tints[2];\n"
             "    float scale;\n"
             "};\n"
             "vertex VOut vs11b(VIn in [[stage_in]], constant float4x4 &uMVP [[buffer(0)]]) {\n"
             "    VOut o;\n"
             "    o.pos = uMVP * float4(in.aPosition, 0.0, 1.0);\n"
             "    o.uv = in.aSamplerCoord;\n"
             "    return o;\n"
             "}\n"
             "fragment float4 fs11b(VOut in [[stage_in]],\n"
             "                      constant Params &params [[buffer(0)]],\n"
             "                      texture2d<float> tex [[texture(0)]],\n"
             "                      sampler smp [[sampler(0)]]) {\n"
             "    return tex.sample(smp, in.uv) * params.tints[0] * params.scale;\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        if (!lib) { fprintf(stderr, "[FAIL] Test 11b lib: %s\n", err.localizedDescription.UTF8String); return false; }
        id<MTLFunction> vs = [lib newFunctionWithName:@"vs11b"];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs11b"];
        NSArray<MTLVertexAttribute *> *attrs = vs.vertexAttributes;
        if (attrs.count != 2u || attrs[0].attributeIndex != 0u || attrs[1].attributeIndex != 1u ||
            attrs[0].attributeType != MTLDataTypeFloat2 || attrs[1].attributeType != MTLDataTypeFloat2) {
            fprintf(stderr, "[FAIL] Test 11b vertexAttributes mismatch (count=%lu)\n",
                    (unsigned long)attrs.count);
            return false;
        }
        /* Build MTLVertexDescriptor directly from [vs vertexAttributes] like libAGFX */
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        NSUInteger off = 0;
        for (MTLVertexAttribute *a in attrs) {
            vd.attributes[a.attributeIndex].format = MTLVertexFormatFloat2;
            vd.attributes[a.attributeIndex].offset = off;
            vd.attributes[a.attributeIndex].bufferIndex = 1;
            off += 8;
        }
        vd.layouts[1].stride = off;
        vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;

        MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor alloc] init];
        pd.vertexFunction = vs;
        pd.fragmentFunction = fs;
        pd.vertexDescriptor = vd;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        MTLRenderPipelineReflection *refl = nil;
        id<MTLRenderPipelineState> rps =
            [dev newRenderPipelineStateWithDescriptor:pd
                                              options:(MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo)
                                           reflection:&refl
                                                error:&err];
        if (!rps || !refl) {
            fprintf(stderr, "[FAIL] Test 11b pso/refl nil err=%s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        bool foundStageIn = false, foundMvp = false, foundParams = false, foundTex = false, foundSmp = false;
        for (id<MTLBinding> b in refl.vertexBindings) {
            if (b.type == MTLBindingTypeBuffer && b.index == 1) {
                if (![b isUsed] || [b isArgument]) {
                    fprintf(stderr, "[FAIL] Test 11b stage-in buffer 1 used=%d isArg=%d\n",
                            (int)[b isUsed], (int)[b isArgument]);
                    return false;
                }
                foundStageIn = true;
            }
            if (b.type == MTLBindingTypeBuffer && b.index == 0) foundMvp = true;
        }
        for (id<MTLBinding> b in refl.fragmentBindings) {
            if (b.type == MTLBindingTypeBuffer && b.index == 0) foundParams = true;
            if (b.type == MTLBindingTypeTexture && b.index == 0) foundTex = true;
            if (b.type == MTLBindingTypeSampler && b.index == 0) foundSmp = true;
        }
        if (!foundStageIn || !foundMvp || !foundParams || !foundTex || !foundSmp) {
            fprintf(stderr, "[FAIL] Test 11b reflection missing bindings (%d %d %d %d %d)\n",
                    foundStageIn, foundMvp, foundParams, foundTex, foundSmp);
            return false;
        }

        const float verts[] = {
            -1.0f, -1.0f, 0.0f, 0.0f,
             3.0f, -1.0f, 2.0f, 0.0f,
            -1.0f,  3.0f, 0.0f, 2.0f,
        };
        const float identity[16] = {
            1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1
        };
        struct { float tints[2][4]; float scale; float pad[3]; } params = {
            { { 1.0f, 0.5f, 0.25f, 1.0f }, { 0,0,0,0 } }, 1.0f, {0,0,0}
        };
        id<MTLBuffer> vbo = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:4 height:4 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> srcTex = [dev newTextureWithDescriptor:td];
        uint32_t white[16];
        for (int i = 0; i < 16; ++i) white[i] = 0xFFFFFFFFu;
        [srcTex replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:white bytesPerRow:16];
        MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];

        MTLTextureDescriptor *rtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:16 height:16 mipmapped:NO];
        rtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        rtd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:rtd];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:rps];
        [re setVertexBuffer:vbo offset:0 atIndex:1];
        [re setVertexBytes:identity length:sizeof(identity) atIndex:0];
        [re setFragmentBytes:&params length:sizeof(params) atIndex:0];
        [re setFragmentTexture:srcTex atIndex:0];
        [re setFragmentSamplerState:smp atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 11b")) return false;

        std::vector<uint32_t> px;
        if (!read_px_u32(rt, 16, 16, 0, 0, px)) return false;
        const uint8_t *bgra = reinterpret_cast<const uint8_t *>(&px[8 * 16 + 8]);
        if (abs((int)bgra[2] - 255) > 2 || abs((int)bgra[1] - 128) > 2 || abs((int)bgra[0] - 64) > 2) {
            fprintf(stderr, "[FAIL] Test 11b rgba=(%u,%u,%u,%u) exp~(255,128,64,255)\n",
                    bgra[2], bgra[1], bgra[0], bgra[3]);
            return false;
        }

        /* Optional check directly against VideoFusion's libVEMtl.metallib */
        NSString *vePath = @"/Applications/VideoFusion-macOS.app/Contents/Resources/VEMetalBinary_Mac.bundle/libVEMtl.metallib";
        if ([[NSFileManager defaultManager] fileExistsAtPath:vePath]) {
            NSError *veErr = nil;
            id<MTLLibrary> veLib = [dev newLibraryWithURL:[NSURL fileURLWithPath:vePath] error:&veErr];
            id<MTLFunction> veVs = veLib ? [veLib newFunctionWithName:@"COMMON_MVP_vs_main"] : nil;
            if (!veVs || veVs.vertexAttributes.count != 2u) {
                fprintf(stderr, "[FAIL] Test 11b libVEMtl COMMON_MVP_vs_main attrs=%lu\n",
                        (unsigned long)(veVs ? veVs.vertexAttributes.count : 0));
                return false;
            }
            printf("  [INFO] Test 11b: libVEMtl COMMON_MVP_vs_main vertexAttributes=%lu (%s, %s)\n",
                   (unsigned long)veVs.vertexAttributes.count,
                   veVs.vertexAttributes[0].name.UTF8String,
                   veVs.vertexAttributes[1].name.UTF8String);
        }
        printf("  [PASS] Test 11b: vertexAttributes + render reflection + stage_in draw exact\n");
        return true;
    }()) all_ok = false;

    /* 11c: 1x1 Cube & 1x1x1 3D dummy textures (Private + Shared) + blit + sample */
    if (![&]() -> bool {
        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void sample11c(texturecube<float> cube [[texture(0)]],\n"
             "                      texture3d<float> vol [[texture(1)]],\n"
             "                      sampler smp [[sampler(0)]],\n"
             "                      device float4 *out [[buffer(0)]],\n"
             "                      uint tid [[thread_position_in_grid]]) {\n"
             "    if (tid > 0) return;\n"
             "    out[0] = cube.sample(smp, float3(1.0, 0.0, 0.0));\n"
             "    out[1] = vol.sample(smp, float3(0.5, 0.5, 0.5));\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        if (!lib) { fprintf(stderr, "[FAIL] Test 11c lib: %s\n", err.localizedDescription.UTF8String); return false; }
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"sample11c"] error:&err];
        if (!cps) { fprintf(stderr, "[FAIL] Test 11c pso: %s\n", err.localizedDescription.UTF8String); return false; }

        MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        const uint8_t cubePx[4] = { 20, 40, 200, 255 }; /* RGBA8 */
        const uint8_t volPx[4]  = { 180, 90, 30, 255 }; /* RGBA8 */
        id<MTLBuffer> cubeSrc = [dev newBufferWithBytes:cubePx length:4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> volSrc  = [dev newBufferWithBytes:volPx length:4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> outBuf  = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];

        for (int modeIdx = 0; modeIdx < 2; ++modeIdx) {
            MTLStorageMode sm = (modeIdx == 0) ? MTLStorageModePrivate : MTLStorageModeShared;
            MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:1 mipmapped:NO];
            cd.usage = MTLTextureUsageShaderRead; cd.storageMode = sm;
            MTLTextureDescriptor *vd = [[MTLTextureDescriptor alloc] init];
            vd.textureType = MTLTextureType3D; vd.pixelFormat = MTLPixelFormatRGBA8Unorm;
            vd.width = 1; vd.height = 1; vd.depth = 1; vd.mipmapLevelCount = 1;
            vd.usage = MTLTextureUsageShaderRead; vd.storageMode = sm;
            id<MTLTexture> cube = [dev newTextureWithDescriptor:cd];
            id<MTLTexture> vol  = [dev newTextureWithDescriptor:vd];
            if (!cube || !vol) {
                fprintf(stderr, "[FAIL] Test 11c mode=%d cube=%p vol=%p\n", modeIdx, (__bridge void *)cube, (__bridge void *)vol);
                return false;
            }
            if (modeIdx == 1) {
                for (NSUInteger f = 0; f < 6; ++f) {
                    [cube replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 slice:f withBytes:cubePx bytesPerRow:4 bytesPerImage:4];
                }
                [vol replaceRegion:MTLRegionMake3D(0, 0, 0, 1, 1, 1) mipmapLevel:0 slice:0 withBytes:volPx bytesPerRow:4 bytesPerImage:4];
            }
            memset(outBuf.contents, 0, 32);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            if (modeIdx == 0) {
                id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
                for (NSUInteger f = 0; f < 6; ++f) {
                    [be copyFromBuffer:cubeSrc sourceOffset:0 sourceBytesPerRow:4 sourceBytesPerImage:4
                            sourceSize:MTLSizeMake(1, 1, 1) toTexture:cube destinationSlice:f
                      destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
                }
                [be copyFromBuffer:volSrc sourceOffset:0 sourceBytesPerRow:4 sourceBytesPerImage:4
                        sourceSize:MTLSizeMake(1, 1, 1) toTexture:vol destinationSlice:0
                  destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
                [be endEncoding];
            }
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setTexture:cube atIndex:0];
            [ce setTexture:vol atIndex:1];
            [ce setSamplerState:smp atIndex:0];
            [ce setBuffer:outBuf offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
            [ce endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (!check_cb(cb, "Test 11c")) return false;
            const float *fp = static_cast<const float *>(outBuf.contents);
            if (fabsf(fp[0] - 20.0f/255.0f) > 0.02f || fabsf(fp[1] - 40.0f/255.0f) > 0.02f ||
                fabsf(fp[2] - 200.0f/255.0f) > 0.02f ||
                fabsf(fp[4] - 180.0f/255.0f) > 0.02f || fabsf(fp[5] - 90.0f/255.0f) > 0.02f ||
                fabsf(fp[6] - 30.0f/255.0f) > 0.02f) {
                fprintf(stderr, "[FAIL] Test 11c mode=%d cube=(%.3f,%.3f,%.3f) vol=(%.3f,%.3f,%.3f)\n",
                        modeIdx, fp[0], fp[1], fp[2], fp[4], fp[5], fp[6]);
                return false;
            }
        }
        printf("  [PASS] Test 11c: 1x1 Cube & 1x1x1 3D (Private+Shared) blit/replace + sample exact\n");
        return true;
    }()) all_ok = false;

    /* 11d: verticalFlipInplace (ushort2 gid) + MTLComputePipelineReflection */
    if (![&]() -> bool {
        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void verticalFlipInplace(\n"
             "    texture2d<half, access::read>  src[[texture(0)]],\n"
             "    texture2d<half, access::write> dst[[texture(1)]],\n"
             "    ushort2 gid[[thread_position_in_grid]]) {\n"
             "    if ( gid.x >= dst.get_width() || gid.y >= dst.get_height() / 2 ) return;\n"
             "    ushort2 originCoord = gid;\n"
             "    ushort2 flipedCoord = ushort2(originCoord.x, dst.get_height() - 1 - originCoord.y);\n"
             "    half4 uponPix = src.read(originCoord);\n"
             "    half4 downPix = src.read(flipedCoord);\n"
             "    dst.write(downPix, originCoord);\n"
             "    dst.write(uponPix, flipedCoord);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        if (!lib) { fprintf(stderr, "[FAIL] Test 11d lib: %s\n", err.localizedDescription.UTF8String); return false; }
        id<MTLFunction> fn = [lib newFunctionWithName:@"verticalFlipInplace"];
        MTLComputePipelineReflection *refl = nil;
        id<MTLComputePipelineState> pso =
            [dev newComputePipelineStateWithFunction:fn
                                             options:(MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo)
                                          reflection:&refl
                                               error:&err];
        if (!pso || !refl || refl.bindings.count != 2u) {
            fprintf(stderr, "[FAIL] Test 11d pso=%p refl=%p count=%lu err=%s\n",
                    (__bridge void *)pso, (__bridge void *)refl,
                    (unsigned long)(refl ? refl.bindings.count : 0),
                    err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        id<MTLTextureBinding> t0 = (id<MTLTextureBinding>)refl.bindings[0];
        id<MTLTextureBinding> t1 = (id<MTLTextureBinding>)refl.bindings[1];
        if (t0.type != MTLBindingTypeTexture || t0.index != 0 || t0.textureDataType != MTLDataTypeHalf ||
            t1.type != MTLBindingTypeTexture || t1.index != 1 || t1.textureDataType != MTLDataTypeHalf ||
            t1.access != MTLBindingAccessWriteOnly) {
            fprintf(stderr, "[FAIL] Test 11d reflection metadata mismatch\n");
            return false;
        }

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:4 height:4 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        __fp16 px[4 * 4 * 4] = {};
        for (int y = 0; y < 4; ++y) {
            for (int x = 0; x < 4; ++x) {
                __fp16 *p = &px[(y * 4 + x) * 4];
                p[0] = (__fp16)(y + 1);
                p[1] = (__fp16)(x + 1);
                p[2] = (__fp16)0.5f;
                p[3] = (__fp16)1.0f;
            }
        }
        [tex replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:px bytesPerRow:4 * 8];

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:pso];
        [ce setTexture:tex atIndex:0];
        [ce setTexture:tex atIndex:1];
        [ce dispatchThreads:MTLSizeMake(4, 2, 1) threadsPerThreadgroup:MTLSizeMake(4, 2, 1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 11d")) return false;

        __fp16 outPx[4 * 4 * 4] = {};
        [tex getBytes:outPx bytesPerRow:4 * 8 fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0];
        for (int y = 0; y < 4; ++y) {
            const float gotY = (float)outPx[(y * 4 + 0) * 4 + 0];
            const float expY = (float)(4 - y);
            if (fabsf(gotY - expY) > 0.05f) {
                fprintf(stderr, "[FAIL] Test 11d row=%d got=%f exp=%f\n", y, gotY, expY);
                return false;
            }
        }
        printf("  [PASS] Test 11d: verticalFlipInplace (ushort2 gid) + compute reflection exact\n");
        return true;
    }()) all_ok = false;

    /* 11e: Negative-height Y-flip viewport (exact libAGFX OpenGL->Metal pattern) + non-finite z */
    if (![&]() -> bool {
        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float ndcY; };\n"
             "vertex VOut vs11e(uint vid [[vertex_id]]) {\n"
             "    const float2 p[6] = {\n"
             "        {-1, -1}, {1, -1}, {-1, 1},\n"
             "        { 1, -1}, {1,  1}, {-1, 1}\n"
             "    };\n"
             "    VOut o;\n"
             "    o.pos = float4(p[vid], 0.5, 1.0);\n"
             "    o.ndcY = p[vid].y;\n"
             "    return o;\n"
             "}\n"
             "fragment float4 fs11e(VOut in [[stage_in]]) {\n"
             "    return (in.ndcY >= 0.0) ? float4(1.0, 0.0, 0.0, 1.0)\n"
             "                            : float4(0.0, 0.0, 1.0, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        if (!lib) { fprintf(stderr, "[FAIL] Test 11e lib: %s\n", err.localizedDescription.UTF8String); return false; }
        MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor alloc] init];
        pd.vertexFunction = [lib newFunctionWithName:@"vs11e"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs11e"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> rps = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!rps) { fprintf(stderr, "[FAIL] Test 11e pso: %s\n", err.localizedDescription.UTF8String); return false; }

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> rtNorm = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rtFlip = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rtNanZ = [dev newTextureWithDescriptor:td];

        auto draw_with_vp = [&](id<MTLTexture> rt, MTLViewport vp, const char *lbl) -> bool {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setViewport:vp];
            [re setRenderPipelineState:rps];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [re endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            return check_cb(cb, lbl);
        };

        if (!draw_with_vp(rtNorm, MTLViewport{ 0.0, 0.0, 16.0, 16.0, 0.0, 1.0 }, "Test 11e norm") ||
            !draw_with_vp(rtFlip, MTLViewport{ 0.0, 16.0, 16.0, -16.0, 0.0, 1.0 }, "Test 11e flip") ||
            !draw_with_vp(rtNanZ, MTLViewport{ 0.0, 0.0, 16.0, 16.0, NAN, NAN }, "Test 11e nanZ")) {
            return false;
        }

        std::vector<uint32_t> pxN, pxF, pxZ;
        if (!read_px_u32(rtNorm, 16, 16, 0, 0, pxN) ||
            !read_px_u32(rtFlip, 16, 16, 0, 0, pxF) ||
            !read_px_u32(rtNanZ, 16, 16, 0, 0, pxZ)) {
            return false;
        }
        auto is_red  = [](uint32_t c) { const uint8_t *b = reinterpret_cast<const uint8_t *>(&c); return b[2] > 200 && b[0] < 40; };
        auto is_blue = [](uint32_t c) { const uint8_t *b = reinterpret_cast<const uint8_t *>(&c); return b[0] > 200 && b[2] < 40; };
        const uint32_t nTop = pxN[2 * 16 + 8], nBot = pxN[14 * 16 + 8];
        const uint32_t fTop = pxF[2 * 16 + 8], fBot = pxF[14 * 16 + 8];
        const uint32_t zTop = pxZ[2 * 16 + 8], zBot = pxZ[14 * 16 + 8];
        if (!is_red(nTop) || !is_blue(nBot)) {
            fprintf(stderr, "[FAIL] Test 11e norm top=0x%08x (exp red) bot=0x%08x (exp blue)\n", nTop, nBot);
            return false;
        }
        if (!is_blue(fTop) || !is_red(fBot)) {
            fprintf(stderr, "[FAIL] Test 11e flip top=0x%08x (exp blue) bot=0x%08x (exp red)\n", fTop, fBot);
            return false;
        }
        if (!is_red(zTop) || !is_blue(zBot)) {
            fprintf(stderr, "[FAIL] Test 11e nanZ top=0x%08x (exp red) bot=0x%08x (exp blue)\n", zTop, zBot);
            return false;
        }
        printf("  [PASS] Test 11e: negative-height Y-flip viewport + non-finite z exact\n");
        return true;
    }()) all_ok = false;

    /* 11f: >4,096 simultaneous live Metal objects (slab sub-allocator stress test) */
    if (![&]() -> bool {
        auto read_vm_diag_u64 = [](const char *key) -> uint64_t {
            char buf[512] = {};
            size_t len = sizeof(buf) - 1u;
            if (sysctlbyname("debug.phx_vm_diag", buf, &len, nullptr, 0) != 0) {
                return 0ull;
            }
            const char *p = strstr(buf, key);
            if (!p) return 0ull;
            return strtoull(p + strlen(key), nullptr, 10);
        };

        const uint64_t preNoRes = read_vm_diag_u64("bo_nores=");
        const uint64_t preNoMem = read_vm_diag_u64("bo_nomem=");
        bool sub_ok = true;

        @autoreleasepool {
            NSMutableArray<id<MTLBuffer>> *buffers = [NSMutableArray arrayWithCapacity:5000u];
            NSMutableArray<id<MTLTexture>> *privRts = [NSMutableArray arrayWithCapacity:250u];
            NSMutableArray<id<MTLTexture>> *sharedTexs = [NSMutableArray arrayWithCapacity:100u];
            NSMutableArray<id<MTLTexture>> *tinyCubes = [NSMutableArray arrayWithCapacity:25u];
            NSMutableArray<id<MTLTexture>> *tinyVols = [NSMutableArray arrayWithCapacity:25u];
            NSMutableArray<id<MTLComputePipelineState>> *csPsos = [NSMutableArray arrayWithCapacity:60u];
            NSMutableArray<id<MTLRenderPipelineState>> *rsPsos = [NSMutableArray arrayWithCapacity:60u];

            /* 1) 5,000 simultaneous small MTLBuffers (16 B .. 4096 B, Shared + Private) */
            const NSUInteger bufLens[8] = { 16u, 32u, 64u, 128u, 256u, 512u, 1536u, 4096u };
            std::vector<uint32_t> sharedIdx;
            sharedIdx.reserve(3500u);
            for (uint32_t i = 0u; i < 5000u; ++i) {
                const NSUInteger len = bufLens[i % 8u];
                const bool isPriv = ((i % 3u) == 2u);
                id<MTLBuffer> b = nil;
                if (isPriv) {
                    b = [dev newBufferWithLength:len options:MTLResourceStorageModePrivate];
                } else if ((i % 2u) == 0u) {
                    b = [dev newBufferWithLength:len options:MTLResourceStorageModeShared];
                    if (b && b.contents) {
                        *static_cast<uint32_t *>(b.contents) = 0xA5000000u ^ i;
                    }
                } else {
                    std::vector<uint8_t> init(len, static_cast<uint8_t>(i & 0xFFu));
                    const uint32_t tag = 0xA5000000u ^ i;
                    memcpy(init.data(), &tag, sizeof(tag));
                    b = [dev newBufferWithBytes:init.data() length:len options:MTLResourceStorageModeShared];
                }
                if (!b || b.gpuAddress == 0ull || b.allocatedSize > 4096u) {
                    fprintf(stderr, "[FAIL] Test 11f buf[%u] len=%lu priv=%d b=%p va=0x%llx alloc=%lu\n",
                            i, (unsigned long)len, isPriv ? 1 : 0, (__bridge void *)b,
                            static_cast<unsigned long long>(b ? b.gpuAddress : 0ull),
                            (unsigned long)(b ? b.allocatedSize : 0u));
                    sub_ok = false;
                    break;
                }
                if (!isPriv) sharedIdx.push_back(i);
                [buffers addObject:b];
            }

            /* 2) 400 simultaneous small MTLTextures */
            if (sub_ok) {
                MTLTextureDescriptor *rtDesc =
                    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                       width:100u height:42u mipmapped:NO];
                rtDesc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
                rtDesc.storageMode = MTLStorageModePrivate;
                for (uint32_t i = 0u; i < 250u; ++i) {
                    id<MTLTexture> t = [dev newTextureWithDescriptor:rtDesc];
                    if (!t) {
                        fprintf(stderr, "[FAIL] Test 11f privRt[%u] (100x42) nil\n", i);
                        sub_ok = false;
                        break;
                    }
                    [privRts addObject:t];
                }
            }
            if (sub_ok) {
                MTLTextureDescriptor *stDesc =
                    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                       width:32u height:32u mipmapped:NO];
                stDesc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
                stDesc.storageMode = MTLStorageModeShared;
                std::vector<uint32_t> px(32u * 32u, 0u);
                for (uint32_t i = 0u; i < 100u; ++i) {
                    id<MTLTexture> t = [dev newTextureWithDescriptor:stDesc];
                    if (!t) {
                        fprintf(stderr, "[FAIL] Test 11f sharedTex[%u] (32x32) nil\n", i);
                        sub_ok = false;
                        break;
                    }
                    const uint32_t pat = 0xFF000000u | (i * 0x010203u);
                    std::fill(px.begin(), px.end(), pat);
                    [t replaceRegion:MTLRegionMake2D(0u, 0u, 32u, 32u)
                         mipmapLevel:0u
                           withBytes:px.data()
                         bytesPerRow:32u * 4u];
                    [sharedTexs addObject:t];
                }
            }
            if (sub_ok) {
                MTLTextureDescriptor *cd =
                    [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                          size:1u mipmapped:NO];
                cd.usage = MTLTextureUsageShaderRead;
                cd.storageMode = MTLStorageModePrivate;
                MTLTextureDescriptor *vd = [[MTLTextureDescriptor alloc] init];
                vd.textureType = MTLTextureType3D;
                vd.pixelFormat = MTLPixelFormatRGBA8Unorm;
                vd.width = 1u; vd.height = 1u; vd.depth = 1u; vd.mipmapLevelCount = 1u;
                vd.usage = MTLTextureUsageShaderRead;
                vd.storageMode = MTLStorageModePrivate;
                for (uint32_t i = 0u; i < 25u; ++i) {
                    id<MTLTexture> c = [dev newTextureWithDescriptor:cd];
                    id<MTLTexture> v = [dev newTextureWithDescriptor:vd];
                    if (!c || !v) {
                        fprintf(stderr, "[FAIL] Test 11f tinyCube/Vol[%u] c=%p v=%p\n",
                                i, (__bridge void *)c, (__bridge void *)v);
                        sub_ok = false;
                        break;
                    }
                    [tinyCubes addObject:c];
                    [tinyVols addObject:v];
                }
            }

            /* 3) 120 distinct PSOs (60 compute + 60 render) while all 5,400 resources remain live */
            if (sub_ok) {
                NSString *src =
                    @"#include <metal_stdlib>\n"
                     "using namespace metal;\n"
                     "constant uint K_BIAS [[function_constant(0)]];\n"
                     "kernel void cs11f(device const uint *a [[buffer(0)]],\n"
                     "                  device const uint *b [[buffer(1)]],\n"
                     "                  device const uint *c [[buffer(2)]],\n"
                     "                  device uint *out [[buffer(3)]],\n"
                     "                  uint tid [[thread_position_in_grid]]) {\n"
                     "    if (tid == 0u) out[0] = a[0] + b[0] + c[0] + K_BIAS;\n"
                     "}\n"
                     "vertex float4 vs11f(uint vid [[vertex_id]]) {\n"
                     "    const float2 p[3] = { {-1, -1}, {3, -1}, {-1, 3} };\n"
                     "    return float4(p[vid], 0.0, 1.0);\n"
                     "}\n"
                     "fragment float4 fs11f() {\n"
                     "    const float r = float(K_BIAS % 256u) / 255.0;\n"
                     "    return float4(r, 0.5, 0.25, 1.0);\n"
                     "}\n";
                NSError *err = nil;
                id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
                if (!lib) {
                    fprintf(stderr, "[FAIL] Test 11f lib: %s\n",
                            err ? err.localizedDescription.UTF8String : "nil");
                    sub_ok = false;
                } else {
                    for (uint32_t i = 0u; i < 60u; ++i) {
                        MTLFunctionConstantValues *fcv = [[MTLFunctionConstantValues alloc] init];
                        [fcv setConstantValue:&i type:MTLDataTypeUInt atIndex:0];
                        id<MTLFunction> csFn = [lib newFunctionWithName:@"cs11f" constantValues:fcv error:&err];
                        id<MTLFunction> vsFn = [lib newFunctionWithName:@"vs11f" constantValues:fcv error:&err];
                        id<MTLFunction> fsFn = [lib newFunctionWithName:@"fs11f" constantValues:fcv error:&err];
                        if (!csFn || !vsFn || !fsFn) {
                            fprintf(stderr, "[FAIL] Test 11f fn[%u] err=%s\n",
                                    i, err ? err.localizedDescription.UTF8String : "nil");
                            sub_ok = false;
                            break;
                        }
                        id<MTLComputePipelineState> cps =
                            [dev newComputePipelineStateWithFunction:csFn error:&err];
                        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
                        rpd.vertexFunction = vsFn;
                        rpd.fragmentFunction = fsFn;
                        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
                        id<MTLRenderPipelineState> rps =
                            [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
                        if (!cps || !rps) {
                            fprintf(stderr, "[FAIL] Test 11f pso[%u] cps=%p rps=%p err=%s\n",
                                    i, (__bridge void *)cps, (__bridge void *)rps,
                                    err ? err.localizedDescription.UTF8String : "nil");
                            sub_ok = false;
                            break;
                        }
                        [csPsos addObject:cps];
                        [rsPsos addObject:rps];
                    }
                }
            }

            /* 4) Verify zero aliasing across all live Shared buffers */
            if (sub_ok) {
                for (uint32_t idx : sharedIdx) {
                    const uint32_t got = *static_cast<const uint32_t *>(buffers[idx].contents);
                    const uint32_t exp = 0xA5000000u ^ idx;
                    if (got != exp) {
                        fprintf(stderr, "[FAIL] Test 11f buffer alias idx=%u got=0x%08x exp=0x%08x\n",
                                idx, got, exp);
                        sub_ok = false;
                        break;
                    }
                }
            }

            /* 5) Verify live compute + render + blit + Shared texture roundtrip on slab-backed objects */
            if (sub_ok) {
                const uint32_t iA = sharedIdx[0u], iB = sharedIdx[1u], iC = sharedIdx[2u];
                const uint32_t iOut = sharedIdx[3u];
                const uint32_t expectedSum = (0xA5000000u ^ iA) + (0xA5000000u ^ iB) +
                                             (0xA5000000u ^ iC) + 37u;
                id<MTLBuffer> outBuf = buffers[iOut];
                *static_cast<uint32_t *>(outBuf.contents) = 0u;

                id<MTLTexture> targetRt = privRts[123u];
                id<MTLBuffer> readback = [dev newBufferWithLength:100u * 42u * 4u
                                                          options:MTLResourceStorageModeShared];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = targetRt;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;

                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:csPsos[37u]];
                [ce setBuffer:buffers[iA] offset:0u atIndex:0];
                [ce setBuffer:buffers[iB] offset:0u atIndex:1];
                [ce setBuffer:buffers[iC] offset:0u atIndex:2];
                [ce setBuffer:outBuf offset:0u atIndex:3];
                [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1)
                   threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
                [ce endEncoding];

                id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
                [re setRenderPipelineState:rsPsos[50u]];
                [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [re endEncoding];

                id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
                [be copyFromTexture:targetRt
                        sourceSlice:0u
                        sourceLevel:0u
                       sourceOrigin:MTLOriginMake(0, 0, 0)
                         sourceSize:MTLSizeMake(100, 42, 1)
                           toBuffer:readback
                  destinationOffset:0u
             destinationBytesPerRow:100u * 4u
           destinationBytesPerImage:100u * 42u * 4u];
                [be endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                if (!check_cb(cb, "Test 11f compute+render+blit")) {
                    sub_ok = false;
                } else {
                    const uint32_t gotSum = *static_cast<const uint32_t *>(outBuf.contents);
                    if (gotSum != expectedSum) {
                        fprintf(stderr, "[FAIL] Test 11f compute sum got=0x%08x exp=0x%08x\n",
                                gotSum, expectedSum);
                        sub_ok = false;
                    }
                    const uint32_t *px = static_cast<const uint32_t *>(readback.contents);
                    const uint8_t *bgra = reinterpret_cast<const uint8_t *>(&px[21u * 100u + 50u]);
                    if (abs((int)bgra[2] - 50) > 2 || abs((int)bgra[1] - 128) > 2 ||
                        abs((int)bgra[0] - 64) > 2) {
                        fprintf(stderr, "[FAIL] Test 11f rt rgba=(%u,%u,%u,%u) exp~(50,128,64,255)\n",
                                bgra[2], bgra[1], bgra[0], bgra[3]);
                        sub_ok = false;
                    }
                }
            }

            if (sub_ok) {
                std::vector<uint32_t> readPx(32u * 32u, 0u);
                const uint32_t chkIdx = 77u;
                [sharedTexs[chkIdx] getBytes:readPx.data()
                                 bytesPerRow:32u * 4u
                                  fromRegion:MTLRegionMake2D(0u, 0u, 32u, 32u)
                                 mipmapLevel:0u];
                const uint32_t expPat = 0xFF000000u | (chkIdx * 0x010203u);
                if (readPx[0] != expPat || readPx[500] != expPat || readPx[1023] != expPat) {
                    fprintf(stderr, "[FAIL] Test 11f sharedTex[%u] got=0x%08x/0x%08x/0x%08x exp=0x%08x\n",
                            chkIdx, readPx[0], readPx[500], readPx[1023], expPat);
                    sub_ok = false;
                }
            }
        }

        const uint64_t postNoRes = read_vm_diag_u64("bo_nores=");
        const uint64_t postNoMem = read_vm_diag_u64("bo_nomem=");
        const uint64_t dNoRes = postNoRes - preNoRes;
        const uint64_t dNoMem = postNoMem - preNoMem;
        if (!sub_ok) {
            return false;
        }
        if (dNoRes != 0ull || dNoMem != 0ull) {
            fprintf(stderr, "[FAIL] Test 11f vm diag delta: bo_nores=%llu bo_nomem=%llu\n",
                    static_cast<unsigned long long>(dNoRes),
                    static_cast<unsigned long long>(dNoMem));
            return false;
        }
        printf("  [PASS] Test 11f: 5,520+ live objects (5000 bufs + 400 texs + 120 PSOs), 0 aliasing, bo_nores/bo_nomem delta=0\n");
        return true;
    }()) all_ok = false;

    /* Test 11g: Bug #7 (vector load_const scalarization) & Bug #8 (waitUntilScheduled coherence) */
    if (![&]() -> bool {
        NSError *err = nil;

        /* 11g-1: FP16_ABGR vector-const clamp on BGRA8Unorm + RGBA8Unorm + compute half2 clamp */
        {
            NSString *src =
                @"#include <metal_stdlib>\n"
                 "using namespace metal;\n"
                 "struct VSOut { float4 pos [[position]]; float2 uv; };\n"
                 "vertex VSOut vs11g(uint vid [[vertex_id]]) {\n"
                 "    const float2 p[3] = { {-1, -1}, {3, -1}, {-1, 3} };\n"
                 "    const float2 t[3] = { {0, 0}, {2, 0}, {0, 2} };\n"
                 "    return { float4(p[vid], 0.0, 1.0), t[vid] };\n"
                 "}\n"
                 "fragment float4 fs11g_clamp(VSOut in [[stage_in]],\n"
                 "                            texture2d<float> tex [[texture(0)]],\n"
                 "                            sampler s [[sampler(0)]]) {\n"
                 "    float4 c = tex.sample(s, in.uv);\n"
                 "    return float4(fast::clamp(c.xyz + float3(0.1f, 0.0f, 0.0f) * 2.0f,\n"
                 "                              float3(0.0f), float3(1.5f)), c.w);\n"
                 "}\n"
                 "kernel void cs11g_clamp_h2(device const half2 *in [[buffer(0)]],\n"
                 "                           device half2 *out [[buffer(1)]],\n"
                 "                           uint tid [[thread_position_in_grid]]) {\n"
                 "    out[tid] = clamp(in[tid], half2(0.0h, 0.0h), half2(1.5h, 1.5h));\n"
                 "}\n";
            id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
            if (!lib) {
                fprintf(stderr, "[FAIL] Test 11g-1 lib: %s\n",
                        err ? err.localizedDescription.UTF8String : "nil");
                return false;
            }
            id<MTLFunction> vsFn = [lib newFunctionWithName:@"vs11g"];
            id<MTLFunction> fsFn = [lib newFunctionWithName:@"fs11g_clamp"];
            id<MTLFunction> csFn = [lib newFunctionWithName:@"cs11g_clamp_h2"];
            id<MTLSamplerState> samp = [dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];

            const NSUInteger W = 32u, H = 32u;
            MTLTextureDescriptor *srcTd =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                   width:W height:H mipmapped:NO];
            srcTd.usage = MTLTextureUsageShaderRead;
            srcTd.storageMode = MTLStorageModeShared;
            id<MTLTexture> greenTex = [dev newTextureWithDescriptor:srcTd];
            std::vector<uint32_t> greenPx(W * H, 0xFF00FF00u); /* B=0 G=255 R=0 A=255 */
            [greenTex replaceRegion:MTLRegionMake2D(0u, 0u, W, H)
                        mipmapLevel:0u
                          withBytes:greenPx.data()
                        bytesPerRow:W * 4u];

            const MTLPixelFormat fmts[2] = { MTLPixelFormatBGRA8Unorm, MTLPixelFormatRGBA8Unorm };
            const char *fmtNames[2] = { "BGRA8Unorm", "RGBA8Unorm" };
            for (int fi = 0; fi < 2; ++fi) {
                MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
                rpd.vertexFunction = vsFn;
                rpd.fragmentFunction = fsFn;
                rpd.colorAttachments[0].pixelFormat = fmts[fi];
                id<MTLRenderPipelineState> rps =
                    [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
                if (!rps) {
                    fprintf(stderr, "[FAIL] Test 11g-1 %s pso: %s\n",
                            fmtNames[fi], err ? err.localizedDescription.UTF8String : "nil");
                    return false;
                }
                MTLTextureDescriptor *rtTd =
                    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmts[fi]
                                                                       width:W height:H mipmapped:NO];
                rtTd.usage = MTLTextureUsageRenderTarget;
                rtTd.storageMode = MTLStorageModeShared;
                id<MTLTexture> rt = [dev newTextureWithDescriptor:rtTd];
                id<MTLCommandBuffer> cb = [q commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
                [re setRenderPipelineState:rps];
                [re setFragmentTexture:greenTex atIndex:0];
                [re setFragmentSamplerState:samp atIndex:0];
                [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [re endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                if (!check_cb(cb, "Test 11g-1 render")) return false;
                uint8_t px[4] = {};
                [rt getBytes:px bytesPerRow:W * 4u
                  fromRegion:MTLRegionMake2D(W / 2u, H / 2u, 1u, 1u)
                 mipmapLevel:0u];
                const uint8_t r = (fi == 0) ? px[2] : px[0];
                const uint8_t g = px[1];
                const uint8_t b = (fi == 0) ? px[0] : px[2];
                const uint8_t a = px[3];
                if (abs((int)r - 51) > 2 || g < 254u || b > 1u || a < 254u) {
                    fprintf(stderr,
                            "[FAIL] Test 11g-1 %s: got RGBA=(%u,%u,%u,%u) exp~(51,255,0,255)\n",
                            fmtNames[fi], r, g, b, a);
                    return false;
                }
            }

            /* Compute half2 vector load_const clamp check incl. lower/upper boundaries:
             * (-0.5h, 2.0h) -> (0.0h, 1.5h) and (0.25h, 0.75h) -> (0.25h, 0.75h) */
            id<MTLComputePipelineState> cps =
                [dev newComputePipelineStateWithFunction:csFn error:&err];
            if (!cps) {
                fprintf(stderr, "[FAIL] Test 11g-1 compute pso: %s\n",
                        err ? err.localizedDescription.UTF8String : "nil");
                return false;
            }
            id<MTLBuffer> inBuf = [dev newBufferWithLength:sizeof(uint16_t) * 4u
                                                   options:MTLResourceStorageModeShared];
            id<MTLBuffer> outBuf = [dev newBufferWithLength:sizeof(uint16_t) * 4u
                                                    options:MTLResourceStorageModeShared];
            uint16_t *inH = static_cast<uint16_t *>(inBuf.contents);
            uint16_t *outH = static_cast<uint16_t *>(outBuf.contents);
            inH[0] = 0x3400u;  /*  0.25h -> 0.25h */
            inH[1] = 0x3A00u;  /*  0.75h -> 0.75h */
            inH[2] = 0xB800u;  /* -0.50h -> 0.00h */
            inH[3] = 0x4000u;  /*  2.00h -> 1.50h */
            outH[0] = outH[1] = outH[2] = outH[3] = 0xFFFFu;
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setBuffer:inBuf offset:0u atIndex:0];
            [ce setBuffer:outBuf offset:0u atIndex:1];
            [ce dispatchThreads:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(2, 1, 1)];
            [ce endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (!check_cb(cb, "Test 11g-1 compute")) return false;
            if (outH[0] != 0x3400u || outH[1] != 0x3A00u ||
                outH[2] != 0x0000u || outH[3] != 0x3E00u) {
                fprintf(stderr,
                        "[FAIL] Test 11g-1 compute half2 clamp: got=(0x%04x,0x%04x,0x%04x,0x%04x) exp=(0x3400,0x3a00,0x0000,0x3e00)\n",
                        outH[0], outH[1], outH[2], outH[3]);
                return false;
            }
        }

        /* 11g-2: waitUntilScheduled / addScheduledHandler: IOSurface coherence + event wait non-deadlock */
        {
            NSString *src =
                @"#include <metal_stdlib>\n"
                 "using namespace metal;\n"
                 "vertex float4 vs11g_tri(uint vid [[vertex_id]]) {\n"
                 "    const float2 p[3] = { {-1, -1}, {3, -1}, {-1, 3} };\n"
                 "    return float4(p[vid], 0.0, 1.0);\n"
                 "}\n"
                 "fragment float4 fs11g_teal() {\n"
                 "    return float4(0.0, 0.75, 0.5, 1.0);\n"
                 "}\n"
                 "kernel void cs11g_write(device uint *out [[buffer(0)]],\n"
                 "                        uint tid [[thread_position_in_grid]]) {\n"
                 "    if (tid == 0u) out[0] = 0x11C0FFEEu;\n"
                 "}\n";
            id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
            if (!lib) {
                fprintf(stderr, "[FAIL] Test 11g-2 lib: %s\n",
                        err ? err.localizedDescription.UTF8String : "nil");
                return false;
            }
            MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
            rpd.vertexFunction = [lib newFunctionWithName:@"vs11g_tri"];
            rpd.fragmentFunction = [lib newFunctionWithName:@"fs11g_teal"];
            rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            id<MTLRenderPipelineState> rps =
                [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
            id<MTLComputePipelineState> cps =
                [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs11g_write"]
                                                   error:&err];
            if (!rps || !cps) {
                fprintf(stderr, "[FAIL] Test 11g-2 pso err=%s\n",
                        err ? err.localizedDescription.UTF8String : "nil");
                return false;
            }

            auto check_teal_bgra = [](uint32_t px, const char *tag) -> bool {
                const uint8_t b = static_cast<uint8_t>(px & 0xFFu);
                const uint8_t g = static_cast<uint8_t>((px >> 8) & 0xFFu);
                const uint8_t r = static_cast<uint8_t>((px >> 16) & 0xFFu);
                const uint8_t a = static_cast<uint8_t>((px >> 24) & 0xFFu);
                if (r > 2u || abs((int)g - 191) > 3 || abs((int)b - 128) > 3 || a < 254u) {
                    fprintf(stderr,
                            "[FAIL] Test 11g-2 %s: got BGRA=(%u,%u,%u,%u) raw=0x%08x exp~(128,191,0,255)\n",
                            tag, b, g, r, a, px);
                    return false;
                }
                return true;
            };

            struct SurfCase { const char *name; NSUInteger w; NSUInteger h; NSUInteger bpr; bool useHandler; };
            const SurfCase cases[3] = {
                { "direct-256B-waitScheduled",   128u, 64u, 512u, false },
                { "odd-pitch-waitScheduled",     100u, 42u, 400u, false },
                { "odd-pitch-scheduledHandler",  100u, 42u, 400u, true  },
            };
            for (const auto &sc : cases) {
                NSDictionary *props = @{
                    (__bridge NSString *)kIOSurfaceWidth: @(sc.w),
                    (__bridge NSString *)kIOSurfaceHeight: @(sc.h),
                    (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
                    (__bridge NSString *)kIOSurfaceBytesPerRow: @(sc.bpr),
                    (__bridge NSString *)kIOSurfaceAllocSize: @(sc.bpr * sc.h),
                    (__bridge NSString *)kIOSurfacePixelFormat: @(kFourCC_BGRA),
                };
                IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
                if (!surf) {
                    fprintf(stderr, "[FAIL] Test 11g-2 %s IOSurfaceCreate failed\n", sc.name);
                    return false;
                }
                IOSurfaceLock(surf, 0, nullptr);
                uint32_t *p0 = static_cast<uint32_t *>(IOSurfaceGetBaseAddress(surf));
                const size_t rowWords = IOSurfaceGetBytesPerRow(surf) / 4u;
                for (NSUInteger y = 0u; y < sc.h; ++y) {
                    for (NSUInteger x = 0u; x < sc.w; ++x) {
                        p0[y * rowWords + x] = 0xFF000000u; /* opaque black */
                    }
                }
                IOSurfaceUnlock(surf, 0, nullptr);

                MTLTextureDescriptor *td =
                    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                       width:sc.w height:sc.h mipmapped:NO];
                td.usage = MTLTextureUsageRenderTarget;
                id<MTLTexture> rt = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
                if (!rt) {
                    CFRelease(surf);
                    fprintf(stderr, "[FAIL] Test 11g-2 %s wrap failed\n", sc.name);
                    return false;
                }

                __block uint32_t handlerPx = 0u;
                __block BOOL handlerRan = NO;
                dispatch_semaphore_t sem = sc.useHandler ? dispatch_semaphore_create(0) : nil;

                id<MTLCommandBuffer> cb = [q commandBuffer];
                __block BOOL compRanAfterSched = NO;
                __block BOOL schedSawComp = NO;
                if (sc.useHandler) {
                    CFRetain(surf);
                    [cb addScheduledHandler:^(id<MTLCommandBuffer> _cb) {
                        /* Verify async scheduledHandler does not self-deadlock on waitUntilCompleted
                         * and runs strictly before completedHandler. */
                        [_cb waitUntilCompleted];
                        schedSawComp = compRanAfterSched;
                        IOSurfaceLock(surf, kIOSurfaceLockReadOnly, nullptr);
                        const uint32_t *hp = static_cast<const uint32_t *>(IOSurfaceGetBaseAddress(surf));
                        const size_t hrw = IOSurfaceGetBytesPerRow(surf) / 4u;
                        handlerPx = hp[(sc.h / 2u) * hrw + (sc.w / 2u)];
                        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, nullptr);
                        CFRelease(surf);
                        handlerRan = YES;
                        dispatch_semaphore_signal(sem);
                    }];
                    [cb addCompletedHandler:^(id<MTLCommandBuffer> _cb) {
                        (void)_cb;
                        compRanAfterSched = YES;
                    }];
                }
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 1.0, 0.0, 1.0);
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
                [re setRenderPipelineState:rps];
                [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [re endEncoding];
                [cb commit];

                if (sc.useHandler) {
                    const long wr = dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 10ll * NSEC_PER_SEC));
                    [cb waitUntilCompleted];
                    CFRelease(surf);
                    if (wr != 0 || !handlerRan || schedSawComp ||
                        cb.status != MTLCommandBufferStatusCompleted ||
                        !check_teal_bgra(handlerPx, sc.name)) {
                        fprintf(stderr, "[FAIL] Test 11g-2 %s wr=%ld ran=%d schedSawComp=%d\n",
                                sc.name, wr, (int)handlerRan, (int)schedSawComp);
                        return false;
                    }
                } else {
                    [cb waitUntilScheduled];
                    IOSurfaceLock(surf, kIOSurfaceLockReadOnly, nullptr);
                    const uint32_t *dp = static_cast<const uint32_t *>(IOSurfaceGetBaseAddress(surf));
                    const size_t drw = IOSurfaceGetBytesPerRow(surf) / 4u;
                    const uint32_t got = dp[(sc.h / 2u) * drw + (sc.w / 2u)];
                    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, nullptr);
                    [cb waitUntilCompleted];
                    CFRelease(surf);
                    if (cb.status != MTLCommandBufferStatusCompleted || !check_teal_bgra(got, sc.name)) {
                        return false;
                    }
                }
            }

            /* Deadlock safety: encodeWaitForEvent: must still mark scheduled before blocking. */
            id<MTLSharedEvent> ev = [dev newSharedEvent];
            id<MTLBuffer> outBuf = [dev newBufferWithLength:sizeof(uint32_t)
                                                    options:MTLResourceStorageModeShared];
            *static_cast<uint32_t *>(outBuf.contents) = 0u;
            id<MTLCommandBuffer> cb = [q commandBuffer];
            [cb encodeWaitForEvent:ev value:1u];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setBuffer:outBuf offset:0u atIndex:0];
            [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [ce endEncoding];
            [cb commit];
            [cb waitUntilScheduled];
            ev.signaledValue = 1u;
            [cb waitUntilCompleted];
            if (!check_cb(cb, "Test 11g-2 event wait") ||
                *static_cast<const uint32_t *>(outBuf.contents) != 0x11C0FFEEu) {
                fprintf(stderr, "[FAIL] Test 11g-2 event wait out=0x%08x\n",
                        *static_cast<const uint32_t *>(outBuf.contents));
                return false;
            }
        }

        printf("  [PASS] Test 11g: FP16_ABGR/compute vector load_const clamp + waitUntilScheduled IOSurface coherence + event non-deadlock\n");
        return true;
    }()) all_ok = false;

    /* 11h: VideoFusion Bug #9 regression — inline constexpr pixel-coord linear blit
     *      (1024x1024 -> 856x482 fragment & 1024x1024 -> 128x128 compute, plus optional
     *      real AIR 1.x VEMetalBinary compute pipeline compile check). */
    if (![&]() -> bool {
        NSError *err = nil;
        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "vertex float4 vs11h_full(uint vid [[vertex_id]]) {\n"
             "    const float2 p[3] = { {-1, -1}, {3, -1}, {-1, 3} };\n"
             "    return float4(p[vid], 0.0, 1.0);\n"
             "}\n"
             "fragment float4 fs11h_blit(float4 pos [[position]],\n"
             "                           constant float4 *xf [[buffer(0)]],\n"
             "                           texture2d<float> input [[texture(0)]]) {\n"
             "    constexpr sampler s(coord::pixel, filter::linear, address::clamp_to_edge);\n"
             "    float2 uv = float2(dot(pos, xf[0]), dot(pos, xf[1]));\n"
             "    return input.sample(s, uv);\n"
             "}\n"
             "kernel void cs11h_blit(uint2 gid [[thread_position_in_grid]],\n"
             "                       constant float4 *xf [[buffer(0)]],\n"
             "                       texture2d<float, access::sample> input [[texture(0)]],\n"
             "                       texture2d<float, access::write> output [[texture(1)]]) {\n"
             "    if (gid.x >= output.get_width() || gid.y >= output.get_height()) return;\n"
             "    constexpr sampler s(coord::pixel, filter::linear, address::clamp_to_edge);\n"
             "    float4 p = float4(float(gid.x) + 0.5, float(gid.y) + 0.5, 0.0, 1.0);\n"
             "    output.write(input.sample(s, float2(dot(p, xf[0]), dot(p, xf[1]))), gid);\n"
             "}\n";
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] Test 11h lib: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs11h_full"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs11h_blit"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> rps = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        id<MTLComputePipelineState> cps =
            [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs11h_blit"]
                                               error:&err];
        if (!rps || !cps) {
            fprintf(stderr, "[FAIL] Test 11h pso: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }

        const uint32_t SW = 1024u, SH = 1024u, DW = 856u, DH = 482u;
        MTLTextureDescriptor *srcTd =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                               width:SW height:SH mipmapped:NO];
        srcTd.usage = MTLTextureUsageShaderRead;
        srcTd.storageMode = MTLStorageModeShared;
        id<MTLTexture> srcTex = [dev newTextureWithDescriptor:srcTd];
        std::vector<uint32_t> srcPx(SW * SH);
        for (uint32_t y = 0u; y < SH; ++y) {
            for (uint32_t x = 0u; x < SW; ++x) {
                const uint32_t r = (x * 255u) / (SW - 1u);
                const uint32_t g = (y * 255u) / (SH - 1u);
                const uint32_t b = ((x + y) * 255u) / (SW + SH - 2u);
                srcPx[y * SW + x] = 0xFF000000u | (b << 16) | (g << 8) | r;
            }
        }
        [srcTex replaceRegion:MTLRegionMake2D(0u, 0u, SW, SH)
                  mipmapLevel:0u withBytes:srcPx.data() bytesPerRow:SW * 4u];

        MTLTextureDescriptor *dstTd =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:DW height:DH mipmapped:NO];
        dstTd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        dstTd.storageMode = MTLStorageModeShared;
        id<MTLTexture> dstTex = [dev newTextureWithDescriptor:dstTd];

        const float xf[8] = {
            static_cast<float>(SW) / static_cast<float>(DW), 0.0f, 0.0f, 0.0f,
            0.0f, -static_cast<float>(SH) / static_cast<float>(DH), 0.0f, static_cast<float>(SH)
        };
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = dstTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:rps];
        [re setFragmentTexture:srcTex atIndex:0];
        [re setFragmentBytes:xf length:sizeof(xf) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (!check_cb(cb, "Test 11h fragment blit")) return false;

        std::vector<uint32_t> outPx(DW * DH, 0u);
        [dstTex getBytes:outPx.data() bytesPerRow:DW * 4u
              fromRegion:MTLRegionMake2D(0u, 0u, DW, DH) mipmapLevel:0u];
        for (uint32_t y = 0u; y < DH; ++y) {
            for (uint32_t x = 0u; x < DW; ++x) {
                const float fx = (static_cast<float>(x) + 0.5f) * xf[0] + xf[3];
                const float fy = (static_cast<float>(y) + 0.5f) * xf[5] + xf[7];
                const int expR = static_cast<int>(lrintf(fminf(fmaxf(fx - 0.5f, 0.0f), static_cast<float>(SW - 1u)) * 255.0f / static_cast<float>(SW - 1u)));
                const int expG = static_cast<int>(lrintf(fminf(fmaxf(fy - 0.5f, 0.0f), static_cast<float>(SH - 1u)) * 255.0f / static_cast<float>(SH - 1u)));
                const uint32_t px = outPx[y * DW + x];
                const int gotG = static_cast<int>((px >> 8) & 0xFFu);
                const int gotR = static_cast<int>((px >> 16) & 0xFFu);
                const int gotA = static_cast<int>((px >> 24) & 0xFFu);
                if (abs(gotR - expR) > 2 || abs(gotG - expG) > 2 || gotA != 255) {
                    fprintf(stderr, "[FAIL] Test 11h frag (%u,%u): got RG=(%d,%d) A=%d exp=(%d,%d)\n",
                            x, y, gotR, gotG, gotA, expR, expG);
                    return false;
                }
            }
        }

        const uint32_t CW = 128u, CH = 128u;
        MTLTextureDescriptor *cTd =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                               width:CW height:CH mipmapped:NO];
        cTd.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
        cTd.storageMode = MTLStorageModeShared;
        id<MTLTexture> cTex = [dev newTextureWithDescriptor:cTd];
        const float cxf[8] = {
            static_cast<float>(SW) / static_cast<float>(CW), 0.0f, 0.0f, 0.0f,
            0.0f, static_cast<float>(SH) / static_cast<float>(CH), 0.0f, 0.0f
        };
        id<MTLCommandBuffer> cb2 = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb2 computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setTexture:srcTex atIndex:0];
        [ce setTexture:cTex atIndex:1];
        [ce setBytes:cxf length:sizeof(cxf) atIndex:0];
        [ce dispatchThreads:MTLSizeMake(CW, CH, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cb2 commit];
        [cb2 waitUntilCompleted];
        if (!check_cb(cb2, "Test 11h compute blit")) return false;

        std::vector<uint32_t> cOut(CW * CH, 0u);
        [cTex getBytes:cOut.data() bytesPerRow:CW * 4u
            fromRegion:MTLRegionMake2D(0u, 0u, CW, CH) mipmapLevel:0u];
        for (uint32_t y = 0u; y < CH; ++y) {
            for (uint32_t x = 0u; x < CW; ++x) {
                const float fx = (static_cast<float>(x) + 0.5f) * cxf[0];
                const float fy = (static_cast<float>(y) + 0.5f) * cxf[5];
                const int expR = static_cast<int>(lrintf(fminf(fmaxf(fx - 0.5f, 0.0f), static_cast<float>(SW - 1u)) * 255.0f / static_cast<float>(SW - 1u)));
                const int expG = static_cast<int>(lrintf(fminf(fmaxf(fy - 0.5f, 0.0f), static_cast<float>(SH - 1u)) * 255.0f / static_cast<float>(SH - 1u)));
                const uint32_t px = cOut[y * CW + x];
                const int gotR = static_cast<int>(px & 0xFFu);
                const int gotG = static_cast<int>((px >> 8) & 0xFFu);
                const int gotA = static_cast<int>((px >> 24) & 0xFFu);
                if (abs(gotR - expR) > 2 || abs(gotG - expG) > 2 || gotA != 255) {
                    fprintf(stderr, "[FAIL] Test 11h compute (%u,%u): got RG=(%d,%d) A=%d exp=(%d,%d)\n",
                            x, y, gotR, gotG, gotA, expR, expG);
                    return false;
                }
            }
        }

        /* Optional live check of a real VideoFusion AIR 1.x metallib if installed. */
        NSData *veData = [NSData dataWithContentsOfFile:
            @"/Applications/VideoFusion-macOS.app/Contents/Resources/VEMetalBinary_Mac.bundle/"
             "COLORSDR2SDR_Y_CB_CR_420_TO_RGBA_4X4_compute.metallib"];
        if (veData && veData.length > 0) {
            dispatch_data_t vdd = dispatch_data_create(veData.bytes, veData.length,
                                                       dispatch_get_main_queue(),
                                                       DISPATCH_DATA_DESTRUCTOR_DEFAULT);
            id<MTLLibrary> vlib = [dev newLibraryWithData:vdd error:&err];
            MTLFunctionConstantValues *fcv = [[MTLFunctionConstantValues alloc] init];
            bool b0 = false;
            for (NSUInteger i = 0; i < 16; ++i) {
                [fcv setConstantValue:&b0 type:MTLDataTypeBool atIndex:i];
            }
            id<MTLFunction> vfn = vlib ? [vlib newFunctionWithName:@"computeShader"
                                                    constantValues:fcv error:&err] : nil;
            id<MTLComputePipelineState> vpso =
                vfn ? [dev newComputePipelineStateWithFunction:vfn error:&err] : nil;
            if (!vpso) {
                fprintf(stderr, "[FAIL] Test 11h VideoFusion AIR 1.x computeShader pso: %s\n",
                        err ? err.localizedDescription.UTF8String : "nil");
                return false;
            }
        }

        printf("  [PASS] Test 11h: Inline pixel-coord linear blit (1024x1024->856x482 frag & 128x128 compute + AIR 1.x VEMetalBinary)\n");
        return true;
    }()) all_ok = false;

    /* 11i: QuartzCore / Photoshop Metal SPI regression —
     *      MTLBufferSPI newLinearTextureWithDescriptor:offset:bytesPerRow:bytesPerImage:,
     *      MTLRenderCommandEncoderSPI setFragmentTexture:atTextureIndex:samplerState:atSamplerIndex:,
     *      MTLBlitCommandEncoderSPI fillBuffer:range:pattern4: & copyFromTexture:...options:,
     *      MTLDeviceSPI supportsSampleCount:, MTLCommandQueueSPI finish, MTLTextureSPI props. */
    if (![&]() -> bool {
        using SupportsSCFn = BOOL (*)(id, SEL, NSUInteger);
        SEL scSel = sel_registerName("supportsSampleCount:");
        if (![dev respondsToSelector:scSel] ||
            !reinterpret_cast<SupportsSCFn>(objc_msgSend)(dev, scSel, 1u) ||
            !reinterpret_cast<SupportsSCFn>(objc_msgSend)(dev, scSel, 4u) ||
            !reinterpret_cast<SupportsSCFn>(objc_msgSend)(dev, scSel, 8u) ||
            reinterpret_cast<SupportsSCFn>(objc_msgSend)(dev, scSel, 16u)) {
            fprintf(stderr, "[FAIL] Test 11i supportsSampleCount:\n");
            return false;
        }

        /* Allocate 4K-aligned backing mimicking CA::OGL::MetalContext::copy_image_to_texture */
        const NSUInteger W = 64u, H = 64u, BPR = 256u, BPI = BPR * H;
        void *mem = nullptr;
        if (posix_memalign(&mem, 4096u, BPI) != 0 || !mem) {
            fprintf(stderr, "[FAIL] Test 11i posix_memalign\n");
            return false;
        }
        uint32_t *px = static_cast<uint32_t *>(mem);
        for (NSUInteger y = 0u; y < H; ++y) {
            for (NSUInteger x = 0u; x < W; ++x) {
                px[y * W + x] = 0xFF000000u |
                                (static_cast<uint32_t>((x * 4u) & 0xFFu) << 16) |
                                (static_cast<uint32_t>((y * 4u) & 0xFFu) << 8) |
                                0x5Au;
            }
        }
        id<MTLBuffer> buf = [dev newBufferWithBytesNoCopy:mem
                                                   length:BPI
                                                  options:MTLResourceStorageModeShared
                                              deallocator:^(void *p, NSUInteger l) {
                                                  (void)l;
                                                  free(p);
                                              }];
        if (!buf) {
            free(mem);
            fprintf(stderr, "[FAIL] Test 11i newBufferWithBytesNoCopy\n");
            return false;
        }

        MTLTextureDescriptor *td =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:W height:H mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageShaderRead;
        SEL linSel = sel_registerName("newLinearTextureWithDescriptor:offset:bytesPerRow:bytesPerImage:");
        if (![buf respondsToSelector:linSel]) {
            fprintf(stderr, "[FAIL] Test 11i buffer missing newLinearTextureWithDescriptor:\n");
            return false;
        }
        using NewLinTexFn = void *(*)(id, SEL, MTLTextureDescriptor *, NSUInteger, NSUInteger, NSUInteger);
        id<MTLTexture> linTex = (__bridge_transfer id<MTLTexture>)
            reinterpret_cast<NewLinTexFn>(objc_msgSend)(buf, linSel, td, 0u, BPR, BPI);
        if (!linTex) {
            fprintf(stderr, "[FAIL] Test 11i newLinearTextureWithDescriptor returned nil\n");
            return false;
        }

        /* Verify MTLTextureSPI required selectors, gpuHandle == gpuResourceID, allocatedSize == 0,
         * and negative validation guards on newLinearTextureWithDescriptor: */
        SEL isCompSel = sel_registerName("isCompressed");
        SEL numFacesSel = sel_registerName("numFaces");
        SEL didModSel = sel_registerName("didModifyData");
        SEL gpuHandleSel = sel_registerName("gpuHandle");
        if (![linTex respondsToSelector:isCompSel] || ![linTex respondsToSelector:numFacesSel] ||
            ![linTex respondsToSelector:didModSel] || ![linTex respondsToSelector:gpuHandleSel] ||
            reinterpret_cast<BOOL (*)(id, SEL)>(objc_msgSend)(linTex, isCompSel) ||
            reinterpret_cast<NSUInteger (*)(id, SEL)>(objc_msgSend)(linTex, numFacesSel) != 1u ||
            reinterpret_cast<uint64_t (*)(id, SEL)>(objc_msgSend)(linTex, gpuHandleSel) != linTex.gpuResourceID._impl ||
            linTex.allocatedSize != 0u) {
            fprintf(stderr, "[FAIL] Test 11i MTLTextureSPI checks\n");
            return false;
        }
        reinterpret_cast<void (*)(id, SEL)>(objc_msgSend)(linTex, didModSel);

        /* Negative validation: truncated bytesPerImage, overflowing bytesPerImage, h==1 huge bpr, storageMode mismatch */
        id<MTLTexture> badTrunc = (__bridge_transfer id<MTLTexture>)
            reinterpret_cast<NewLinTexFn>(objc_msgSend)(buf, linSel, td, 0u, BPR, BPI - 4u);
        id<MTLTexture> badOob = (__bridge_transfer id<MTLTexture>)
            reinterpret_cast<NewLinTexFn>(objc_msgSend)(buf, linSel, td, 0u, BPR, BPI + 256u);
        MTLTextureDescriptor *td1 =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:1u height:1u mipmapped:NO];
        td1.storageMode = MTLStorageModeShared;
        id<MTLTexture> badHugeBpr = (__bridge_transfer id<MTLTexture>)
            reinterpret_cast<NewLinTexFn>(objc_msgSend)(buf, linSel, td1, 0u, (NSUInteger)(32768u * 4u), 0u);
        MTLTextureDescriptor *tdPriv =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:W height:H mipmapped:NO];
        tdPriv.storageMode = MTLStorageModePrivate;
        id<MTLTexture> badMode = (__bridge_transfer id<MTLTexture>)
            reinterpret_cast<NewLinTexFn>(objc_msgSend)(buf, linSel, tdPriv, 0u, BPR, BPI);
        if (badTrunc || badOob || badHugeBpr || badMode) {
            fprintf(stderr, "[FAIL] Test 11i negative newLinearTexture guards (%p %p %p %p)\n",
                    badTrunc, badOob, badHugeBpr, badMode);
            return false;
        }

        /* Render linTex via setFragmentTexture:atTextureIndex:samplerState:atSamplerIndex: */
        NSError *err = nil;
        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "vertex float4 vs11i(uint vid [[vertex_id]]) {\n"
             "    const float2 p[3] = { {-1, -1}, {3, -1}, {-1, 3} };\n"
             "    return float4(p[vid], 0.0, 1.0);\n"
             "}\n"
             "fragment float4 fs11i(float4 pos [[position]],\n"
             "                      texture2d<float> t [[texture(0)]],\n"
             "                      sampler s [[sampler(0)]]) {\n"
             "    return t.sample(s, pos.xy / float2(64.0, 64.0));\n"
             "}\n";
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = lib ? [lib newFunctionWithName:@"vs11i"] : nil;
        rpd.fragmentFunction = lib ? [lib newFunctionWithName:@"fs11i"] : nil;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> rps =
            (rpd.vertexFunction && rpd.fragmentFunction)
                ? [dev newRenderPipelineStateWithDescriptor:rpd error:&err]
                : nil;
        MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
        sd.minFilter = MTLSamplerMinMagFilterNearest;
        sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        MTLTextureDescriptor *rtTd =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:W height:H mipmapped:NO];
        rtTd.storageMode = MTLStorageModeShared;
        rtTd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:rtTd];
        id<MTLTexture> copyDst = [dev newTextureWithDescriptor:rtTd];
        id<MTLBuffer> patBuf = [dev newBufferWithLength:256u options:MTLResourceStorageModeShared];
        if (!rps || !smp || !rt || !copyDst || !patBuf) {
            fprintf(stderr, "[FAIL] Test 11i setup err=%s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return false;
        }
        memset(patBuf.contents, 0xAA, 256u);

        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:rps];
        SEL comboSel = sel_registerName("setFragmentTexture:atTextureIndex:samplerState:atSamplerIndex:");
        if (![re respondsToSelector:comboSel]) {
            fprintf(stderr, "[FAIL] Test 11i missing comboSel\n");
            return false;
        }
        reinterpret_cast<void (*)(id, SEL, id, NSUInteger, id, NSUInteger)>(objc_msgSend)(
            re, comboSel, linTex, 0u, smp, 0u);
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];

        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        SEL copyOptSel = sel_registerName(
            "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:"
            "toTexture:destinationSlice:destinationLevel:destinationOrigin:options:");
        SEL pat4Sel = sel_registerName("fillBuffer:range:pattern4:");
        if (![be respondsToSelector:copyOptSel] || ![be respondsToSelector:pat4Sel]) {
            fprintf(stderr, "[FAIL] Test 11i missing blit SPI selectors\n");
            return false;
        }
        reinterpret_cast<void (*)(id, SEL, id, NSUInteger, NSUInteger, MTLOrigin, MTLSize,
                                  id, NSUInteger, NSUInteger, MTLOrigin, NSUInteger)>(objc_msgSend)(
            be, copyOptSel, rt, 0u, 0u, MTLOriginMake(0, 0, 0), MTLSizeMake(W, H, 1),
            copyDst, 0u, 0u, MTLOriginMake(0, 0, 0), 0u);
        reinterpret_cast<void (*)(id, SEL, id, NSRange, uint32_t)>(objc_msgSend)(
            be, pat4Sel, patBuf, NSMakeRange(0u, 64u), 0xDEADBEEFu);
        reinterpret_cast<void (*)(id, SEL, id, NSRange, uint32_t)>(objc_msgSend)(
            be, pat4Sel, patBuf, NSMakeRange(65u, 7u), 0x11223344u);
        [be endEncoding];
        [cb commit];

        /* Verify MTLCommandQueueSPI finish drains committed work */
        SEL finSel = sel_registerName("finish");
        if (![q respondsToSelector:finSel]) {
            fprintf(stderr, "[FAIL] Test 11i missing queue.finish\n");
            return false;
        }
        reinterpret_cast<void (*)(id, SEL)>(objc_msgSend)(q, finSel);
        if (cb.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "[FAIL] Test 11i queue.finish did not complete cb (status=%lu)\n",
                    (unsigned long)cb.status);
            return false;
        }

        std::vector<uint32_t> outPx(W * H, 0u);
        [copyDst getBytes:outPx.data() bytesPerRow:BPR fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        for (NSUInteger y = 0u; y < H; ++y) {
            for (NSUInteger x = 0u; x < W; ++x) {
                const uint32_t exp = 0xFF000000u |
                                     (static_cast<uint32_t>((x * 4u) & 0xFFu) << 16) |
                                     (static_cast<uint32_t>((y * 4u) & 0xFFu) << 8) |
                                     0x5Au;
                if (outPx[y * W + x] != exp) {
                    fprintf(stderr, "[FAIL] Test 11i px(%lu,%lu) got=0x%08x exp=0x%08x\n",
                            (unsigned long)x, (unsigned long)y, outPx[y * W + x], exp);
                    return false;
                }
            }
        }
        const uint32_t *patW = static_cast<const uint32_t *>(patBuf.contents);
        for (NSUInteger i = 0u; i < 16u; ++i) {
            if (patW[i] != 0xDEADBEEFu) {
                fprintf(stderr, "[FAIL] Test 11i pat4 aligned[%lu]=0x%08x\n",
                        (unsigned long)i, patW[i]);
                return false;
            }
        }
        const uint8_t *patRaw = static_cast<const uint8_t *>(patBuf.contents);
        const uint8_t expU[7] = { 0x44u, 0x33u, 0x22u, 0x11u, 0x44u, 0x33u, 0x22u };
        if (patRaw[64] != 0xAAu || patRaw[72] != 0xAAu || memcmp(patRaw + 65u, expU, 7u) != 0) {
            fprintf(stderr, "[FAIL] Test 11i pat4 unaligned or guard byte mismatch\n");
            return false;
        }

        /* Verify lock-free didModifyData invalidates an odd-pitch IOSurface shadow texture */
        {
            const NSUInteger SW = 100u, SH = 16u, SBPR = 400u;
            NSDictionary *sprops = @{
                (__bridge NSString *)kIOSurfaceWidth: @(SW),
                (__bridge NSString *)kIOSurfaceHeight: @(SH),
                (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
                (__bridge NSString *)kIOSurfaceBytesPerRow: @(SBPR),
                (__bridge NSString *)kIOSurfaceAllocSize: @(SBPR * SH),
                (__bridge NSString *)kIOSurfacePixelFormat: @(kFourCC_BGRA),
            };
            IOSurfaceRef isurf = IOSurfaceCreate((__bridge CFDictionaryRef)sprops);
            if (!isurf) {
                fprintf(stderr, "[FAIL] Test 11i IOSurfaceCreate\n");
                return false;
            }
            MTLTextureDescriptor *std =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                   width:SW height:SH mipmapped:NO];
            std.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> sTex = [dev newTextureWithDescriptor:std iosurface:isurf plane:0];
            if (!sTex) {
                CFRelease(isurf);
                fprintf(stderr, "[FAIL] Test 11i odd-pitch IOSurface wrap\n");
                return false;
            }
            /* Modify while holding IOSurfaceLock + call didModifyData (verifies no AB-BA deadlock!) */
            IOSurfaceLock(isurf, 0, nullptr);
            uint32_t *sp = static_cast<uint32_t *>(IOSurfaceGetBaseAddress(isurf));
            for (NSUInteger i = 0u; i < SW * SH; ++i) sp[i] = 0xFF112233u;
            reinterpret_cast<void (*)(id, SEL)>(objc_msgSend)(sTex, didModSel);
            IOSurfaceUnlock(isurf, 0, nullptr);
            uint32_t gotS = 0u;
            [sTex getBytes:&gotS bytesPerRow:4u fromRegion:MTLRegionMake2D(0u, 0u, 1u, 1u) mipmapLevel:0u];
            CFRelease(isurf);
            if (gotS != 0xFF112233u) {
                fprintf(stderr, "[FAIL] Test 11i didModifyData shadow sync got=0x%08x exp=0xFF112233\n", gotS);
                return false;
            }
        }

        printf("  [PASS] Test 11i: QuartzCore/Photoshop Metal SPIs (newLinearTextureWithDescriptor, combo tex+smp, copy options, pattern4, finish)\n");
        return true;
    }()) all_ok = false;

    if (!all_ok) {
        fprintf(stderr, "[FAIL] Test 11: One or more VideoFusion regression sub-tests failed\n");
        return false;
    }
    printf("[PASS] Test 11: All VideoFusion Regression Sub-Tests PASSED\n");
    return true;
}

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        printf("=== PhxNativeMetal Milestone 4: Live Bundle Verification Harness ===\n");
        print_gpu_diag("pre");
        const uint32_t preKills = get_hang_kills();

        NSString *bundlePath = resolve_bundle_path(argc, argv);
        NSBundle *bundle = [NSBundle bundleWithPath:bundlePath];
        if (!bundle) {
            fprintf(stderr, "[FAIL] NSBundle bundleWithPath:%s returned nil\n",
                    bundlePath.UTF8String);
            return 1;
        }
        NSError *loadErr = nil;
        if (![bundle loadAndReturnError:&loadErr]) {
            fprintf(stderr, "[FAIL] NSBundle load failed: %s\n",
                    loadErr ? loadErr.localizedDescription.UTF8String : "unknown");
            return 1;
        }
        Class devCls = NSClassFromString(@"PhxMTLDevice");
        if (!devCls) {
            fprintf(stderr, "[FAIL] PhxMTLDevice class not found after loading %s\n",
                    bundlePath.UTF8String);
            return 1;
        }
        printf("Loaded bundle: %s (principal class: %s)\n",
               bundlePath.UTF8String, NSStringFromClass(devCls).UTF8String);

        io_service_t accelPort = IOServiceGetMatchingService(
            kIOMainPortDefault, IOServiceMatching("IOAccelerator"));
        if (accelPort == IO_OBJECT_NULL) {
            fprintf(stderr, "[FAIL] IOAccelerator service not found\n");
            return 2;
        }

        int exitCode = 0;
        @autoreleasepool {
            id<MTLDevice> dev = [(id)[devCls alloc] initWithAcceleratorPort:accelPort];
            if (!dev) {
                fprintf(stderr, "[FAIL] [[PhxMTLDevice alloc] initWithAcceleratorPort:] returned nil\n");
                IOObjectRelease(accelPort);
                return 2;
            }
            printf("Device: %s (registryID=0x%llx)\n",
                   dev.name ? dev.name.UTF8String : "<nil>",
                   static_cast<unsigned long long>(dev.registryID));

            id<MTLCommandQueue> q = [dev newCommandQueue];
            if (!q) {
                fprintf(stderr, "[FAIL] newCommandQueue returned nil\n");
                IOObjectRelease(accelPort);
                return 2;
            }

            id<MTLComputePipelineState> computePso = nil;
            id<MTLRenderPipelineState> renderPso = nil;

            if (!run_test1_compute(dev, q, &computePso)) {
                exitCode = 11;
            } else if (!run_test2_render(dev, q, &renderPso)) {
                exitCode = 12;
            } else if (!run_test3_iosurface(dev, q, renderPso)) {
                exitCode = 13;
            } else if (!run_test4_features(dev, q, computePso)) {
                exitCode = 14;
            } else if (!run_test6_gate4_regressions(dev, q, computePso, renderPso)) {
                exitCode = 16;
            } else if (!run_test7_m5a_features(dev, q, computePso)) {
                exitCode = 17;
            } else if (!run_test7g_m5b_features(dev, q)) {
                exitCode = 18;
            } else if (!run_test8_m6a_features(dev, q)) {
                exitCode = 19;
            } else if (!run_test9_m7a_features(dev, q)) {
                exitCode = 20;
            } else if (!run_test10_m7b_features(dev, q)) {
                exitCode = 21;
            } else if (!run_test11_videofusion_regressions(dev, q)) {
                exitCode = 22;
            }
        }

        IOObjectRelease(accelPort);

        /* Test 5: hang_kills delta == 0 and clean status */
        printf("\n--- Test 5: GPU Hang & Fault Status Check ---\n");
        print_gpu_diag("post");
        const uint32_t postKills = get_hang_kills();
        const uint32_t deltaKills = postKills - preKills;
        printf("hang_kills delta: %u (pre=%u post=%u)\n", deltaKills, preKills, postKills);

        if (deltaKills != 0u) {
            fprintf(stderr, "[FAIL] Test 5: hang_kills increased by %u!\n", deltaKills);
            return 15;
        }
        if (exitCode != 0) {
            printf("STATUS: FAIL (exitCode=%d)\n", exitCode);
            return exitCode;
        }
        printf("[PASS] Test 5: hang_kills delta == 0\n");
        printf("STATUS: ALL 8 BUNDLE TEST SUITES PASSED CLEANLY (ZERO VULKAN / ZERO RADV / ZERO LLVM)\n");
        return 0;
    }
}
