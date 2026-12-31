/*
 * test_m9_features.mm — Comprehensive live-hardware verification for Milestone 9
 *                       (Metal 3 Advanced Features):
 *   - M9A: Indirect Command Buffers (CPU + GPU-driven Render & Compute ICB,
 *          Blit reset/copy, Private indirect range buffer, barriers, PSO switch)
 *   - M9B: Sparse Textures (added in M9B)
 *   - M9C: Tessellation (added in M9C)
 *   - M9D: Mesh & Object Shaders (added in M9D)
 *   - M9E: Hardware Ray Tracing (added in M9E)
 *
 * Links ONLY system frameworks. Loads build/NinpiaNativeMTLDriver.bundle via NSBundle.
 */

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>

#include <mach-o/dyld.h>
#include <sys/sysctl.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

@interface NSObject (NinpiaMTLDeviceLoader)
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
@end

namespace {

static std::string read_sysctl_str(const char *name) {
    size_t len = 0;
    if (sysctlbyname(name, nullptr, &len, nullptr, 0) != 0 || len == 0) return {};
    std::string s(len, '\0');
    if (sysctlbyname(name, s.data(), &len, nullptr, 0) != 0) return {};
    while (!s.empty() && (s.back() == '\0' || s.back() == '\n')) s.pop_back();
    return s;
}

static long parse_hang_kills(const std::string &stat) {
    size_t pos = stat.find("kills=");
    if (pos == std::string::npos) return -1;
    return strtol(stat.c_str() + pos + 6, nullptr, 10);
}

static uint32_t parse_gcfault_status(const std::string &stat) {
    size_t pos = stat.find("STATUS 0x");
    if (pos == std::string::npos) return 0u;
    return static_cast<uint32_t>(strtoul(stat.c_str() + pos + 9, nullptr, 16));
}

static id<MTLDevice> load_staged_device(const char *bundlePath) {
    NSString *path = [NSString stringWithUTF8String:bundlePath];
    NSBundle *b = [NSBundle bundleWithPath:path];
    if (!b) {
        fprintf(stderr, "[FAIL] NSBundle could not open %s\n", bundlePath);
        return nil;
    }
    NSError *err = nil;
    if (![b loadAndReturnError:&err]) {
        fprintf(stderr, "[FAIL] NSBundle load failed: %s\n",
                err ? err.localizedDescription.UTF8String : "nil");
        return nil;
    }
    Class cls = [b principalClass] ?: NSClassFromString(@"NinpiaMTLDevice");
    if (!cls) {
        fprintf(stderr, "[FAIL] NinpiaMTLDevice class not found\n");
        return nil;
    }
    io_iterator_t it = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceGetMatchingServices(
        kIOMainPortDefault, IOServiceMatching("IOAccelerator"), &it);
    if (kr != KERN_SUCCESS || it == IO_OBJECT_NULL) {
        fprintf(stderr, "[FAIL] IOAccelerator not found (kr=0x%x)\n", kr);
        return nil;
    }
    io_service_t svc = IOIteratorNext(it);
    IOObjectRelease(it);
    if (svc == IO_OBJECT_NULL) {
        fprintf(stderr, "[FAIL] IOAccelerator iterator empty\n");
        return nil;
    }
    id<MTLDevice> dev = [[cls alloc] initWithAcceleratorPort:svc];
    IOObjectRelease(svc);
    return dev;
}

static int gFails = 0;
#define CHECK(cond, fmt, ...)                                                   \
    do {                                                                        \
        if (!(cond)) {                                                          \
            fprintf(stderr, "  [FAIL] " fmt "\n", ##__VA_ARGS__);               \
            gFails++;                                                           \
            return false;                                                       \
        }                                                                       \
    } while (0)

static bool check_no_vulkan_images() {
    uint32_t n = _dyld_image_count();
    for (uint32_t i = 0; i < n; ++i) {
        const char *name = _dyld_get_image_name(i);
        if (!name) continue;
        if (strstr(name, "vulkan") || strstr(name, "Vulkan") ||
            strstr(name, "NinpiaMTL") ||
            strstr(name, "legacy_llvm")) {
            fprintf(stderr, "  [FAIL] forbidden dyld image loaded: %s\n", name);
            gFails++;
            return false;
        }
    }
    printf("[PASS] Zero-Vulkan/Zero-NinpiaMTL/Zero-LLVM dyld check (%u images scanned)\n", n);
    return true;
}

/* ==========================================================================
 * M9A: Indirect Command Buffers (CPU + GPU-Driven Render & Compute ICB)
 * ========================================================================== */
static bool test_m9a_icb(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- M9A: Indirect Command Buffers (Render + Compute, CPU + GPU-Driven) ---\n");

    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct VOut { float4 pos [[position]]; float4 col; };\n"
         "struct VIn { float2 pos; };\n"
         "vertex VOut vs_icb(const device VIn *verts [[buffer(0)]],\n"
         "                   constant float4 &tint [[buffer(1)]],\n"
         "                   uint vid [[vertex_id]],\n"
         "                   uint iid [[instance_id]]) {\n"
         "    VOut o;\n"
         "    o.pos = float4(verts[vid].pos, 0.0, 1.0);\n"
         "    o.col = tint + float4(0.0, 0.0, float(iid) * 0.25, 0.0);\n"
         "    return o;\n"
         "}\n"
         "fragment float4 fs_icb_solid(VOut in [[stage_in]], constant float4 &mul [[buffer(0)]]) {\n"
         "    return in.col * mul;\n"
         "}\n"
         "fragment float4 fs_icb_invert(VOut in [[stage_in]], constant float4 &mul [[buffer(0)]]) {\n"
         "    float4 c = in.col * mul;\n"
         "    return float4(1.0 - c.r, 1.0 - c.g, 1.0 - c.b, 1.0);\n"
         "}\n"
         "kernel void k_add(const device uint *inBuf [[buffer(0)]],\n"
         "                  device uint *outBuf [[buffer(1)]],\n"
         "                  constant uint &delta [[buffer(2)]],\n"
         "                  threadgroup uint *scratch [[threadgroup(0)]],\n"
         "                  uint gid [[thread_position_in_grid]],\n"
         "                  uint lid [[thread_position_in_threadgroup]]) {\n"
         "    scratch[lid] = inBuf[gid] + delta;\n"
         "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
         "    outBuf[gid] = scratch[lid];\n"
         "}\n"
         "kernel void k_mul2(device uint *buf [[buffer(0)]],\n"
         "                   uint gid [[thread_position_in_grid]]) {\n"
         "    buf[gid] = buf[gid] * 2u + 1u;\n"
         "}\n"
         "struct GpuRenderIcbArgs {\n"
         "    command_buffer icb [[id(0)]];\n"
         "    render_pipeline_state psoSolid [[id(1)]];\n"
         "    render_pipeline_state psoInvert [[id(2)]];\n"
         "    device VIn *quadVerts [[id(3)]];\n"
         "    device float4 *tints [[id(4)]];\n"
         "    device float4 *fsMul [[id(5)]];\n"
         "    device uint16_t *idx16 [[id(6)]];\n"
         "    device uint32_t *idx32 [[id(7)]];\n"
         "    device uint *rangeOut [[id(8)]];\n"
         "};\n"
         "kernel void k_encode_render_icb(constant GpuRenderIcbArgs &a [[buffer(0)]],\n"
         "                                uint gid [[thread_position_in_grid]]) {\n"
         "    render_command cmd(a.icb, gid);\n"
         "    cmd.reset();\n"
         "    if (gid == 0) {\n"
         "        // Bottom-left quadrant (quad 0): solid Red via non-indexed draw\n"
         "        cmd.set_render_pipeline_state(a.psoSolid);\n"
         "        cmd.set_vertex_buffer(a.quadVerts, 0);\n"
         "        cmd.set_vertex_buffer(a.tints + 0, 1);\n"
         "        cmd.set_fragment_buffer(a.fsMul, 0);\n"
         "        cmd.draw_primitives(primitive_type::triangle, 0, 6, 1, 0);\n"
         "    } else if (gid == 1) {\n"
         "        // Bottom-right quadrant (quad 1): solid Green via uint16 indexed draw + baseVertex=4\n"
         "        cmd.set_render_pipeline_state(a.psoSolid);\n"
         "        cmd.set_vertex_buffer(a.quadVerts + 6, 0);\n"
         "        cmd.set_vertex_buffer(a.tints + 1, 1);\n"
         "        cmd.set_fragment_buffer(a.fsMul, 0);\n"
         "        cmd.draw_indexed_primitives(primitive_type::triangle, 6, a.idx16, 1, 4, 0);\n"
         "    } else if (gid == 2) {\n"
         "        // Top-left quadrant (quad 2): inverted Blue -> Yellow via uint32 indexed draw\n"
         "        cmd.set_render_pipeline_state(a.psoInvert);\n"
         "        cmd.set_vertex_buffer(a.quadVerts + 14, 0);\n"
         "        cmd.set_vertex_buffer(a.tints + 2, 1);\n"
         "        cmd.set_fragment_buffer(a.fsMul, 0);\n"
         "        cmd.draw_indexed_primitives(primitive_type::triangle, 6, a.idx32, 1, 0, 0);\n"
         "    }\n"
         "    // Slot 3 intentionally left reset (empty -> skipped!)\n"
         "    if (gid == 0) {\n"
         "        a.rangeOut[0] = 0u; // location\n"
         "        a.rangeOut[1] = 4u; // length\n"
         "    }\n"
         "}\n"
         "struct GpuComputeIcbArgs {\n"
         "    command_buffer icb [[id(0)]];\n"
         "    compute_pipeline_state psoAdd [[id(1)]];\n"
         "    compute_pipeline_state psoMul2 [[id(2)]];\n"
         "    device uint *inBuf [[id(3)]];\n"
         "    device uint *outBuf [[id(4)]];\n"
         "    device uint *deltaBuf [[id(5)]];\n"
         "};\n"
         "kernel void k_encode_compute_icb(constant GpuComputeIcbArgs &a [[buffer(0)]],\n"
         "                                 uint gid [[thread_position_in_grid]]) {\n"
         "    compute_command cmd(a.icb, gid);\n"
         "    cmd.reset();\n"
         "    if (gid == 0) {\n"
         "        // Step 0: outBuf[0..63] = inBuf[0..63] + 10 (via threadgroup memory)\n"
         "        cmd.set_compute_pipeline_state(a.psoAdd);\n"
         "        cmd.set_kernel_buffer(a.inBuf, 0);\n"
         "        cmd.set_kernel_buffer(a.outBuf, 1);\n"
         "        cmd.set_kernel_buffer(a.deltaBuf, 2);\n"
         "        cmd.set_threadgroup_memory_length(128, 0);\n"
         "        cmd.concurrent_dispatch_threadgroups(uint3(2, 1, 1), uint3(32, 1, 1));\n"
         "    } else if (gid == 1) {\n"
         "        // Step 1: barrier + outBuf[0..63] = outBuf * 2 + 1 (dispatchThreads partial TG test: 50 threads / 32)\n"
         "        cmd.set_compute_pipeline_state(a.psoMul2);\n"
         "        cmd.set_kernel_buffer(a.outBuf, 0);\n"
         "        cmd.set_barrier();\n"
         "        cmd.concurrent_dispatch_threads(uint3(50, 1, 1), uint3(32, 1, 1));\n"
         "    }\n"
         "}\n"
         "kernel void k_sample_sky_no_icb(const device float2 *uvs [[buffer(0)]],\n"
         "                                texture2d<uint, access::sample> sky [[texture(0)]],\n"
         "                                device float4 *outRad [[buffer(1)]],\n"
         "                                uint gid [[thread_position_in_grid]]) {\n"
         "    constexpr sampler s(coord::normalized, address::repeat, filter::linear);\n"
         "    float4 c = float4(sky.sample(s, uvs[gid])) / 255.0f;\n"
         "    outRad[gid] = c;\n"
         "}\n";

    NSError *err = nil;
    MTLCompileOptions *opts = [MTLCompileOptions new];
    opts.languageVersion = MTLLanguageVersion3_2;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:opts error:&err];
    CHECK(lib != nil, "M9A shader compile failed: %s", err ? err.localizedDescription.UTF8String : "nil");

    /* v54 regression: verify Metal API default/negative supportIndirectCommandBuffers == NO
     * for render/compute descriptor defaults, explicit NO, and function-only compute PSOs. */
    MTLRenderPipelineDescriptor *rpdDefault = [MTLRenderPipelineDescriptor new];
    rpdDefault.vertexFunction = [lib newFunctionWithName:@"vs_icb"];
    rpdDefault.fragmentFunction = [lib newFunctionWithName:@"fs_icb_solid"];
    rpdDefault.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> psoRenderDefault = [dev newRenderPipelineStateWithDescriptor:rpdDefault error:&err];
    CHECK(psoRenderDefault != nil && !psoRenderDefault.supportIndirectCommandBuffers,
          "default render PSO must report supportIndirectCommandBuffers==NO");

    /* Build render PSOs with supportIndirectCommandBuffers = YES */
    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_icb"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"fs_icb_solid"];
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    rpd.supportIndirectCommandBuffers = YES;
    id<MTLRenderPipelineState> psoSolid = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    CHECK(psoSolid != nil && psoSolid.supportIndirectCommandBuffers,
          "psoSolid creation failed or supportIndirectCommandBuffers==NO: %s",
          err ? err.localizedDescription.UTF8String : "nil");

    rpd.fragmentFunction = [lib newFunctionWithName:@"fs_icb_invert"];
    id<MTLRenderPipelineState> psoInvert = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    CHECK(psoInvert != nil && psoInvert.supportIndirectCommandBuffers, "psoInvert creation failed");

    MTLComputePipelineDescriptor *cpdNoIcb = [MTLComputePipelineDescriptor new];
    cpdNoIcb.computeFunction = [lib newFunctionWithName:@"k_sample_sky_no_icb"];
    cpdNoIcb.supportIndirectCommandBuffers = NO;
    MTLComputePipelineReflection *skyRefl = nil;
    id<MTLComputePipelineState> psoSky =
        [dev newComputePipelineStateWithDescriptor:cpdNoIcb
                                           options:MTLPipelineOptionBindingInfo
                                        reflection:&skyRefl
                                             error:&err];
    CHECK(psoSky != nil && !psoSky.supportIndirectCommandBuffers,
          "psoSky with desc.supportIndirectCommandBuffers=NO must report NO (Geekbench 7 Path Tracer regression)");

    MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
    cpd.computeFunction = [lib newFunctionWithName:@"k_add"];
    cpd.supportIndirectCommandBuffers = YES;
    id<MTLComputePipelineState> psoAdd = [dev newComputePipelineStateWithDescriptor:cpd options:0 reflection:nil error:&err];
    CHECK(psoAdd != nil && psoAdd.supportIndirectCommandBuffers, "psoAdd failed: %s",
          err ? err.localizedDescription.UTF8String : "nil");

    cpd.computeFunction = [lib newFunctionWithName:@"k_mul2"];
    id<MTLComputePipelineState> psoMul2 = [dev newComputePipelineStateWithDescriptor:cpd options:0 reflection:nil error:&err];
    CHECK(psoMul2 != nil && psoMul2.supportIndirectCommandBuffers, "psoMul2 failed");

    id<MTLFunction> fnEncRender = [lib newFunctionWithName:@"k_encode_render_icb"];
    id<MTLComputePipelineState> psoEncRender = [dev newComputePipelineStateWithFunction:fnEncRender error:&err];
    CHECK(psoEncRender != nil && !psoEncRender.supportIndirectCommandBuffers,
          "psoEncRender failed or unexpectedly reported supportIndirectCommandBuffers==YES: %s",
          err ? err.localizedDescription.UTF8String : "nil");

    id<MTLFunction> fnEncCompute = [lib newFunctionWithName:@"k_encode_compute_icb"];
    id<MTLComputePipelineState> psoEncCompute = [dev newComputePipelineStateWithFunction:fnEncCompute error:&err];
    CHECK(psoEncCompute != nil && !psoEncCompute.supportIndirectCommandBuffers,
          "psoEncCompute failed or unexpectedly reported supportIndirectCommandBuffers==YES: %s",
          err ? err.localizedDescription.UTF8String : "nil");

    /* v54 Geekbench 7 Path Tracer pattern: page-aligned NoCopy buffer -> buffer-backed RGBA8Uint texture
     * dispatched directly (not via ICB) because psoSky.supportIndirectCommandBuffers == NO. */
    {
        const NSUInteger skyW = 256u, skyH = 64u, skyBpr = skyW * 4u;
        const size_t skyBytes = ((skyBpr * skyH) + 4095u) & ~size_t(4095u);
        void *skyHost = nullptr;
        CHECK(posix_memalign(&skyHost, 4096u, skyBytes) == 0 && skyHost != nullptr, "sky posix_memalign failed");
        uint8_t *sp = static_cast<uint8_t *>(skyHost);
        for (NSUInteger i = 0u; i < skyW * skyH; ++i) {
            sp[i * 4u + 0u] = 51u;
            sp[i * 4u + 1u] = 102u;
            sp[i * 4u + 2u] = 204u;
            sp[i * 4u + 3u] = 255u;
        }
        id<MTLBuffer> skyBuf = [dev newBufferWithBytesNoCopy:skyHost
                                                      length:skyBytes
                                                     options:MTLResourceStorageModeShared
                                                 deallocator:^(void *ptr, NSUInteger len) {
                                                     (void)len;
                                                     free(ptr);
                                                 }];
        CHECK(skyBuf != nil, "sky NoCopy buffer failed");
        MTLTextureDescriptor *std =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Uint
                                                               width:skyW
                                                              height:skyH
                                                           mipmapped:NO];
        std.resourceOptions = skyBuf.resourceOptions;
        std.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> skyTex = [skyBuf newTextureWithDescriptor:std offset:0u bytesPerRow:skyBpr];
        CHECK(skyTex != nil, "sky buffer-backed texture failed");

        const uint32_t nRays = 4096u;
        id<MTLBuffer> uvBuf = [dev newBufferWithLength:nRays * sizeof(float) * 2u
                                               options:MTLResourceStorageModeShared];
        id<MTLBuffer> radBuf = [dev newBufferWithLength:nRays * sizeof(float) * 4u
                                                options:MTLResourceStorageModeShared];
        float *uvp = static_cast<float *>(uvBuf.contents);
        for (uint32_t i = 0u; i < nRays; ++i) {
            uvp[i * 2u + 0u] = 0.25f;
            uvp[i * 2u + 1u] = 0.50f;
        }
        memset(radBuf.contents, 0, nRays * sizeof(float) * 4u);

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:psoSky];
        [ce setBuffer:uvBuf offset:0 atIndex:0];
        [ce setTexture:skyTex atIndex:0];
        [ce setBuffer:radBuf offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(nRays / 32u, 1u, 1u)
           threadsPerThreadgroup:MTLSizeMake(32u, 1u, 1u)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "sky direct compute CB failed");
        const float *rp = static_cast<const float *>(radBuf.contents);
        CHECK(fabsf(rp[0] - 0.2f) < 0.01f && fabsf(rp[1] - 0.4f) < 0.01f &&
              fabsf(rp[2] - 0.8f) < 0.01f && fabsf(rp[3] - 1.0f) < 0.01f,
              "sky direct compute mismatch got=(%.3f,%.3f,%.3f,%.3f)",
              rp[0], rp[1], rp[2], rp[3]);
        printf("  [PASS] v54 ICB supportIndirectCommandBuffers=NO + NoCopy buffer-backed RGBA8Uint sky sampling\n");
    }

    /* Geometry buffer:
     *   [0..5]   = 6 non-indexed verts for bottom-left quadrant  x in [-1, 0], y in [-1, 0]
     *   [6..9]   = 4 dummy verts (skipped by baseVertex = 4)
     *   [10..13] = 4 indexed verts for bottom-right quadrant     x in [0, 1], y in [-1, 0]
     *   [14..17] = 4 indexed verts for top-left quadrant         x in [-1, 0], y in [0, 1]
     */
    struct V2 { float x, y; };
    const V2 verts[18] = {
        /* BL non-indexed */
        {-1.f, -1.f}, {0.f, -1.f}, {0.f, 0.f}, {-1.f, -1.f}, {0.f, 0.f}, {-1.f, 0.f},
        /* dummy 4 */
        {0,0}, {0,0}, {0,0}, {0,0},
        /* BR indexed (at offset 6 + baseVertex 4 = 10) */
        {0.f, -1.f}, {1.f, -1.f}, {1.f, 0.f}, {0.f, 0.f},
        /* TL indexed (at offset 14) */
        {-1.f, 0.f}, {0.f, 0.f}, {0.f, 1.f}, {-1.f, 1.f},
    };
    const uint16_t idx16[6] = { 0, 1, 2, 0, 2, 3 };
    const uint32_t idx32[6] = { 0, 1, 2, 0, 2, 3 };
    const float tints[12] = {
        1.f, 0.f, 0.f, 1.f, /* tint 0: Red */
        0.f, 1.f, 0.f, 1.f, /* tint 1: Green */
        0.f, 0.f, 1.f, 1.f, /* tint 2: Blue (inverted -> Yellow 1,1,0,1) */
    };
    const float fsMul[4] = { 1.f, 1.f, 1.f, 1.f };

    id<MTLBuffer> vbuf = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibuf16 = [dev newBufferWithBytes:idx16 length:sizeof(idx16) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibuf32 = [dev newBufferWithBytes:idx32 length:sizeof(idx32) options:MTLResourceStorageModeShared];
    id<MTLBuffer> tintBuf = [dev newBufferWithBytes:tints length:sizeof(tints) options:MTLResourceStorageModeShared];
    id<MTLBuffer> mulBuf = [dev newBufferWithBytes:fsMul length:sizeof(fsMul) options:MTLResourceStorageModeShared];

    /* Render target 64x64 RGBA8Unorm */
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:64 height:64 mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
    CHECK(rt != nil, "failed to create M9A render target");

    /* Helper to check 4 quadrants (note: Metal texture y=0 is top NDC y=+1, y=63 is bottom NDC y=-1) */
    auto verify_quadrants = [&](const char *tag) -> bool {
        uint8_t px[64 * 64 * 4] = {};
        [rt getBytes:px bytesPerRow:64 * 4 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
        auto at = [&](int x, int y) -> const uint8_t * { return px + (y * 64 + x) * 4; };
        const uint8_t *bl = at(16, 48); /* x<0, y<0 -> Red (255,0,0) */
        const uint8_t *br = at(48, 48); /* x>0, y<0 -> Green (0,255,0) */
        const uint8_t *tl = at(16, 16); /* x<0, y>0 -> Yellow (255,255,0) */
        const uint8_t *tr = at(48, 16); /* x>0, y>0 -> Clear (0,0,0) */
        printf("  %s: BL=(%u,%u,%u) BR=(%u,%u,%u) TL=(%u,%u,%u) TR=(%u,%u,%u)\n",
               tag, bl[0], bl[1], bl[2], br[0], br[1], br[2], tl[0], tl[1], tl[2], tr[0], tr[1], tr[2]);
        CHECK(bl[0] > 250 && bl[1] < 5 && bl[2] < 5, "%s BL expected Red", tag);
        CHECK(br[0] < 5 && br[1] > 250 && br[2] < 5, "%s BR expected Green", tag);
        CHECK(tl[0] > 250 && tl[1] > 250 && tl[2] < 5, "%s TL expected Yellow", tag);
        CHECK(tr[0] < 5 && tr[1] < 5 && tr[2] < 5, "%s TR expected Clear Black", tag);
        return true;
    };

    /* === Subtest 1: CPU-encoded Render ICB + Blit copyCommandsInBuffer + resetCommandsInBuffer === */
    MTLIndirectCommandBufferDescriptor *ricbDesc = [MTLIndirectCommandBufferDescriptor new];
    ricbDesc.commandTypes = MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed;
    ricbDesc.inheritPipelineState = NO;
    ricbDesc.inheritBuffers = NO;
    ricbDesc.maxVertexBufferBindCount = 4;
    ricbDesc.maxFragmentBufferBindCount = 4;

    id<MTLIndirectCommandBuffer> icbCpu = [dev newIndirectCommandBufferWithDescriptor:ricbDesc
                                                                      maxCommandCount:4
                                                                              options:MTLResourceStorageModeShared];
    id<MTLIndirectCommandBuffer> icbCopy = [dev newIndirectCommandBufferWithDescriptor:ricbDesc
                                                                       maxCommandCount:4
                                                                               options:MTLResourceStorageModePrivate];
    CHECK(icbCpu != nil && icbCopy != nil && icbCpu.size == 4, "ICB creation failed");

    /* Encode 3 slots on CPU */
    {
        id<MTLIndirectRenderCommand> c0 = [icbCpu indirectRenderCommandAtIndex:0];
        [c0 setRenderPipelineState:psoSolid];
        [c0 setVertexBuffer:vbuf offset:0 atIndex:0];
        [c0 setVertexBuffer:tintBuf offset:0 atIndex:1];
        [c0 setFragmentBuffer:mulBuf offset:0 atIndex:0];
        [c0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:1 baseInstance:0];

        id<MTLIndirectRenderCommand> c1 = [icbCpu indirectRenderCommandAtIndex:1];
        [c1 setRenderPipelineState:psoSolid];
        [c1 setVertexBuffer:vbuf offset:6 * sizeof(V2) atIndex:0];
        [c1 setVertexBuffer:tintBuf offset:16 atIndex:1];
        [c1 setFragmentBuffer:mulBuf offset:0 atIndex:0];
        [c1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16
                       indexBuffer:ibuf16 indexBufferOffset:0 instanceCount:1 baseVertex:4 baseInstance:0];

        id<MTLIndirectRenderCommand> c2 = [icbCpu indirectRenderCommandAtIndex:2];
        [c2 setRenderPipelineState:psoInvert];
        [c2 setVertexBuffer:vbuf offset:14 * sizeof(V2) atIndex:0];
        [c2 setVertexBuffer:tintBuf offset:32 atIndex:1];
        [c2 setFragmentBuffer:mulBuf offset:0 atIndex:0];
        [c2 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32
                       indexBuffer:ibuf32 indexBufferOffset:0 instanceCount:1 baseVertex:0 baseInstance:0];

        /* Slot 3: encode then reset on CPU -> must be skipped */
        id<MTLIndirectRenderCommand> c3 = [icbCpu indirectRenderCommandAtIndex:3];
        [c3 setRenderPipelineState:psoSolid];
        [c3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];
        [c3 reset];
    }

    /* Blit copy icbCpu[0..4) -> icbCopy[0..4), optimize, then execute icbCopy! */
    {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl resetCommandsInBuffer:icbCopy withRange:NSMakeRange(0, 4)];
        [bl copyIndirectCommandBuffer:icbCpu sourceRange:NSMakeRange(0, 4) destination:icbCopy destinationIndex:0];
        [bl optimizeIndirectCommandBuffer:icbCopy withRange:NSMakeRange(0, 4)];
        [bl endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re useResource:vbuf usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [re useResource:tintBuf usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [re useResource:mulBuf usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [re useResource:ibuf16 usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [re useResource:ibuf32 usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [re executeCommandsInBuffer:icbCopy withRange:NSMakeRange(0, 4)];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "CPU+Blit Render ICB CB failed: %s",
              cb.error ? cb.error.localizedDescription.UTF8String : "none");
        if (!verify_quadrants("CPU+Blit Render ICB")) return false;
    }

    /* === Subtest 2: GPU-Driven Render ICB + Private indirectBuffer range in SAME CommandBuffer === */
    id<MTLIndirectCommandBuffer> icbGpuRender = [dev newIndirectCommandBufferWithDescriptor:ricbDesc
                                                                            maxCommandCount:4
                                                                                    options:MTLResourceStorageModePrivate];
    id<MTLBuffer> privRangeBuf = [dev newBufferWithLength:64 options:MTLResourceStorageModePrivate];
    id<MTLArgumentEncoder> renc = [fnEncRender newArgumentEncoderWithBufferIndex:0];
    CHECK(renc != nil, "fnEncRender newArgumentEncoderWithBufferIndex:0 returned nil");
    id<MTLBuffer> rArgBuf = [dev newBufferWithLength:renc.encodedLength options:MTLResourceStorageModeShared];
    [renc setArgumentBuffer:rArgBuf offset:0];
    [renc setIndirectCommandBuffer:icbGpuRender atIndex:0];
    [renc setRenderPipelineState:psoSolid atIndex:1];
    [renc setRenderPipelineState:psoInvert atIndex:2];
    [renc setBuffer:vbuf offset:0 atIndex:3];
    [renc setBuffer:tintBuf offset:0 atIndex:4];
    [renc setBuffer:mulBuf offset:0 atIndex:5];
    [renc setBuffer:ibuf16 offset:0 atIndex:6];
    [renc setBuffer:ibuf32 offset:0 atIndex:7];
    [renc setBuffer:privRangeBuf offset:0 atIndex:8];

    {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        /* Encoder 1: GPU compute kernel writes icbGpuRender[0..3] AND privRangeBuf={0,4} */
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:psoEncRender];
        [ce useResource:icbGpuRender usage:MTLResourceUsageWrite];
        [ce useResource:privRangeBuf usage:MTLResourceUsageWrite];
        [ce setBuffer:rArgBuf offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [ce endEncoding];

        /* Encoder 2 (same CB!): RenderPass executes icbGpuRender using Private indirectBuffer range */
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re useResource:icbGpuRender usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [re useResource:privRangeBuf usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [re executeCommandsInBuffer:icbGpuRender indirectBuffer:privRangeBuf indirectBufferOffset:0];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "GPU-Driven Render ICB CB failed: %s",
              cb.error ? cb.error.localizedDescription.UTF8String : "none");
        if (!verify_quadrants("GPU-Driven Render ICB")) return false;
    }

    /* === Subtest 3: GPU-Driven Compute ICB (same Compute Encoder: encode -> execute!) === */
    MTLIndirectCommandBufferDescriptor *cicbDesc = [MTLIndirectCommandBufferDescriptor new];
    cicbDesc.commandTypes = MTLIndirectCommandTypeConcurrentDispatch | MTLIndirectCommandTypeConcurrentDispatchThreads;
    cicbDesc.inheritPipelineState = NO;
    cicbDesc.inheritBuffers = NO;
    cicbDesc.maxKernelBufferBindCount = 4;

    id<MTLIndirectCommandBuffer> icbGpuComp = [dev newIndirectCommandBufferWithDescriptor:cicbDesc
                                                                          maxCommandCount:4
                                                                                  options:MTLResourceStorageModePrivate];
    CHECK(icbGpuComp != nil, "Compute ICB creation failed");

    id<MTLBuffer> cInBuf = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
    id<MTLBuffer> cOutBuf = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
    id<MTLBuffer> cDeltaBuf = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
    uint32_t *cin = static_cast<uint32_t *>(cInBuf.contents);
    for (uint32_t i = 0; i < 64; ++i) cin[i] = i + 1u;
    memset(cOutBuf.contents, 0, 64 * sizeof(uint32_t));
    static_cast<uint32_t *>(cDeltaBuf.contents)[0] = 10u;

    id<MTLArgumentEncoder> cenc = [fnEncCompute newArgumentEncoderWithBufferIndex:0];
    CHECK(cenc != nil, "fnEncCompute newArgumentEncoderWithBufferIndex:0 returned nil");
    id<MTLBuffer> cArgBuf = [dev newBufferWithLength:cenc.encodedLength options:MTLResourceStorageModeShared];
    [cenc setArgumentBuffer:cArgBuf offset:0];
    [cenc setIndirectCommandBuffer:icbGpuComp atIndex:0];
    [cenc setComputePipelineState:psoAdd atIndex:1];
    [cenc setComputePipelineState:psoMul2 atIndex:2];
    [cenc setBuffer:cInBuf offset:0 atIndex:3];
    [cenc setBuffer:cOutBuf offset:0 atIndex:4];
    [cenc setBuffer:cDeltaBuf offset:0 atIndex:5];

    {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        /* BOTH encoding dispatch AND executeCommandsInBuffer in the EXACT SAME Compute Encoder! */
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:psoEncCompute];
        [ce useResource:icbGpuComp usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        [ce useResource:cInBuf usage:MTLResourceUsageRead];
        [ce useResource:cOutBuf usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        [ce useResource:cDeltaBuf usage:MTLResourceUsageRead];
        [ce setBuffer:cArgBuf offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [ce memoryBarrierWithScope:MTLBarrierScopeBuffers];
        [ce executeCommandsInBuffer:icbGpuComp withRange:NSMakeRange(0, 4)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "GPU-Driven Compute ICB CB failed: %s",
              cb.error ? cb.error.localizedDescription.UTF8String : "none");
    }

    const uint32_t *cout = static_cast<const uint32_t *>(cOutBuf.contents);
    for (uint32_t i = 0; i < 64; ++i) {
        const uint32_t added = (i + 1u) + 10u;
        const uint32_t expect = (i < 50u) ? (added * 2u + 1u) : added;
        CHECK(cout[i] == expect,
              "GPU Compute ICB mismatch at [%u]: got %u expect %u", i, cout[i], expect);
    }
    printf("  GPU-Driven Compute ICB (TG mem + barrier + partial-TG 50/32): 64/64 exact!\n");
    printf("[PASS] M9A Indirect Command Buffers verified!\n");
    return true;
}

/* ==========================================================================
 * M9B: Sparse Textures (MTLHeapTypeSparse + MTLResourceStateCommandEncoder)
 * ========================================================================== */
static bool test_m9b_sparse_textures(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- M9B: Sparse Textures (64 KiB PRT Tiles + Dynamic VA Map/Unmap/Move/Indirect) ---\n");

    CHECK(dev.sparseTileSizeInBytes == 65536u, "sparseTileSizeInBytes expected 65536, got %lu",
          (unsigned long)dev.sparseTileSizeInBytes);
    MTLSize tsRGBA8 = [dev sparseTileSizeWithTextureType:MTLTextureType2D
                                             pixelFormat:MTLPixelFormatRGBA8Unorm
                                             sampleCount:1];
    printf("  RGBA8Unorm 2D tileSize = %lux%lux%lu\n",
           (unsigned long)tsRGBA8.width, (unsigned long)tsRGBA8.height, (unsigned long)tsRGBA8.depth);
    CHECK(tsRGBA8.width == 128u && tsRGBA8.height == 128u && tsRGBA8.depth == 1u,
          "RGBA8Unorm 64 KiB tile expected 128x128x1");

    MTLSize tsBC1 = [dev sparseTileSizeWithTextureType:MTLTextureType2D
                                           pixelFormat:MTLPixelFormatBC1_RGBA
                                           sampleCount:1];
    printf("  BC1_RGBA 2D tileSize   = %lux%lux%lu\n",
           (unsigned long)tsBC1.width, (unsigned long)tsBC1.height, (unsigned long)tsBC1.depth);
    CHECK(tsBC1.width * tsBC1.height == 512u * 256u, "BC1 64 KiB tile expected 131072 texels");

    /* Verify pixel<->tile conversion helpers */
    MTLRegion pxReg = MTLRegionMake2D(64, 64, 128, 128);
    MTLRegion tileOut{}, tileIn{}, pxBack{};
    [dev convertSparsePixelRegions:&pxReg toTileRegions:&tileOut withTileSize:tsRGBA8
                     alignmentMode:MTLSparseTextureRegionAlignmentModeOutward numRegions:1];
    [dev convertSparsePixelRegions:&pxReg toTileRegions:&tileIn withTileSize:tsRGBA8
                     alignmentMode:MTLSparseTextureRegionAlignmentModeInward numRegions:1];
    [dev convertSparseTileRegions:&tileOut toPixelRegions:&pxBack withTileSize:tsRGBA8 numRegions:1];
    CHECK(tileOut.origin.x == 0 && tileOut.origin.y == 0 && tileOut.size.width == 2 && tileOut.size.height == 2,
          "Outward tile conversion mismatch");
    CHECK(tileIn.size.width == 0 && tileIn.size.height == 0, "Inward tile conversion mismatch");
    CHECK(pxBack.origin.x == 0 && pxBack.size.width == 256 && pxBack.size.height == 256,
          "Tile->pixel conversion mismatch");

    /* Create sparse heap with 8 physical 64 KiB tiles (512 KiB) */
    MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
    hd.type = MTLHeapTypeSparse;
    hd.storageMode = MTLStorageModePrivate;
    hd.size = 8u * 65536u;
    id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
    CHECK(heap != nil && heap.type == MTLHeapTypeSparse && heap.size == 8u * 65536u,
          "MTLHeapTypeSparse creation failed");
    CHECK(heap.usedSize == 0u, "Fresh sparse heap usedSize expected 0, got %lu",
          (unsigned long)heap.usedSize);

    /* Create two 256x256 mipmapped RGBA8Unorm sparse textures (each 2x2 tiles at mip 0 + mip tail) */
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:256 height:256 mipmapped:YES];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
    id<MTLTexture> texA = [heap newTextureWithDescriptor:td];
    id<MTLTexture> texB = [heap newTextureWithDescriptor:td];
    CHECK(texA != nil && texB != nil && texA.isSparse && texB.isSparse,
          "Sparse texture creation failed");
    printf("  texA: %lux%lu mips=%lu firstMipInTail=%lu tailBytes=%lu\n",
           (unsigned long)texA.width, (unsigned long)texA.height,
           (unsigned long)texA.mipmapLevelCount,
           (unsigned long)texA.firstMipmapInTail, (unsigned long)texA.tailSizeInBytes);
    CHECK(texA.firstMipmapInTail >= 1u && texA.firstMipmapInTail < texA.mipmapLevelCount &&
          texA.tailSizeInBytes >= 65536u,
          "Sparse mip tail metadata invalid");

    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "kernel void k_sample_sparse(texture2d<float> t [[texture(0)]],\n"
         "                            device float4 *out [[buffer(0)]],\n"
         "                            uint gid [[thread_position_in_grid]]) {\n"
         "    if (gid != 0) return;\n"
         "    constexpr sampler s(filter::nearest, mip_filter::nearest);\n"
         "    // Sample center of each of the 4 128x128 tiles at mip 0 + mip 2 (in tail)\n"
         "    out[0] = t.sparse_sample(s, float2(0.25, 0.25), level(0)).value();\n"
         "    out[1] = t.sparse_sample(s, float2(0.75, 0.25), level(0)).value();\n"
         "    out[2] = t.sparse_sample(s, float2(0.25, 0.75), level(0)).value();\n"
         "    out[3] = t.sparse_sample(s, float2(0.75, 0.75), level(0)).value();\n"
         "    out[4] = t.sparse_read(uint2(16, 16), 2).value();\n"
         "}\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    CHECK(lib != nil, "M9B shader compile failed: %s", err ? err.localizedDescription.UTF8String : "nil");
    id<MTLComputePipelineState> psoSample =
        [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k_sample_sparse"] error:&err];
    CHECK(psoSample != nil, "M9B PSO failed");

    /* Staging buffers for 128x128 tile uploads (Red, Green) and 64x64 mip2 (Blue) */
    const NSUInteger tileBytes = 128u * 128u * 4u;
    id<MTLBuffer> redBuf = [dev newBufferWithLength:tileBytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> greenBuf = [dev newBufferWithLength:tileBytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> blueMip2 = [dev newBufferWithLength:64u * 64u * 4u options:MTLResourceStorageModeShared];
    id<MTLBuffer> outBuf = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
    auto fill_rgba = [](void *p, size_t n, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        uint8_t *u = static_cast<uint8_t *>(p);
        for (size_t i = 0; i < n; ++i) { u[i*4]=r; u[i*4+1]=g; u[i*4+2]=b; u[i*4+3]=a; }
    };
    fill_rgba(redBuf.contents, 128u * 128u, 255, 0, 0, 255);
    fill_rgba(greenBuf.contents, 128u * 128u, 0, 255, 0, 255);
    fill_rgba(blueMip2.contents, 64u * 64u, 0, 0, 255, 255);

    auto near = [](float a, float b) { return fabsf(a - b) < 0.02f; };

    /* 1. Map tile (1,0) and (0,1) + mip tail of texA; upload Red to (1,0), Green to (0,1), Blue to mip2 */
    {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLResourceStateCommandEncoder> rse = [cb resourceStateCommandEncoder];
        CHECK(rse != nil, "resourceStateCommandEncoder returned nil");
        MTLRegion regs[2] = { MTLRegionMake2D(1, 0, 1, 1), MTLRegionMake2D(0, 1, 1, 1) };
        NSUInteger mips[2] = { 0, 0 };
        NSUInteger slices[2] = { 0, 0 };
        [rse updateTextureMappings:texA mode:MTLSparseTextureMappingModeMap
                           regions:regs mipLevels:mips slices:slices numRegions:2];
        /* Also map mip tail via mipLevel = firstMipmapInTail */
        [rse updateTextureMapping:texA mode:MTLSparseTextureMappingModeMap
                           region:MTLRegionMake2D(0, 0, 1, 1) mipLevel:texA.firstMipmapInTail slice:0];
        [rse endEncoding];

        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromBuffer:redBuf sourceOffset:0 sourceBytesPerRow:128*4 sourceBytesPerImage:tileBytes
                sourceSize:MTLSizeMake(128, 128, 1)
                 toTexture:texA destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(128, 0, 0)];
        [bl copyFromBuffer:greenBuf sourceOffset:0 sourceBytesPerRow:128*4 sourceBytesPerImage:tileBytes
                sourceSize:MTLSizeMake(128, 128, 1)
                 toTexture:texA destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 128, 0)];
        [bl copyFromBuffer:blueMip2 sourceOffset:0 sourceBytesPerRow:64*4 sourceBytesPerImage:64*64*4
                sourceSize:MTLSizeMake(64, 64, 1)
                 toTexture:texA destinationSlice:0 destinationLevel:2 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [bl endEncoding];

        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:psoSample];
        [ce setTexture:texA atIndex:0];
        [ce setBuffer:outBuf offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce endEncoding];

        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "M9B map+sample CB failed: %s",
              cb.error ? cb.error.localizedDescription.UTF8String : "none");
    }

    const float *o = static_cast<const float *>(outBuf.contents);
    printf("  After map (1,0)+(0,1)+tail: T00=(%.1f,%.1f,%.1f,%.1f) T10=(%.1f,%.1f,%.1f) T01=(%.1f,%.1f,%.1f) T11=(%.1f,%.1f,%.1f) M2=(%.1f,%.1f,%.1f) heapUsed=%lu KiB\n",
           o[0],o[1],o[2],o[3], o[4],o[5],o[6], o[8],o[9],o[10], o[12],o[13],o[14], o[16],o[17],o[18],
           (unsigned long)(heap.usedSize / 1024u));
    CHECK(near(o[0],0) && near(o[1],0) && near(o[2],0) && near(o[3],0), "Unmapped T00 expected (0,0,0,0)");
    CHECK(near(o[4],1) && near(o[5],0) && near(o[6],0), "Mapped T10 expected Red");
    CHECK(near(o[8],0) && near(o[9],1) && near(o[10],0), "Mapped T01 expected Green");
    CHECK(near(o[12],0) && near(o[13],0) && near(o[14],0) && near(o[15],0), "Unmapped T11 expected (0,0,0,0)");
    CHECK(near(o[16],0) && near(o[17],0) && near(o[18],1), "Mapped mip2 tail expected Blue");
    CHECK(heap.usedSize == 3u * 65536u, "Expected 3 tiles used in heap, got %lu", (unsigned long)heap.usedSize);

    /* 2. Zero-copy move tile (1,0) from texA -> texB (0,0), AND indirect unmap of texA (0,1)! */
    struct IndirectMapBuf {
        uint32_t numMappings;
        MTLMapIndirectArguments m0;
    };
    IndirectMapBuf imap{};
    imap.numMappings = 1u;
    imap.m0 = { 0, 1, 0, 1, 1, 1, 0, 0 }; /* tile (0,1) at mip 0 slice 0 */
    id<MTLBuffer> imapBuf = [dev newBufferWithBytes:&imap length:sizeof(imap) options:MTLResourceStorageModeShared];

    {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLResourceStateCommandEncoder> rse = [cb resourceStateCommandEncoder];
        [rse moveTextureMappingsFromTexture:texA sourceSlice:0 sourceLevel:0
                               sourceOrigin:MTLOriginMake(1, 0, 0) sourceSize:MTLSizeMake(1, 1, 1)
                                  toTexture:texB destinationSlice:0 destinationLevel:0
                          destinationOrigin:MTLOriginMake(0, 0, 0)];
        [rse updateTextureMapping:texA mode:MTLSparseTextureMappingModeUnmap
                   indirectBuffer:imapBuf indirectBufferOffset:0];
        [rse endEncoding];

        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:psoSample];
        [ce setTexture:texA atIndex:0];
        [ce setBuffer:outBuf offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce endEncoding];

        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "M9B move+indirect-unmap CB failed");
    }
    CHECK(near(o[4],0) && near(o[5],0) && near(o[6],0), "texA T10 after move expected (0,0,0,0)");
    CHECK(near(o[8],0) && near(o[9],0) && near(o[10],0), "texA T01 after indirect unmap expected (0,0,0,0)");
    CHECK(heap.usedSize == 2u * 65536u, "Expected 2 tiles used (texA tail + texB T00), got %lu",
          (unsigned long)heap.usedSize);

    /* Sample texB -> tile (0,0) must contain texA's exact Red data with ZERO copy! */
    {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:psoSample];
        [ce setTexture:texB atIndex:0];
        [ce setBuffer:outBuf offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "M9B sample texB failed");
    }
    printf("  After zero-copy move to texB(0,0): texB T00=(%.1f,%.1f,%.1f) T10=(%.1f,%.1f,%.1f) heapUsed=%lu KiB\n",
           o[0],o[1],o[2], o[4],o[5],o[6], (unsigned long)(heap.usedSize / 1024u));
    CHECK(near(o[0],1) && near(o[1],0) && near(o[2],0), "texB T00 expected moved Red data");
    CHECK(near(o[4],0) && near(o[5],0) && near(o[6],0), "texB T10 expected unmapped zero");

    printf("[PASS] M9B Sparse Textures verified!\n");
    return true;
}

static uint16_t float_to_half(float f) {
    __fp16 h = static_cast<__fp16>(f);
    uint16_t bits = 0u;
    memcpy(&bits, &h, 2u);
    return bits;
}

/* ==========================================================================
 * M9C: Tessellation (Quad & Triangle Patches, [[stage_in]] PerPatch &
 *      PerPatchControlPoint, drawPatches / drawIndexedPatches u16 & u32,
 *      patchIndexBuffer, all 4 partition modes, factor scale, edge culling,
 *      GPU-driven indirect drawPatches with Private factor & indirect buffers)
 * ========================================================================== */
static bool test_m9c_tessellation(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n=== M9C: Hardware Tessellation ===\n");
    NSString *src = @R"(
#include <metal_stdlib>
using namespace metal;

struct QuadCP {
    float2 pos [[attribute(0)]];
};
struct QuadPatchIn {
    patch_control_point<QuadCP> cp;
    float4 tint [[attribute(1)]];
};
struct VSOut {
    float4 position [[position]];
    float4 color;
};

[[patch(quad, 4)]]
vertex VSOut quad_tess_vs(QuadPatchIn in [[stage_in]],
                          float2 uv [[position_in_patch]],
                          uint pid [[patch_id]]) {
    float2 p0 = mix(in.cp[0].pos, in.cp[1].pos, uv.x);
    float2 p1 = mix(in.cp[3].pos, in.cp[2].pos, uv.x);
    float2 p  = mix(p0, p1, uv.y);
    VSOut o;
    o.position = float4(p, 0.0f, 1.0f);
    o.color = float4(uv.x * in.tint.r, uv.y * in.tint.g, in.tint.b, 1.0f);
    return o;
}

struct TriCP {
    float2 pos [[attribute(0)]];
};
struct TriPatchIn {
    patch_control_point<TriCP> cp;
};

[[patch(triangle, 3)]]
vertex VSOut tri_tess_vs(TriPatchIn in [[stage_in]],
                         float3 bary [[position_in_patch]],
                         uint pid [[patch_id]],
                         uint iid [[instance_id]]) {
    float2 p = in.cp[0].pos * bary.x + in.cp[1].pos * bary.y + in.cp[2].pos * bary.z;
    /* Offset left/right by instance_id (1 -> left half, 2 -> right half) */
    p.x = p.x * 0.45f + ((iid == 1u) ? -0.5f : 0.5f);
    VSOut o;
    o.position = float4(p, 0.0f, 1.0f);
    o.color = float4((iid == 1u) ? 1.0f : 0.0f, (iid == 2u) ? 1.0f : 0.0f, bary.x, 1.0f);
    return o;
}

fragment float4 tess_fs(VSOut in [[stage_in]]) {
    return in.color;
}

struct QuadFactors {
    half edge[4];
    half inside[2];
};
struct DrawPatchInd {
    uint patchCount;
    uint instanceCount;
    uint patchStart;
    uint baseInstance;
};

kernel void write_tess_indirect(device QuadFactors *fac [[buffer(0)]],
                                device DrawPatchInd *ind [[buffer(1)]],
                                uint tid [[thread_position_in_grid]]) {
    if (tid != 0u) return;
    fac[0].edge[0] = half(5.0h);
    fac[0].edge[1] = half(3.0h);
    fac[0].edge[2] = half(7.0h);
    fac[0].edge[3] = half(4.0h);
    fac[0].inside[0] = half(6.0h);
    fac[0].inside[1] = half(5.0h);
    ind[0].patchCount = 1u;
    ind[0].instanceCount = 1u;
    ind[0].patchStart = 0u;
    ind[0].baseInstance = 0u;
}
)";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    CHECK(lib != nil, "M9C library compile failed: %s", err ? err.localizedDescription.UTF8String : "nil");
    id<MTLFunction> fnQuadVS = [lib newFunctionWithName:@"quad_tess_vs"];
    id<MTLFunction> fnTriVS  = [lib newFunctionWithName:@"tri_tess_vs"];
    id<MTLFunction> fnFS     = [lib newFunctionWithName:@"tess_fs"];
    id<MTLFunction> fnIndCS  = [lib newFunctionWithName:@"write_tess_indirect"];
    CHECK(fnQuadVS && fnTriVS && fnFS && fnIndCS, "M9C functions missing");

    id<MTLComputePipelineState> psoIndCS = [dev newComputePipelineStateWithFunction:fnIndCS error:&err];
    CHECK(psoIndCS != nil, "M9C compute PSO failed: %s", err ? err.localizedDescription.UTF8String : "nil");

    const uint32_t W = 64u, H = 64u;
    MTLTextureDescriptor *rtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                   width:W height:H mipmapped:NO];
    rtd.usage = MTLTextureUsageRenderTarget;
    rtd.storageMode = MTLStorageModeShared;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:rtd];
    CHECK(rt != nil, "M9C RT alloc failed");
    std::vector<uint8_t> px(W * H * 4u, 0u);

    auto makeQuadPso = [&](MTLTessellationPartitionMode mode, BOOL scaleEn,
                           MTLTessellationFactorStepFunction stepFn) -> id<MTLRenderPipelineState> {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;
        vd.attributes[0].offset = 0;
        vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(float) * 2u;
        vd.layouts[0].stepFunction = MTLVertexStepFunctionPerPatchControlPoint;
        vd.layouts[0].stepRate = 1;

        vd.attributes[1].format = MTLVertexFormatFloat4;
        vd.attributes[1].offset = 0;
        vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = sizeof(float) * 4u;
        vd.layouts[1].stepFunction = MTLVertexStepFunctionPerPatch;
        vd.layouts[1].stepRate = 1;

        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = fnQuadVS;
        rpd.fragmentFunction = fnFS;
        rpd.vertexDescriptor = vd;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.tessellationPartitionMode = mode;
        rpd.maxTessellationFactor = 16;
        rpd.tessellationFactorScaleEnabled = scaleEn;
        rpd.tessellationFactorFormat = MTLTessellationFactorFormatHalf;
        rpd.tessellationControlPointIndexType = MTLTessellationControlPointIndexTypeNone;
        rpd.tessellationFactorStepFunction = stepFn;
        rpd.tessellationOutputWindingOrder = MTLWindingCounterClockwise;
        NSError *pe = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&pe];
        if (!pso) {
            fprintf(stderr, "  Quad PSO compile err: %s\n", pe ? pe.localizedDescription.UTF8String : "nil");
        }
        return pso;
    };

    /* 2 quad patches: patch 0 = full-screen quad w/ red tint, patch 1 = full-screen quad w/ (1,1,0.5) tint */
    const float quadCps[16] = {
        -1.0f,-1.0f,  1.0f,-1.0f,  1.0f, 1.0f, -1.0f, 1.0f,
        -1.0f,-1.0f,  1.0f,-1.0f,  1.0f, 1.0f, -1.0f, 1.0f,
    };
    const float patchTints[8] = {
        1.0f, 0.0f, 0.0f, 1.0f, /* patch 0 */
        1.0f, 1.0f, 0.5f, 1.0f, /* patch 1 */
    };
    const uint32_t patchIdx[2] = { 1u, 0u };
    id<MTLBuffer> quadCpBuf = [dev newBufferWithBytes:quadCps length:sizeof(quadCps) options:MTLResourceStorageModeShared];
    id<MTLBuffer> tintBuf   = [dev newBufferWithBytes:patchTints length:sizeof(patchTints) options:MTLResourceStorageModeShared];
    id<MTLBuffer> pIdxBuf   = [dev newBufferWithBytes:patchIdx length:sizeof(patchIdx) options:MTLResourceStorageModeShared];

    /* 1. Test all 4 partition modes on quad patch 1 via patchIndexBuffer (watertight UV check) */
    const MTLTessellationPartitionMode modes[4] = {
        MTLTessellationPartitionModePow2,
        MTLTessellationPartitionModeInteger,
        MTLTessellationPartitionModeFractionalOdd,
        MTLTessellationPartitionModeFractionalEven,
    };
    const char *modeNames[4] = { "Pow2", "Integer", "FractionalOdd", "FractionalEven" };
    for (int m = 0; m < 4; ++m) {
        id<MTLRenderPipelineState> qpso = makeQuadPso(modes[m], (m == 1), MTLTessellationFactorStepFunctionPerPatch);
        CHECK(qpso != nil, "M9C Quad PSO (%s) creation failed", modeNames[m]);
        MTLQuadTessellationFactorsHalf facs[2] = {};
        /* Patch 1 factors: asymmetric edges & interior */
        const float ef = (m == 1) ? 2.5f : 3.5f;
        facs[1].edgeTessellationFactor[0] = float_to_half(ef);
        facs[1].edgeTessellationFactor[1] = float_to_half(ef + 1.0f);
        facs[1].edgeTessellationFactor[2] = float_to_half(ef + 2.0f);
        facs[1].edgeTessellationFactor[3] = float_to_half(ef + 0.5f);
        facs[1].insideTessellationFactor[0] = float_to_half(ef + 1.5f);
        facs[1].insideTessellationFactor[1] = float_to_half(ef + 0.5f);
        id<MTLBuffer> facBuf = [dev newBufferWithBytes:facs length:sizeof(facs) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 1.0, 1.0); /* blue sentinel for cracks */
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:qpso];
        [re setVertexBuffer:quadCpBuf offset:0 atIndex:0];
        [re setVertexBuffer:tintBuf offset:0 atIndex:1];
        [re setTessellationFactorBuffer:facBuf offset:0 instanceStride:0];
        if (m == 1) [re setTessellationFactorScale:2.0f];
        [re drawPatches:4 patchStart:0 patchCount:1 patchIndexBuffer:pIdxBuf patchIndexBufferOffset:0
          instanceCount:1 baseInstance:0];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "M9C Quad (%s) CB failed: %s",
              modeNames[m], cb.error ? cb.error.localizedDescription.UTF8String : "none");

        [rt getBytes:px.data() bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        int cracks = 0;
        int maxErr = 0;
        for (uint32_t y = 0u; y < H; ++y) {
            for (uint32_t x = 0u; x < W; ++x) {
                const uint8_t *p = &px[(y * W + x) * 4u];
                /* Blue channel MUST be ~128 (0.5), NEVER 255 (clear sentinel)! */
                if (p[2] > 160u) cracks++;
                float expU = (float(x) + 0.5f) / float(W);
                float expV = 1.0f - (float(y) + 0.5f) / float(H);
                int eR = abs(int(p[0]) - int(expU * 255.0f + 0.5f));
                int eG = abs(int(p[1]) - int(expV * 255.0f + 0.5f));
                if (eR > maxErr) maxErr = eR;
                if (eG > maxErr) maxErr = eG;
            }
        }
        printf("  Quad [%s]: cracks=%d maxUVErr=%d/255\n", modeNames[m], cracks, maxErr);
        CHECK(cracks == 0 && maxErr <= 3, "M9C Quad (%s) failed: cracks=%d maxErr=%d",
              modeNames[m], cracks, maxErr);
    }

    /* 2. Edge culling test (edge factor <= 0 must emit 0 triangles, leaving Blue clear untouched) */
    {
        id<MTLRenderPipelineState> qpso = makeQuadPso(MTLTessellationPartitionModeInteger, NO,
                                                      MTLTessellationFactorStepFunctionConstant);
        CHECK(qpso != nil, "M9C cull PSO failed");
        MTLQuadTessellationFactorsHalf cullFac{};
        cullFac.edgeTessellationFactor[0] = float_to_half(4.0f);
        cullFac.edgeTessellationFactor[1] = float_to_half(4.0f);
        cullFac.edgeTessellationFactor[2] = float_to_half(0.0f); /* cull! */
        cullFac.edgeTessellationFactor[3] = float_to_half(4.0f);
        cullFac.insideTessellationFactor[0] = float_to_half(4.0f);
        cullFac.insideTessellationFactor[1] = float_to_half(4.0f);
        id<MTLBuffer> facBuf = [dev newBufferWithBytes:&cullFac length:sizeof(cullFac) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 1.0, 1.0);
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:qpso];
        [re setVertexBuffer:quadCpBuf offset:0 atIndex:0];
        [re setVertexBuffer:tintBuf offset:0 atIndex:1];
        [re setTessellationFactorBuffer:facBuf offset:0 instanceStride:0];
        [re drawPatches:4 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0
          instanceCount:1 baseInstance:0];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "M9C cull CB failed");
        [rt getBytes:px.data() bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        int nonBlue = 0;
        for (uint32_t i = 0u; i < W * H; ++i) {
            if (px[i * 4u + 0] != 0u || px[i * 4u + 1] != 0u || px[i * 4u + 2] != 255u) nonBlue++;
        }
        printf("  Quad cull (edge=0): nonBluePx=%d\n", nonBlue);
        CHECK(nonBlue == 0, "M9C culled patch emitted %d pixels", nonBlue);
    }

    /* 3. Triangle tessellation + drawIndexedPatches (UInt16 & UInt32) + 2 instances (baseInstance=1) */
    for (int use32 = 0; use32 < 2; ++use32) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;
        vd.attributes[0].offset = 0;
        vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(float) * 2u;
        vd.layouts[0].stepFunction = MTLVertexStepFunctionPerPatchControlPoint;
        vd.layouts[0].stepRate = 1;

        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = fnTriVS;
        rpd.fragmentFunction = fnFS;
        rpd.vertexDescriptor = vd;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.tessellationPartitionMode = use32 ? MTLTessellationPartitionModeFractionalOdd
                                              : MTLTessellationPartitionModeInteger;
        rpd.maxTessellationFactor = 16;
        rpd.tessellationFactorScaleEnabled = NO;
        rpd.tessellationFactorFormat = MTLTessellationFactorFormatHalf;
        rpd.tessellationControlPointIndexType = use32 ? MTLTessellationControlPointIndexTypeUInt32
                                                      : MTLTessellationControlPointIndexTypeUInt16;
        rpd.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionPerPatchAndPerInstance;
        rpd.tessellationOutputWindingOrder = MTLWindingCounterClockwise;
        id<MTLRenderPipelineState> tpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        CHECK(tpso != nil, "M9C Tri PSO (u%d) failed: %s", use32 ? 32 : 16,
              err ? err.localizedDescription.UTF8String : "nil");

        /* Control point pool with non-trivial indexing */
        const float triCps[8] = {
            9.0f, 9.0f,     /* dummy idx 0 */
            -1.0f, -0.8f,   /* idx 1: bottom-left */
             1.0f, -0.8f,   /* idx 2: bottom-right */
             0.0f,  0.8f,   /* idx 3: top */
        };
        const uint16_t cpIdx16[3] = { 1u, 2u, 3u };
        const uint32_t cpIdx32[3] = { 1u, 2u, 3u };
        id<MTLBuffer> triCpBuf = [dev newBufferWithBytes:triCps length:sizeof(triCps) options:MTLResourceStorageModeShared];
        id<MTLBuffer> cpIdxBuf = use32
            ? [dev newBufferWithBytes:cpIdx32 length:sizeof(cpIdx32) options:MTLResourceStorageModeShared]
            : [dev newBufferWithBytes:cpIdx16 length:sizeof(cpIdx16) options:MTLResourceStorageModeShared];

        /* 2 instances of triangle factors (instanceStride = 8 bytes) */
        MTLTriangleTessellationFactorsHalf tfacs[2] = {};
        for (int inst = 0; inst < 2; ++inst) {
            float f = inst ? 5.0f : 4.0f;
            tfacs[inst].edgeTessellationFactor[0] = float_to_half(f);
            tfacs[inst].edgeTessellationFactor[1] = float_to_half(f + 1.0f);
            tfacs[inst].edgeTessellationFactor[2] = float_to_half(f);
            tfacs[inst].insideTessellationFactor  = float_to_half(f);
        }
        id<MTLBuffer> tfacBuf = [dev newBufferWithBytes:tfacs length:sizeof(tfacs) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:tpso];
        [re setVertexBuffer:triCpBuf offset:0 atIndex:0];
        [re setTessellationFactorBuffer:tfacBuf offset:0 instanceStride:sizeof(MTLTriangleTessellationFactorsHalf)];
        [re drawIndexedPatches:3 patchStart:0 patchCount:1
              patchIndexBuffer:nil patchIndexBufferOffset:0
       controlPointIndexBuffer:cpIdxBuf controlPointIndexBufferOffset:0
                 instanceCount:2 baseInstance:1];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "M9C Tri (u%d) CB failed", use32 ? 32 : 16);

        [rt getBytes:px.data() bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        /* Left triangle centroid around x=16, y=38 -> Red (inst 1); Right triangle around x=48, y=38 -> Green (inst 2) */
        const uint8_t *pL = &px[(38u * W + 16u) * 4u];
        const uint8_t *pR = &px[(38u * W + 48u) * 4u];
        int redPx = 0, greenPx = 0;
        for (uint32_t i = 0u; i < W * H; ++i) {
            if (px[i * 4u + 0] > 200u && px[i * 4u + 1] < 20u) redPx++;
            if (px[i * 4u + 1] > 200u && px[i * 4u + 0] < 20u) greenPx++;
        }
        printf("  Tri drawIndexedPatches(u%d): L=(%u,%u,%u) R=(%u,%u,%u) redPx=%d greenPx=%d\n",
               use32 ? 32 : 16, pL[0],pL[1],pL[2], pR[0],pR[1],pR[2], redPx, greenPx);
        CHECK(pL[0] == 255u && pL[1] == 0u && pL[2] > 40u, "M9C Tri left inst expected Red+bary");
        CHECK(pR[0] == 0u && pR[1] == 255u && pR[2] > 40u, "M9C Tri right inst expected Green+bary");
        CHECK(redPx > 500 && greenPx > 500 && abs(redPx - greenPx) < 40,
              "M9C Tri area mismatch redPx=%d greenPx=%d", redPx, greenPx);
    }

    /* 4. GPU-Driven Indirect drawPatches with Private factor & indirect buffers in SAME CB */
    {
        id<MTLRenderPipelineState> qpso = makeQuadPso(MTLTessellationPartitionModeInteger, NO,
                                                      MTLTessellationFactorStepFunctionConstant);
        CHECK(qpso != nil, "M9C indirect quad PSO failed");
        id<MTLBuffer> privFac = [dev newBufferWithLength:64 options:MTLResourceStorageModePrivate];
        id<MTLBuffer> privInd = [dev newBufferWithLength:64 options:MTLResourceStorageModePrivate];

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:psoIndCS];
        [ce setBuffer:privFac offset:0 atIndex:0];
        [ce setBuffer:privInd offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 1.0, 1.0);
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:qpso];
        [re setVertexBuffer:quadCpBuf offset:0 atIndex:0];
        [re setVertexBuffer:tintBuf offset:0 atIndex:1];
        [re setTessellationFactorBuffer:privFac offset:0 instanceStride:0];
        [re drawPatches:4 patchIndexBuffer:pIdxBuf patchIndexBufferOffset:0
         indirectBuffer:privInd indirectBufferOffset:0];
        [re endEncoding];

        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "M9C GPU-driven indirect CB failed: %s",
              cb.error ? cb.error.localizedDescription.UTF8String : "none");

        [rt getBytes:px.data() bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        int cracks = 0;
        for (uint32_t i = 0u; i < W * H; ++i) {
            if (px[i * 4u + 2] > 160u) cracks++;
        }
        printf("  GPU-Driven Indirect Quad (Private fac+ind): cracks=%d\n", cracks);
        CHECK(cracks == 0, "M9C GPU-driven indirect quad had %d crack pixels", cracks);
    }

    printf("[PASS] M9C Tessellation verified!\n");
    return true;
}

/* ==========================================================================
 * M9D: Native GFX11 Fast-Launch-2 Mesh & Object Shaders
 * ========================================================================== */
static bool test_m9d_mesh_shaders(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n=== M9D: Native GFX11 Mesh & Object Shaders ===\n");
    NSString *src = @R"(
#include <metal_stdlib>
using namespace metal;

struct VOut {
    float4 position [[position]];
    float4 color;
};
struct POut {
    float4 tint;
};

using SimpleMesh = metal::mesh<VOut, POut, 16, 8, metal::topology::triangle>;

struct MeshArgs {
    uint emitPrim;
    float scale;
};

[[mesh]]
void simple_mesh(SimpleMesh outMesh,
                 constant MeshArgs &args [[buffer(0)]],
                 uint tid [[thread_index_in_threadgroup]],
                 uint3 tgid [[threadgroup_position_in_grid]],
                 uint3 ntg [[threadgroups_per_grid]]) {
    if (tid == 0u) {
        outMesh.set_primitive_count(args.emitPrim);
    }
    if (args.emitPrim == 0u) return;

    /* Emit 2 triangles (a quad) with distinct per-primitive tints! */
    float s = args.scale;
    float2 pos[4] = {
        float2(-s, -s),
        float2( s, -s),
        float2( s,  s),
        float2(-s,  s),
    };
    float4 col[4] = {
        float4(1.0f, 1.0f, 1.0f, 1.0f),
        float4(1.0f, 1.0f, 1.0f, 1.0f),
        float4(1.0f, 1.0f, 1.0f, 1.0f),
        float4(1.0f, 1.0f, 1.0f, 1.0f),
    };
    if (tid < 4u) {
        VOut v;
        v.position = float4(pos[tid], 0.0f, 1.0f);
        v.color = col[tid];
        outMesh.set_vertex(tid, v);
    }
    if (tid == 0u) {
        /* Lower-right triangle (0,1,2) -> Red tint; Upper-left (0,2,3) -> Green tint */
        outMesh.set_index(0u, 0u);
        outMesh.set_index(1u, 1u);
        outMesh.set_index(2u, 2u);
        POut p0;
        p0.tint = float4(1.0f, 0.0f, float(ntg.x) * 0.25f, 1.0f);
        outMesh.set_primitive(0u, p0);

        if (args.emitPrim >= 2u) {
            outMesh.set_index(3u, 0u);
            outMesh.set_index(4u, 2u);
            outMesh.set_index(5u, 3u);
            POut p1;
            p1.tint = float4(0.0f, 1.0f, float(tgid.x + 1u) * 0.25f, 1.0f);
            outMesh.set_primitive(1u, p1);
        }
    }
}

struct FragIn {
    VOut v;
    POut p;
};

fragment float4 mesh_fs(FragIn in [[stage_in]]) {
    return float4(in.v.color.rgb * in.p.tint.rgb, 1.0f);
}

struct ObjPayload {
    float offsetX;
    float4 color;
    uint objIdx;
    uint magic;
};

[[object]]
void cull_obj(object_data ObjPayload &payload [[payload]],
              mesh_grid_properties mgp,
              uint tid [[thread_index_in_threadgroup]],
              uint3 otgid [[threadgroup_position_in_grid]]) {
    if (tid == 0u) {
        if (otgid.x == 1u) {
            /* Cull center object threadgroup! */
            mgp.set_threadgroups_per_grid(uint3(0u, 0u, 0u));
        } else {
            payload.offsetX = (otgid.x == 0u) ? -0.6f : 0.6f;
            payload.color   = (otgid.x == 0u) ? float4(1.0f, 0.0f, 0.0f, 1.0f)
                                              : float4(0.0f, 1.0f, 0.0f, 1.0f);
            payload.objIdx  = otgid.x;
            payload.magic   = 0x1234u + otgid.x;
            mgp.set_threadgroups_per_grid(uint3(1u, 1u, 1u));
        }
    }
}

[[mesh]]
void obj_driven_mesh(SimpleMesh outMesh,
                     const object_data ObjPayload &payload [[payload]],
                     uint tid [[thread_index_in_threadgroup]],
                     uint3 ntg [[threadgroups_per_grid]]) {
    if (tid == 0u) {
        outMesh.set_primitive_count(2u);
    }
    float cx = payload.offsetX;
    float hw = 0.25f;
    float2 pos[4] = {
        float2(cx - hw, -0.5f),
        float2(cx + hw, -0.5f),
        float2(cx + hw,  0.5f),
        float2(cx - hw,  0.5f),
    };
    if (tid < 4u) {
        VOut v;
        v.position = float4(pos[tid], 0.0f, 1.0f);
        /* Verify payload integrity (objIdx + magic + ntg.x == 1) in blue channel */
        float bCheck = (payload.magic == (0x1234u + payload.objIdx) && ntg.x == 1u)
                           ? (0.25f + 0.25f * float(payload.objIdx))
                           : 0.0f;
        v.color = float4(payload.color.r, payload.color.g, bCheck, 1.0f);
        outMesh.set_vertex(tid, v);
    }
    if (tid == 0u) {
        outMesh.set_index(0u, 0u); outMesh.set_index(1u, 1u); outMesh.set_index(2u, 2u);
        outMesh.set_index(3u, 0u); outMesh.set_index(4u, 2u); outMesh.set_index(5u, 3u);
        POut p;
        p.tint = float4(1.0f, 1.0f, 1.0f, 1.0f);
        outMesh.set_primitive(0u, p);
        outMesh.set_primitive(1u, p);
    }
}

struct DispatchArgs {
    uint gx;
    uint gy;
    uint gz;
};

kernel void write_mesh_indirect(device DispatchArgs *out [[buffer(0)]],
                                uint tid [[thread_position_in_grid]]) {
    if (tid == 0u) {
        out[0].gx = 2u;
        out[0].gy = 1u;
        out[0].gz = 1u;
    }
}
)";
    NSError *err = nil;
    MTLCompileOptions *copts = [[MTLCompileOptions alloc] init];
    copts.languageVersion = MTLLanguageVersion3_0;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:copts error:&err];
    CHECK(lib != nil, "M9D library compile failed: %s", err ? err.localizedDescription.UTF8String : "nil");
    id<MTLFunction> fnSimpleMesh = [lib newFunctionWithName:@"simple_mesh"];
    id<MTLFunction> fnMeshFS     = [lib newFunctionWithName:@"mesh_fs"];
    id<MTLFunction> fnCullObj    = [lib newFunctionWithName:@"cull_obj"];
    id<MTLFunction> fnObjMesh    = [lib newFunctionWithName:@"obj_driven_mesh"];
    id<MTLFunction> fnIndCS      = [lib newFunctionWithName:@"write_mesh_indirect"];
    CHECK(fnSimpleMesh && fnMeshFS && fnCullObj && fnObjMesh && fnIndCS, "M9D functions missing");
    CHECK(fnSimpleMesh.functionType == MTLFunctionTypeMesh, "simple_mesh wrong functionType=%lu",
          (unsigned long)fnSimpleMesh.functionType);
    CHECK(fnCullObj.functionType == MTLFunctionTypeObject, "cull_obj wrong functionType=%lu",
          (unsigned long)fnCullObj.functionType);

    id<MTLComputePipelineState> psoIndCS = [dev newComputePipelineStateWithFunction:fnIndCS error:&err];
    CHECK(psoIndCS != nil, "M9D indirect CS PSO failed: %s", err ? err.localizedDescription.UTF8String : "nil");

    /* Pipeline 1: Mesh-only (no object shader) */
    MTLMeshRenderPipelineDescriptor *md1 = [[MTLMeshRenderPipelineDescriptor alloc] init];
    md1.meshFunction = fnSimpleMesh;
    md1.fragmentFunction = fnMeshFS;
    md1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    MTLRenderPipelineReflection *refl1 = nil;
    id<MTLRenderPipelineState> meshOnlyPso =
        [dev newRenderPipelineStateWithMeshDescriptor:md1
                                              options:MTLPipelineOptionBindingInfo
                                           reflection:&refl1
                                                error:&err];
    CHECK(meshOnlyPso != nil && !meshOnlyPso.supportIndirectCommandBuffers,
          "default mesh PSO must report supportIndirectCommandBuffers==NO");
    if (@available(macOS 14.0, *)) {
        MTLMeshRenderPipelineDescriptor *mdIcb = [md1 copy];
        mdIcb.supportIndirectCommandBuffers = YES;
        id<MTLRenderPipelineState> meshIcbPso =
            [dev newRenderPipelineStateWithMeshDescriptor:mdIcb
                                                  options:MTLPipelineOptionNone
                                               reflection:nil
                                                    error:&err];
        CHECK(meshIcbPso != nil && meshIcbPso.supportIndirectCommandBuffers,
              "mesh PSO with supportIndirectCommandBuffers=YES must report YES");
    }
    CHECK(meshOnlyPso != nil, "M9D mesh-only PSO failed: %s", err ? err.localizedDescription.UTF8String : "nil");
    CHECK(meshOnlyPso.maxTotalThreadsPerMeshThreadgroup == 256u &&
          meshOnlyPso.meshThreadExecutionWidth == 32u &&
          meshOnlyPso.maxTotalThreadgroupsPerMeshGrid == 65535u,
          "M9D mesh PSO limits mismatch (%lu/%lu/%lu)",
          (unsigned long)meshOnlyPso.maxTotalThreadsPerMeshThreadgroup,
          (unsigned long)meshOnlyPso.meshThreadExecutionWidth,
          (unsigned long)meshOnlyPso.maxTotalThreadgroupsPerMeshGrid);

    /* Pipeline 2: Object + Mesh */
    MTLMeshRenderPipelineDescriptor *md2 = [[MTLMeshRenderPipelineDescriptor alloc] init];
    md2.objectFunction = fnCullObj;
    md2.meshFunction = fnObjMesh;
    md2.fragmentFunction = fnMeshFS;
    md2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> objMeshPso =
        [dev newRenderPipelineStateWithMeshDescriptor:md2
                                              options:MTLPipelineOptionNone
                                           reflection:nil
                                                error:&err];
    CHECK(objMeshPso != nil, "M9D object+mesh PSO failed: %s", err ? err.localizedDescription.UTF8String : "nil");

    const uint32_t W = 64u, H = 64u;
    MTLTextureDescriptor *rtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                   width:W height:H mipmapped:NO];
    rtd.usage = MTLTextureUsageRenderTarget;
    rtd.storageMode = MTLStorageModeShared;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:rtd];
    CHECK(rt != nil, "M9D RT alloc failed");
    std::vector<uint8_t> px(W * H * 4u, 0u);

    /* 1. Mesh-only drawMeshThreadgroups + per-primitive PRIM_ATTR=1 (2 tris: lower-right Red, upper-left Green) */
    {
        struct { uint32_t emitPrim; float scale; } args = { 2u, 0.85f };
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:meshOnlyPso];
        [re setMeshBytes:&args length:sizeof(args) atIndex:0];
        /* Non-multiple-of-32 mesh TG (8x1x1) tests MESHLET_THREADGROUP_SIZE & variant compilation! */
        [re drawMeshThreadgroups:MTLSizeMake(2, 1, 1)
     threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1)
       threadsPerMeshThreadgroup:MTLSizeMake(8, 1, 1)];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "M9D mesh-only CB failed: %s",
              cb.error ? cb.error.localizedDescription.UTF8String : "none");
        [rt getBytes:px.data() bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        /* Note: y=0 is top (NDC +y), y=H-1 is bottom (NDC -y).
         * Tri 0 = (-s,-s),(s,-s),(s,s) -> bottom-right (x=48, y=48): Red + B=ntg.x*0.25 = 0.5 -> ~128!
         * Tri 1 = (-s,-s),(s,s),(-s,s) -> top-left    (x=16, y=16): Green + B>=64! */
        const uint8_t *pBR = &px[(48u * W + 48u) * 4u];
        const uint8_t *pTL = &px[(16u * W + 16u) * 4u];
        printf("  Mesh-only (PRIM_ATTR + 8-thr TG): BR=(%u,%u,%u) TL=(%u,%u,%u)\n",
               pBR[0],pBR[1],pBR[2], pTL[0],pTL[1],pTL[2]);
        CHECK(pBR[0] == 255u && pBR[1] == 0u && abs(int(pBR[2]) - 128) <= 3,
              "M9D mesh-only BR expected (255,0,~128) got (%u,%u,%u)", pBR[0],pBR[1],pBR[2]);
        CHECK(pTL[0] == 0u && pTL[1] == 255u && pTL[2] >= 60u,
              "M9D mesh-only TL expected (0,255,>=60) got (%u,%u,%u)", pTL[0],pTL[1],pTL[2]);
    }

    /* 2. Object + Mesh (3 object TGs: left Red w/ objPos=0, center CULLED, right Green w/ objPos=2) + 64-thr multi-wave mesh TG */
    {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 1.0, 1.0); /* blue sentinel */
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:objMeshPso];
        [re drawMeshThreadgroups:MTLSizeMake(3, 1, 1)
     threadsPerObjectThreadgroup:MTLSizeMake(32, 1, 1)
       threadsPerMeshThreadgroup:MTLSizeMake(64, 1, 1)];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "M9D obj+mesh CB failed: %s",
              cb.error ? cb.error.localizedDescription.UTF8String : "none");
        [rt getBytes:px.data() bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        /* Left quad centered at x=-0.6 -> px x=13, y=32 -> R=255, G=0, B=0.25 (~64)
         * Center culled at x=0.0 -> px x=32, y=32 -> Blue sentinel (0,0,255)
         * Right quad centered at x=+0.6 -> px x=51, y=32 -> R=0, G=255, B=0.75 (~191) */
        const uint8_t *pL = &px[(32u * W + 13u) * 4u];
        const uint8_t *pC = &px[(32u * W + 32u) * 4u];
        const uint8_t *pR = &px[(32u * W + 51u) * 4u];
        printf("  Object+Mesh (payload+cull+64-thr): L=(%u,%u,%u) C=(%u,%u,%u) R=(%u,%u,%u)\n",
               pL[0],pL[1],pL[2], pC[0],pC[1],pC[2], pR[0],pR[1],pR[2]);
        CHECK(pL[0] == 255u && pL[1] == 0u && abs(int(pL[2]) - 64) <= 3,
              "M9D obj+mesh left mismatch");
        CHECK(pC[0] == 0u && pC[1] == 0u && pC[2] == 255u,
              "M9D obj+mesh center was NOT culled");
        CHECK(pR[0] == 0u && pR[1] == 255u && abs(int(pR[2]) - 191) <= 3,
              "M9D obj+mesh right mismatch");
    }

    /* 3. Mesh-level culling (set_primitive_count(0)) + drawMeshThreads rounding down to 0 */
    {
        struct { uint32_t emitPrim; float scale; } argsZero = { 0u, 0.9f };
        struct { uint32_t emitPrim; float scale; } argsTwo  = { 2u, 0.9f };
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 1.0, 1.0);
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:meshOnlyPso];
        [re setMeshBytes:&argsZero length:sizeof(argsZero) atIndex:0];
        [re drawMeshThreadgroups:MTLSizeMake(1, 1, 1)
     threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1)
       threadsPerMeshThreadgroup:MTLSizeMake(64, 1, 1)];
        /* drawMeshThreads with 15 < 32 rounds down to 0 threadgroups! */
        [re setMeshBytes:&argsTwo length:sizeof(argsTwo) atIndex:0];
        [re drawMeshThreads:MTLSizeMake(15, 1, 1)
threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1)
  threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "M9D cull CB failed");
        [rt getBytes:px.data() bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        int nonBlue = 0;
        for (uint32_t i = 0u; i < W * H; ++i) {
            if (px[i * 4u + 0] != 0u || px[i * 4u + 1] != 0u || px[i * 4u + 2] != 255u) nonBlue++;
        }
        printf("  Mesh cull (prim=0 + drawMeshThreads<TG): nonBluePx=%d\n", nonBlue);
        CHECK(nonBlue == 0, "M9D culled mesh emitted %d pixels", nonBlue);
    }

    /* 4. GPU-Driven Indirect Mesh Draw (Private indirect buffer written by Compute in SAME CB) */
    {
        id<MTLBuffer> privInd = [dev newBufferWithLength:64 options:MTLResourceStorageModePrivate];
        struct { uint32_t emitPrim; float scale; } args = { 2u, 0.85f };
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:psoIndCS];
        [ce setBuffer:privInd offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:meshOnlyPso];
        [re setMeshBytes:&args length:sizeof(args) atIndex:0];
        [re drawMeshThreadgroupsWithIndirectBuffer:privInd
                              indirectBufferOffset:0
                       threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1)
                         threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "M9D indirect mesh CB failed: %s",
              cb.error ? cb.error.localizedDescription.UTF8String : "none");
        [rt getBytes:px.data() bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        const uint8_t *pBR = &px[(48u * W + 48u) * 4u];
        const uint8_t *pTL = &px[(16u * W + 16u) * 4u];
        printf("  GPU-Driven Indirect Mesh (Private ind): BR=(%u,%u,%u) TL=(%u,%u,%u)\n",
               pBR[0],pBR[1],pBR[2], pTL[0],pTL[1],pTL[2]);
        CHECK(pBR[0] == 255u && pBR[1] == 0u && abs(int(pBR[2]) - 128) <= 3,
              "M9D indirect mesh BR expected (255,0,~128) got (%u,%u,%u)", pBR[0],pBR[1],pBR[2]);
        CHECK(pTL[0] == 0u && pTL[1] == 255u && pTL[2] >= 60u,
              "M9D indirect mesh TL expected (0,255,>=60) got (%u,%u,%u)", pTL[0],pTL[1],pTL[2]);
    }

    printf("[PASS] M9D Mesh & Object Shaders verified!\n");
    return true;
}

/* ==========================================================================
 * M9E: Hardware Ray Tracing (RDNA3 GFX11 image_bvh64_intersect_ray + GPU BVH4)
 * ========================================================================== */
static bool test_m9e_raytracing(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n=== [M9E] Hardware Ray Tracing (RDNA3 BVH4 + Compute & Fragment RT) ===\n");

    CHECK(dev.supportsRaytracing == YES, "dev.supportsRaytracing must be YES");
    CHECK(dev.supportsRaytracingFromRender == YES, "dev.supportsRaytracingFromRender must be YES");

    NSString *src = @R"(
#include <metal_stdlib>
using namespace metal;
using namespace metal::raytracing;

struct RayQuery {
    float4 originAndTmin;
    float4 dirAndTmax;
    uint   mask;
    uint   cullMode;   /* 0=none, 1=front, 2=back */
    uint   acceptAny;
    uint   pad;
};

struct RayHit {
    uint   type;
    float  dist;
    uint   primId;
    uint   geomId;
    uint   instId;
    uint   userInstId;
    float2 bary;
    uint   frontFacing;
    uint   pad0;
    float4 o2wCol3;
    float4 w2oCol3;
};

kernel void rt_prim_trace(primitive_acceleration_structure blas [[buffer(0)]],
                          device const RayQuery *queries [[buffer(1)]],
                          device RayHit *hits [[buffer(2)]],
                          uint tid [[thread_position_in_grid]]) {
    RayQuery q = queries[tid];
    ray r(q.originAndTmin.xyz, q.dirAndTmax.xyz, q.originAndTmin.w, q.dirAndTmax.w);
    intersector<triangle_data> inter;
    if (q.cullMode == 1u) inter.set_triangle_cull_mode(triangle_cull_mode::front);
    else if (q.cullMode == 2u) inter.set_triangle_cull_mode(triangle_cull_mode::back);
    if (q.acceptAny != 0u) inter.accept_any_intersection(true);
    auto res = inter.intersect(r, blas);
    RayHit h;
    h.type = uint(res.type);
    h.dist = res.distance;
    h.primId = res.primitive_id;
    h.geomId = res.geometry_id;
    h.instId = 0u;
    h.userInstId = 0u;
    h.bary = res.triangle_barycentric_coord;
    h.frontFacing = res.triangle_front_facing ? 1u : 0u;
    h.pad0 = 0u;
    h.o2wCol3 = float4(0.0f);
    h.w2oCol3 = float4(0.0f);
    hits[tid] = h;
}

kernel void rt_tlas_trace(instance_acceleration_structure tlas [[buffer(0)]],
                          device const RayQuery *queries [[buffer(1)]],
                          device RayHit *hits [[buffer(2)]],
                          uint tid [[thread_position_in_grid]]) {
    RayQuery q = queries[tid];
    ray r(q.originAndTmin.xyz, q.dirAndTmax.xyz, q.originAndTmin.w, q.dirAndTmax.w);
    intersector<triangle_data, instancing, world_space_data> inter;
    auto res = inter.intersect(r, tlas, q.mask);
    RayHit h;
    h.type = uint(res.type);
    h.dist = res.distance;
    h.primId = res.primitive_id;
    h.geomId = res.geometry_id;
    h.instId = res.instance_id;
    h.userInstId = res.user_instance_id;
    h.bary = res.triangle_barycentric_coord;
    h.frontFacing = res.triangle_front_facing ? 1u : 0u;
    h.pad0 = 0u;
    h.o2wCol3 = float4(res.object_to_world_transform[3], 1.0f);
    h.w2oCol3 = float4(res.world_to_object_transform[3], 1.0f);
    hits[tid] = h;
}

struct FsOut {
    float4 pos [[position]];
    float2 uv;
};

vertex FsOut rt_fs_vs(uint vid [[vertex_id]]) {
    float2 p[3] = { float2(-1.0f, -1.0f), float2(3.0f, -1.0f), float2(-1.0f, 3.0f) };
    FsOut o;
    o.pos = float4(p[vid], 0.0f, 1.0f);
    o.uv = p[vid] * 0.5f + 0.5f;
    return o;
}

fragment float4 rt_fs_trace(FsOut in [[stage_in]],
                            instance_acceleration_structure tlas [[buffer(0)]],
                            intersection_function_table<triangle_data, instancing> ift [[buffer(1)]]) {
    intersector<triangle_data, instancing> inter;
    if (in.uv.y > 0.75f) {
        ray r(float3(9.0f, 9.0f, 2.0f), float3(0.0f, 0.0f, -1.0f), 0.01f, 50.0f);
        auto res = inter.intersect(r, tlas, 0xFFu, ift);
        return (res.type == intersection_type::none) ? float4(0.0f, 0.0f, 1.0f, 1.0f)
                                                     : float4(1.0f, 1.0f, 0.0f, 1.0f);
    } else if (in.uv.x < 0.5f) {
        ray r(float3(0.0f, 0.0f, 2.0f), float3(0.0f, 0.0f, -1.0f), 0.01f, 50.0f);
        auto res = inter.intersect(r, tlas, 0x01u, ift);
        return (res.type == intersection_type::triangle && res.user_instance_id == 101u)
                   ? float4(1.0f, 0.0f, 0.0f, 1.0f)
                   : float4(0.0f, 0.0f, 0.0f, 1.0f);
    } else {
        ray r(float3(4.0f, 0.0f, 2.0f), float3(0.0f, 0.0f, -1.0f), 0.01f, 50.0f);
        auto res = inter.intersect(r, tlas, 0x04u, ift);
        return (res.type == intersection_type::triangle && res.user_instance_id == 303u)
                   ? float4(0.0f, 1.0f, 0.0f, 1.0f)
                   : float4(0.0f, 0.0f, 0.0f, 1.0f);
    }
}
)";

    NSError *err = nil;
    MTLCompileOptions *copts = [[MTLCompileOptions alloc] init];
    copts.languageVersion = MTLLanguageVersion3_1;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:copts error:&err];
    CHECK(lib != nil, "M9E shader library compile failed: %s", err ? err.localizedDescription.UTF8String : "nil");
    id<MTLFunction> fnPrim = [lib newFunctionWithName:@"rt_prim_trace"];
    id<MTLFunction> fnTlas = [lib newFunctionWithName:@"rt_tlas_trace"];
    id<MTLFunction> fnVs   = [lib newFunctionWithName:@"rt_fs_vs"];
    id<MTLFunction> fnFs   = [lib newFunctionWithName:@"rt_fs_trace"];
    CHECK(fnPrim && fnTlas && fnVs && fnFs, "M9E functions missing");

    id<MTLComputePipelineState> psoPrim = [dev newComputePipelineStateWithFunction:fnPrim error:&err];
    CHECK(psoPrim != nil, "M9E rt_prim_trace PSO failed: %s", err ? err.localizedDescription.UTF8String : "nil");
    id<MTLComputePipelineState> psoTlas = [dev newComputePipelineStateWithFunction:fnTlas error:&err];
    CHECK(psoTlas != nil, "M9E rt_tlas_trace PSO failed: %s", err ? err.localizedDescription.UTF8String : "nil");

    MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
    rpd.vertexFunction = fnVs;
    rpd.fragmentFunction = fnFs;
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> psoFs = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    CHECK(psoFs != nil, "M9E rt_fs_trace render PSO failed: %s", err ? err.localizedDescription.UTF8String : "nil");

    struct RayQuery {
        float ox, oy, oz, tmin;
        float dx, dy, dz, tmax;
        uint32_t mask, cullMode, acceptAny, pad;
    };
    struct RayHit {
        uint32_t type;
        float dist;
        uint32_t primId, geomId, instId, userInstId;
        float baryU, baryV;
        uint32_t frontFacing, pad0, pad1, pad2;
        float o2w3[4];
        float w2o3[4];
    };
    static_assert(sizeof(RayHit) == 80u, "RayHit must match MSL 80B layout");

    /* --- Test 1: Multi-Geometry BLAS (Non-Indexed CW + UInt16 Indexed CCW) --- */
    {
        /* Geo 0: CW from (0,0,+2) looking -Z: (0,1,0) -> (1,-1,0) -> (-1,-1,0) */
        const float vtx0[9] = { 0.0f, 1.0f, 0.0f,  1.0f, -1.0f, 0.0f,  -1.0f, -1.0f, 0.0f };
        /* Geo 1: CCW from (0,0,+2) looking -Z at z=-2: (0,1,-2) -> (-1,-1,-2) -> (1,-1,-2) */
        const float vtx1[9] = { 0.0f, 1.0f, -2.0f, -1.0f, -1.0f, -2.0f, 1.0f, -1.0f, -2.0f };
        const uint16_t idx1[3] = { 0, 1, 2 };

        id<MTLBuffer> vb0 = [dev newBufferWithBytes:vtx0 length:sizeof(vtx0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vb1 = [dev newBufferWithBytes:vtx1 length:sizeof(vtx1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib1 = [dev newBufferWithBytes:idx1 length:sizeof(idx1) options:MTLResourceStorageModeShared];

        MTLAccelerationStructureTriangleGeometryDescriptor *g0 = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
        g0.vertexBuffer = vb0;
        g0.vertexStride = 12;
        g0.triangleCount = 1;
        g0.opaque = YES;

        MTLAccelerationStructureTriangleGeometryDescriptor *g1 = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
        g1.vertexBuffer = vb1;
        g1.vertexStride = 12;
        g1.indexBuffer = ib1;
        g1.indexType = MTLIndexTypeUInt16;
        g1.triangleCount = 1;
        g1.opaque = YES;

        MTLPrimitiveAccelerationStructureDescriptor *pdesc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
        pdesc.geometryDescriptors = @[g0, g1];
        MTLAccelerationStructureSizes sz = [dev accelerationStructureSizesWithDescriptor:pdesc];
        CHECK(sz.accelerationStructureSize >= 256u && sz.buildScratchBufferSize >= 256u,
              "M9E BLAS sizes invalid (%lu/%lu)",
              (unsigned long)sz.accelerationStructureSize, (unsigned long)sz.buildScratchBufferSize);

        id<MTLAccelerationStructure> blas = [dev newAccelerationStructureWithSize:sz.accelerationStructureSize];
        id<MTLBuffer> scratch = [dev newBufferWithLength:sz.buildScratchBufferSize options:MTLResourceStorageModePrivate];
        CHECK(blas && scratch, "M9E BLAS/scratch alloc failed");

        RayQuery qs[4] = {
            { 0.0f, 0.0f, 2.0f, 0.01f,  0.0f, 0.0f, -1.0f, 100.0f,  0xFFu, 0u, 0u, 0u }, /* hit Geo 0 (CW front) */
            { 0.0f, 0.0f, 2.0f, 0.01f,  0.0f, 0.0f, -1.0f, 100.0f,  0xFFu, 1u, 0u, 0u }, /* cull front -> hit Geo 1 (CCW back) */
            { 0.0f, 0.0f, 2.0f, 0.01f,  0.0f, 0.0f, -1.0f, 100.0f,  0xFFu, 0u, 1u, 0u }, /* accept_any */
            { 5.0f, 5.0f, 2.0f, 0.01f,  0.0f, 0.0f, -1.0f, 100.0f,  0xFFu, 0u, 0u, 0u }, /* miss */
        };
        id<MTLBuffer> qBuf = [dev newBufferWithBytes:qs length:sizeof(qs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> hBuf = [dev newBufferWithLength:sizeof(RayHit) * 4 options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLAccelerationStructureCommandEncoder> ase = [cb accelerationStructureCommandEncoder];
        [ase buildAccelerationStructure:blas descriptor:pdesc scratchBuffer:scratch scratchBufferOffset:0];
        [ase endEncoding];

        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:psoPrim];
        [ce setAccelerationStructure:blas atBufferIndex:0];
        [ce setBuffer:qBuf offset:0 atIndex:1];
        [ce setBuffer:hBuf offset:0 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "M9E Test 1 CB failed: %s",
              cb.error ? cb.error.localizedDescription.UTF8String : "none");

        const RayHit *h = static_cast<const RayHit *>(hBuf.contents);
        printf("  Test 1 (BLAS+Cull+Bary): r0=(ty=%u d=%.3f g=%u p=%u f=%u bary=%.3f,%.3f) r1=(ty=%u d=%.3f g=%u f=%u bary=%.3f,%.3f) r2=(ty=%u) r3=(ty=%u)\n",
               h[0].type, h[0].dist, h[0].geomId, h[0].primId, h[0].frontFacing, h[0].baryU, h[0].baryV,
               h[1].type, h[1].dist, h[1].geomId, h[1].frontFacing, h[1].baryU, h[1].baryV, h[2].type, h[3].type);
        CHECK(h[0].type == 1u && fabsf(h[0].dist - 2.0f) < 1e-3f && h[0].geomId == 0u && h[0].primId == 0u &&
              h[0].frontFacing == 1u && fabsf(h[0].baryU - 0.25f) < 1e-3f && fabsf(h[0].baryV - 0.25f) < 1e-3f,
              "M9E Test 1 Ray 0 mismatch (bary=%.4f,%.4f)", h[0].baryU, h[0].baryV);
        CHECK(h[1].type == 1u && fabsf(h[1].dist - 4.0f) < 1e-3f && h[1].geomId == 1u && h[1].frontFacing == 0u &&
              fabsf(h[1].baryU - 0.25f) < 1e-3f && fabsf(h[1].baryV - 0.25f) < 1e-3f,
              "M9E Test 1 Ray 1 (cull front -> Geo 1) mismatch (bary=%.4f,%.4f)", h[1].baryU, h[1].baryV);
        CHECK(h[2].type == 1u, "M9E Test 1 Ray 2 (accept_any) mismatch");
        CHECK(h[3].type == 0u, "M9E Test 1 Ray 3 (miss) mismatch");

        /* --- Test 3: Refit + Compact on the same BLAS --- */
        float *vp = static_cast<float *>(vb0.contents);
        vp[2] = -1.5f; vp[5] = -1.5f; vp[8] = -1.5f; /* Move Geo 0 from z=0 to z=-1.5 -> dist=3.5 */
        id<MTLBuffer> compSzBuf = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb2 = [q commandBuffer];
        id<MTLAccelerationStructureCommandEncoder> ase2 = [cb2 accelerationStructureCommandEncoder];
        [ase2 refitAccelerationStructure:blas descriptor:pdesc destination:nil scratchBuffer:scratch scratchBufferOffset:0];
        [ase2 writeCompactedAccelerationStructureSize:blas toBuffer:compSzBuf offset:0 sizeDataType:MTLDataTypeUInt];
        [ase2 writeCompactedAccelerationStructureSize:blas toBuffer:compSzBuf offset:8 sizeDataType:MTLDataTypeULong];
        [ase2 endEncoding];
        [cb2 commit];
        [cb2 waitUntilCompleted];
        CHECK(cb2.status == MTLCommandBufferStatusCompleted, "M9E Test 3 refit CB failed");
        const uint32_t csz32 = *static_cast<const uint32_t *>(compSzBuf.contents);
        const uint64_t csz64 = *reinterpret_cast<const uint64_t *>(static_cast<const uint8_t *>(compSzBuf.contents) + 8);
        CHECK(csz32 >= 256u && static_cast<uint64_t>(csz32) == csz64 && csz64 <= sz.accelerationStructureSize,
              "M9E Test 3 compacted size mismatch (%u vs %llu)", csz32, (unsigned long long)csz64);

        id<MTLAccelerationStructure> compactBlas = [dev newAccelerationStructureWithSize:csz32];
        CHECK(compactBlas != nil, "M9E compactBlas alloc failed");
        id<MTLCommandBuffer> cb3 = [q commandBuffer];
        id<MTLAccelerationStructureCommandEncoder> ase3 = [cb3 accelerationStructureCommandEncoder];
        [ase3 copyAndCompactAccelerationStructure:blas toAccelerationStructure:compactBlas];
        [ase3 endEncoding];
        id<MTLComputeCommandEncoder> ce3 = [cb3 computeCommandEncoder];
        [ce3 setComputePipelineState:psoPrim];
        [ce3 setAccelerationStructure:compactBlas atBufferIndex:0];
        [ce3 setBuffer:qBuf offset:0 atIndex:1];
        [ce3 setBuffer:hBuf offset:0 atIndex:2];
        [ce3 dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce3 endEncoding];
        [cb3 commit];
        [cb3 waitUntilCompleted];
        CHECK(cb3.status == MTLCommandBufferStatusCompleted, "M9E Test 3 compact trace CB failed");
        printf("  Test 3 (Refit+Compact): compSz=%u B, refit+compact dist=%.3f (expected 3.500)\n", csz32, h[0].dist);
        CHECK(h[0].type == 1u && fabsf(h[0].dist - 3.5f) < 1e-3f,
              "M9E Test 3 refit+compact dist mismatch (got %.3f)", h[0].dist);
    }

    /* --- Test 2 & Test 4: Same-CB BLAS+TLAS Instancing + Transforms + Masks + Fragment RT + IFT --- */
    {
        const float vtx[9] = { 0.0f, 1.0f, 0.0f,  1.0f, -1.0f, 0.0f,  -1.0f, -1.0f, 0.0f };
        id<MTLBuffer> vb = [dev newBufferWithBytes:vtx length:sizeof(vtx) options:MTLResourceStorageModeShared];
        MTLAccelerationStructureTriangleGeometryDescriptor *gd = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
        gd.vertexBuffer = vb;
        gd.vertexStride = 12;
        gd.triangleCount = 1;
        gd.opaque = YES;
        MTLPrimitiveAccelerationStructureDescriptor *pdesc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
        pdesc.geometryDescriptors = @[gd];
        MTLAccelerationStructureSizes bsz = [dev accelerationStructureSizesWithDescriptor:pdesc];
        id<MTLAccelerationStructure> blas = [dev newAccelerationStructureWithSize:bsz.accelerationStructureSize];
        id<MTLBuffer> bScr = [dev newBufferWithLength:bsz.buildScratchBufferSize options:MTLResourceStorageModePrivate];

        MTLAccelerationStructureUserIDInstanceDescriptor insts[3]{};
        auto set_translate = [](MTLPackedFloat4x3 &m, float tx, float ty, float tz) {
            m.columns[0] = MTLPackedFloat3Make(1.0f, 0.0f, 0.0f);
            m.columns[1] = MTLPackedFloat3Make(0.0f, 1.0f, 0.0f);
            m.columns[2] = MTLPackedFloat3Make(0.0f, 0.0f, 1.0f);
            m.columns[3] = MTLPackedFloat3Make(tx, ty, tz);
        };
        set_translate(insts[0].transformationMatrix, 0.0f, 0.0f, -1.0f);
        insts[0].mask = 0x01u; insts[0].accelerationStructureIndex = 0u; insts[0].userID = 101u;
        set_translate(insts[1].transformationMatrix, 0.0f, 0.0f, -3.0f);
        insts[1].mask = 0x02u; insts[1].accelerationStructureIndex = 0u; insts[1].userID = 202u;
        set_translate(insts[2].transformationMatrix, 4.0f, 0.0f,  0.0f);
        insts[2].mask = 0x04u; insts[2].accelerationStructureIndex = 0u; insts[2].userID = 303u;

        id<MTLBuffer> instBuf = [dev newBufferWithBytes:insts length:sizeof(insts) options:MTLResourceStorageModeShared];
        MTLInstanceAccelerationStructureDescriptor *tdesc = [MTLInstanceAccelerationStructureDescriptor descriptor];
        tdesc.instanceCount = 3;
        tdesc.instanceDescriptorBuffer = instBuf;
        tdesc.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeUserID;
        tdesc.instancedAccelerationStructures = @[blas];
        MTLAccelerationStructureSizes tsz = [dev accelerationStructureSizesWithDescriptor:tdesc];
        id<MTLAccelerationStructure> tlas = [dev newAccelerationStructureWithSize:tsz.accelerationStructureSize];
        id<MTLBuffer> tScr = [dev newBufferWithLength:tsz.buildScratchBufferSize options:MTLResourceStorageModePrivate];

        RayQuery qs[4] = {
            { 0.0f, 0.0f, 2.0f, 0.01f,  0.0f, 0.0f, -1.0f, 100.0f,  0xFFu, 0u, 0u, 0u }, /* hit inst 0 (d=3, uid=101) */
            { 0.0f, 0.0f, 2.0f, 0.01f,  0.0f, 0.0f, -1.0f, 100.0f,  0x02u, 0u, 0u, 0u }, /* hit inst 1 (d=5, uid=202) */
            { 4.0f, 0.0f, 2.0f, 0.01f,  0.0f, 0.0f, -1.0f, 100.0f,  0x04u, 0u, 0u, 0u }, /* hit inst 2 (d=2, uid=303) */
            { 0.0f, 0.0f, 2.0f, 0.01f,  0.0f, 0.0f, -1.0f, 100.0f,  0x08u, 0u, 0u, 0u }, /* mask miss */
        };
        id<MTLBuffer> qBuf = [dev newBufferWithBytes:qs length:sizeof(qs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> hBuf = [dev newBufferWithLength:sizeof(RayHit) * 4 options:MTLResourceStorageModeShared];

        MTLIntersectionFunctionTableDescriptor *iftd = [[MTLIntersectionFunctionTableDescriptor alloc] init];
        iftd.functionCount = 4;
        id<MTLIntersectionFunctionTable> ift =
            [psoFs newIntersectionFunctionTableWithDescriptor:iftd stage:MTLRenderStageFragment];
        CHECK(ift != nil, "M9E Fragment IFT alloc failed");
        [ift setOpaqueTriangleIntersectionFunctionWithSignature:MTLIntersectionFunctionSignatureTriangleData
                                                      withRange:NSMakeRange(0, 4)];

        const NSUInteger W = 64, H = 64;
        MTLTextureDescriptor *rtDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                          width:W height:H mipmapped:NO];
        rtDesc.usage = MTLTextureUsageRenderTarget;
        rtDesc.storageMode = MTLStorageModeShared;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:rtDesc];

        /* Build BLAS + Build TLAS + Compute RT + Fragment RT ALL in ONE command buffer! */
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLAccelerationStructureCommandEncoder> ase = [cb accelerationStructureCommandEncoder];
        [ase buildAccelerationStructure:blas descriptor:pdesc scratchBuffer:bScr scratchBufferOffset:0];
        [ase buildAccelerationStructure:tlas descriptor:tdesc scratchBuffer:tScr scratchBufferOffset:0];
        [ase endEncoding];

        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:psoTlas];
        [ce setAccelerationStructure:tlas atBufferIndex:0];
        [ce setBuffer:qBuf offset:0 atIndex:1];
        [ce setBuffer:hBuf offset:0 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rpass = [MTLRenderPassDescriptor renderPassDescriptor];
        rpass.colorAttachments[0].texture = rt;
        rpass.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpass.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpass];
        [re setRenderPipelineState:psoFs];
        [re setFragmentAccelerationStructure:tlas atBufferIndex:0];
        [re setFragmentIntersectionFunctionTable:ift atBufferIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];

        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "M9E Test 2/4 CB failed: %s",
              cb.error ? cb.error.localizedDescription.UTF8String : "none");

        const RayHit *h = static_cast<const RayHit *>(hBuf.contents);
        printf("  Test 2 (TLAS+Inst+Xform+Mask): r0=(d=%.2f id=%u uid=%u o2wZ=%.1f w2oZ=%.1f) r1=(d=%.2f uid=%u) r2=(d=%.2f uid=%u o2wX=%.1f) r3=(ty=%u)\n",
               h[0].dist, h[0].instId, h[0].userInstId, h[0].o2w3[2], h[0].w2o3[2],
               h[1].dist, h[1].userInstId, h[2].dist, h[2].userInstId, h[2].o2w3[0], h[3].type);
        CHECK(h[0].type == 1u && fabsf(h[0].dist - 3.0f) < 1e-3f && h[0].instId == 0u && h[0].userInstId == 101u &&
              fabsf(h[0].o2w3[2] - (-1.0f)) < 1e-3f && fabsf(h[0].w2o3[2] - 1.0f) < 1e-3f,
              "M9E Test 2 Ray 0 mismatch");
        CHECK(h[1].type == 1u && fabsf(h[1].dist - 5.0f) < 1e-3f && h[1].instId == 1u && h[1].userInstId == 202u,
              "M9E Test 2 Ray 1 (mask 0x02) mismatch");
        CHECK(h[2].type == 1u && fabsf(h[2].dist - 2.0f) < 1e-3f && h[2].instId == 2u && h[2].userInstId == 303u &&
              fabsf(h[2].o2w3[0] - 4.0f) < 1e-3f,
              "M9E Test 2 Ray 2 (mask 0x04) mismatch");
        CHECK(h[3].type == 0u, "M9E Test 2 Ray 3 (mask 0x08 miss) mismatch");

        std::vector<uint8_t> px(W * H * 4u, 0);
        [rt getBytes:px.data() bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        const uint8_t *pL   = &px[(48u * W + 16u) * 4u]; /* uv=(0.25, 0.25) -> inst0 -> Red */
        const uint8_t *pR   = &px[(48u * W + 48u) * 4u]; /* uv=(0.75, 0.25) -> inst2 -> Green */
        const uint8_t *pTop = &px[( 8u * W + 32u) * 4u]; /* uv=(0.50, 0.875) -> miss -> Blue */
        printf("  Test 4 (Fragment RT+IFT): L=(%u,%u,%u) R=(%u,%u,%u) Top=(%u,%u,%u)\n",
               pL[0],pL[1],pL[2], pR[0],pR[1],pR[2], pTop[0],pTop[1],pTop[2]);
        CHECK(pL[0] == 255u && pL[1] == 0u && pL[2] == 0u, "M9E Test 4 Fragment RT Left expected Red");
        CHECK(pR[0] == 0u && pR[1] == 255u && pR[2] == 0u, "M9E Test 4 Fragment RT Right expected Green");
        CHECK(pTop[0] == 0u && pTop[1] == 0u && pTop[2] == 255u, "M9E Test 4 Fragment RT Top expected Blue");
    }

    /* --- Test 5: 512-Triangle Multi-Level BVH4 Stress (Morton + Bitonic Sort, 4096 Rays) --- */
    {
        const uint32_t GX = 16u, GY = 16u;
        const uint32_t nTris = GX * GY * 2u; /* 512 triangles */
        std::vector<float> verts;
        verts.reserve(nTris * 9u);
        for (uint32_t gy = 0u; gy < GY; ++gy) {
            for (uint32_t gx = 0u; gx < GX; ++gx) {
                float x0 = -8.0f + float(gx), x1 = x0 + 1.0f;
                float y0 = -8.0f + float(gy), y1 = y0 + 1.0f;
                /* Tri A (lower-right): (x0,y0), (x1,y1), (x1,y0) */
                verts.insert(verts.end(), { x0, y0, 0.0f,  x1, y1, 0.0f,  x1, y0, 0.0f });
                /* Tri B (upper-left):  (x0,y0), (x0,y1), (x1,y1) */
                verts.insert(verts.end(), { x0, y0, 0.0f,  x0, y1, 0.0f,  x1, y1, 0.0f });
            }
        }
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts.data() length:verts.size() * sizeof(float)
                                           options:MTLResourceStorageModeShared];
        MTLAccelerationStructureTriangleGeometryDescriptor *gd = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
        gd.vertexBuffer = vb;
        gd.vertexStride = 12;
        gd.triangleCount = nTris;
        gd.opaque = YES;
        MTLPrimitiveAccelerationStructureDescriptor *pdesc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
        pdesc.geometryDescriptors = @[gd];
        MTLAccelerationStructureSizes bsz = [dev accelerationStructureSizesWithDescriptor:pdesc];
        id<MTLAccelerationStructure> blas = [dev newAccelerationStructureWithSize:bsz.accelerationStructureSize];
        id<MTLBuffer> scr = [dev newBufferWithLength:bsz.buildScratchBufferSize options:MTLResourceStorageModePrivate];

        const uint32_t RW = 64u, RH = 64u, nRays = RW * RH;
        std::vector<RayQuery> qs(nRays);
        for (uint32_t ry = 0u; ry < RH; ++ry) {
            for (uint32_t rx = 0u; rx < RW; ++rx) {
                uint32_t idx = ry * RW + rx;
                float fx = -8.0f + (float(rx) + 0.5f) * (16.0f / float(RW));
                float fy = -8.0f + (float(ry) + 0.5f) * (16.0f / float(RH));
                /* Slightly offset from quad diagonal so every ray unambiguously picks Tri A or B */
                if (fabsf((fx - floorf(fx)) - (fy - floorf(fy))) < 0.01f) fx += 0.02f;
                qs[idx] = { fx, fy, 2.0f, 0.01f,  0.0f, 0.0f, -1.0f, 100.0f,  0xFFu, 0u, 0u, 0u };
            }
        }
        id<MTLBuffer> qBuf = [dev newBufferWithBytes:qs.data() length:qs.size() * sizeof(RayQuery)
                                             options:MTLResourceStorageModeShared];
        id<MTLBuffer> hBuf = [dev newBufferWithLength:nRays * sizeof(RayHit) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLAccelerationStructureCommandEncoder> ase = [cb accelerationStructureCommandEncoder];
        [ase buildAccelerationStructure:blas descriptor:pdesc scratchBuffer:scr scratchBufferOffset:0];
        [ase endEncoding];

        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:psoPrim];
        [ce setAccelerationStructure:blas atBufferIndex:0];
        [ce setBuffer:qBuf offset:0 atIndex:1];
        [ce setBuffer:hBuf offset:0 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(nRays, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "M9E Test 5 (512-tri BVH4) CB failed: %s",
              cb.error ? cb.error.localizedDescription.UTF8String : "none");

        const RayHit *h = static_cast<const RayHit *>(hBuf.contents);
        uint32_t exactHits = 0u;
        for (uint32_t i = 0u; i < nRays; ++i) {
            int gx = int(floorf(qs[i].ox + 8.0f));
            int gy = int(floorf(qs[i].oy + 8.0f));
            float lx = (qs[i].ox + 8.0f) - float(gx);
            float ly = (qs[i].oy + 8.0f) - float(gy);
            uint32_t expPrim = static_cast<uint32_t>((gy * 16 + gx) * 2 + (lx > ly ? 0 : 1));
            if (h[i].type == 1u && fabsf(h[i].dist - 2.0f) < 1e-3f && h[i].primId == expPrim) {
                ++exactHits;
            }
        }
        printf("  Test 5 (512-Tri 5-Level Morton BVH4 + 4096 Rays): %u/%u exact hits (dist & primId)\n",
               exactHits, nRays);
        CHECK(exactHits == nRays, "M9E Test 5 expected %u/%u exact hits, got %u", nRays, nRays, exactHits);
    }

    printf("[PASS] M9E Hardware Ray Tracing verified!\n");
    return true;
}

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = (argc >= 2) ? argv[1] : "native-metal/build/NinpiaNativeMTLDriver.bundle";
        std::string hangBefore = read_sysctl_str("debug.ninpia_hang_stat");
        long killsBefore = parse_hang_kills(hangBefore);

        id<MTLDevice> dev = load_staged_device(bundlePath);
        if (!dev) return 1;
        printf("Loaded device: %s (%s)\n", dev.name.UTF8String, bundlePath);

        check_no_vulkan_images();

        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) {
            fprintf(stderr, "[FAIL] newCommandQueue returned nil\n");
            return 1;
        }

        test_m9a_icb(dev, q);
        test_m9b_sparse_textures(dev, q);
        test_m9c_tessellation(dev, q);
        test_m9d_mesh_shaders(dev, q);
        test_m9e_raytracing(dev, q);

        std::string hangAfter = read_sysctl_str("debug.ninpia_hang_stat");
        std::string faultAfter = read_sysctl_str("debug.ninpia_gcfault_stat");
        long killsAfter = parse_hang_kills(hangAfter);
        uint32_t faultSt = parse_gcfault_status(faultAfter);
        printf("\nKernel health: hang_kills=%ld->%ld gcfault_STATUS=0x%08x\n",
               killsBefore, killsAfter, faultSt);
        if (killsAfter != killsBefore || faultSt != 0u) {
            fprintf(stderr, "[FAIL] GPU hang or VM fault occurred!\n");
            gFails++;
        }

        if (gFails == 0) {
            printf("\n=== M9 SUITE OVERALL: PASS (0 failures) ===\n");
            return 0;
        } else {
            fprintf(stderr, "\n=== M9 SUITE OVERALL: FAIL (%d failures) ===\n", gFails);
            return 1;
        }
    }
}
