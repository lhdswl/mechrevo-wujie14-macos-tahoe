/*
 * test_m7c_windowserver.mm — Offscreen M7C WindowServer / SkyLight / QuartzCore
 *                            readiness & 2880x1800 IOSurface stress suite for
 *                            NinpiaMetal (ZERO Vulkan / ZERO NinpiaMTL / ZERO LLVM).
 *
 * Strictly offscreen: never touches live WindowServer or display scanout.
 * Loads build/NinpiaNativeMTLDriver.bundle directly via NSBundle.
 */

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/message.h>

#include <libgen.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <sys/sysctl.h>
#include <sys/time.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

@interface NSObject (NinpiaM7CSPI)
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
- (id<MTLTexture>)newTiledTextureWithDescriptor:(MTLTextureDescriptor *)desc
                                         offset:(NSUInteger)offset
                                    bytesPerRow:(NSUInteger)bytesPerRow;
- (void)commitAndWaitUntilSubmitted;
@end

namespace {

constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return (static_cast<uint32_t>(static_cast<uint8_t>(a)) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8)  |
           static_cast<uint32_t>(static_cast<uint8_t>(d));
}

double now_ms(void) {
    struct timeval tv{};
    gettimeofday(&tv, nullptr);
    return static_cast<double>(tv.tv_sec) * 1000.0 + static_cast<double>(tv.tv_usec) / 1000.0;
}

double current_rss_mb(void) {
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) {
        return 0.0;
    }
    return static_cast<double>(info.resident_size) / (1024.0 * 1024.0);
}

uint32_t read_stat_u32(const char *sysctl_name, const char *key) {
    char buf[512] = {};
    size_t len = sizeof(buf) - 1u;
    if (sysctlbyname(sysctl_name, buf, &len, nullptr, 0) != 0) return 0u;
    const char *p = strstr(buf, key);
    if (!p) return 0u;
    return static_cast<uint32_t>(strtoul(p + strlen(key), nullptr, 0));
}

void print_gpu_diag(const char *tag) {
    char hang[256] = {}, fault[256] = {}, vm[256] = {};
    size_t hl = sizeof(hang) - 1u, fl = sizeof(fault) - 1u, vl = sizeof(vm) - 1u;
    if (sysctlbyname("debug.ninpia_hang_stat", hang, &hl, nullptr, 0) != 0) snprintf(hang, sizeof(hang), "<na>");
    if (sysctlbyname("debug.ninpia_gcfault_stat", fault, &fl, nullptr, 0) != 0) snprintf(fault, sizeof(fault), "<na>");
    if (sysctlbyname("debug.ninpia_vm_diag", vm, &vl, nullptr, 0) != 0) snprintf(vm, sizeof(vm), "<na>");
    printf("[%s] hang: %s | gcfault: %s | vm: %s\n", tag, hang, fault, vm);
}

NSString *resolve_bundle_path(void) {
    char pathBuf[4096] = {};
    uint32_t sz = sizeof(pathBuf);
    if (_NSGetExecutablePath(pathBuf, &sz) == 0) {
        char *dir = dirname(pathBuf);
        NSString *cand = [NSString stringWithFormat:@"%s/NinpiaNativeMTLDriver.bundle", dir];
        if ([[NSFileManager defaultManager] fileExistsAtPath:cand]) return cand;
    }
    return @"build/NinpiaNativeMTLDriver.bundle";
}

id<MTLDevice> create_standalone_device(Class devCls, io_service_t accelSvc) {
    id obj = [[devCls alloc] initWithAcceleratorPort:accelSvc];
    return static_cast<id<MTLDevice>>(obj);
}

bool check_zero_vulkan_loaded(void) {
    const uint32_t cnt = _dyld_image_count();
    for (uint32_t i = 0u; i < cnt; ++i) {
        const char *name = _dyld_get_image_name(i);
        if (!name) continue;
        if (strstr(name, "legacy_vk") || strstr(name, "legacy_translator") || strstr(name, "legacy_llvm")) {
            fprintf(stderr, "[FAIL] Forbidden image loaded: %s\n", name);
            return false;
        }
    }
    printf("[PASS] Zero-Vulkan check: %u dyld images scanned, zero Vulkan/NinpiaMTL/LLVM\n", cnt);
    return true;
}

id<MTLLibrary> compile_src(id<MTLDevice> dev, NSString *src, const char *tag) {
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    if (!lib) {
        fprintf(stderr, "[FAIL] %s: newLibraryWithSource failed: %s\n",
                tag, err ? err.localizedDescription.UTF8String : "(null)");
    }
    return lib;
}

std::vector<uint8_t> readback_tex(id<MTLDevice> dev, id<MTLCommandQueue> q,
                                  id<MTLTexture> tex, NSUInteger bpp) {
    const NSUInteger w = tex.width;
    const NSUInteger h = tex.height;
    const NSUInteger bpr = ((w * bpp) + 255u) & ~255u;
    id<MTLBuffer> rb = [dev newBufferWithLength:bpr * h options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:tex
              sourceSlice:0
              sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(w, h, 1)
                 toBuffer:rb
        destinationOffset:0
   destinationBytesPerRow:bpr
 destinationBytesPerImage:bpr * h];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    std::vector<uint8_t> out(w * h * bpp);
    const uint8_t *src = static_cast<const uint8_t *>(rb.contents);
    for (NSUInteger y = 0u; y < h; ++y) {
        memcpy(out.data() + y * w * bpp, src + y * bpr, w * bpp);
    }
    return out;
}

bool near_u8(uint8_t actual, int expected, int tol = 2) {
    return abs(static_cast<int>(actual) - expected) <= tol;
}

/* --------------------------------------------------------------------------
 * Test 1: Real SkyLight & QuartzCore metallib compile + warm .phxaco cache
 * -------------------------------------------------------------------------- */
bool test_1_compositor_cache(Class devCls, io_service_t accelSvc) {
    printf("\n--- Test 1: SkyLight & QuartzCore Metallib + Warm VS/PS .phxaco Disk Cache ---\n");
    NSString *slPath = @"/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/SkyLightShaders.air64.metallib";
    NSString *qcPath = @"/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib";

    id<MTLDevice> dev1 = create_standalone_device(devCls, accelSvc);
    if (!dev1) { fprintf(stderr, "[FAIL] Test 1: dev1 nil\n"); return false; }

    NSError *err = nil;
    id<MTLLibrary> slLib1 = [dev1 newLibraryWithURL:[NSURL fileURLWithPath:slPath] error:&err];
    if (!slLib1) {
        fprintf(stderr, "[FAIL] Test 1: SkyLight load failed: %s\n",
                err ? err.localizedDescription.UTF8String : "(null)");
        return false;
    }
    id<MTLLibrary> qcLib = [dev1 newLibraryWithURL:[NSURL fileURLWithPath:qcPath] error:&err];
    if (!qcLib || qcLib.functionNames.count < 100u) {
        fprintf(stderr, "[FAIL] Test 1: QuartzCore load failed (cnt=%lu)\n",
                (unsigned long)(qcLib ? qcLib.functionNames.count : 0u));
        return false;
    }

    MTLFunctionConstantValues *fcs = [MTLFunctionConstantValues new];
    uint32_t zero = 0u;
    for (NSUInteger i = 0u; i < 64u; ++i) {
        [fcs setConstantValue:&zero type:MTLDataTypeBool atIndex:i];
    }

    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    vd.attributes[0].format = MTLVertexFormatFloat4;
    vd.attributes[0].offset = 0;
    vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatFloat4;
    vd.attributes[1].offset = 16;
    vd.attributes[1].bufferIndex = 0;
    vd.layouts[0].stride = 32;

    auto compile_sl_pso = [&](id<MTLDevice> d, id<MTLLibrary> lib, double &ms_out) -> bool {
        NSError *e = nil;
        const double t0 = now_ms();
        id<MTLFunction> vf = [lib newFunctionWithName:@"SimpleVertexShadow" constantValues:fcs error:&e];
        id<MTLFunction> ff = [lib newFunctionWithName:@"RippleFragment" constantValues:fcs error:&e];
        if (!vf || !ff) {
            fprintf(stderr, "[FAIL] Test 1: fn lookup failed: %s\n",
                    e ? e.localizedDescription.UTF8String : "(null)");
            return false;
        }
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vf;
        rpd.fragmentFunction = ff;
        rpd.vertexDescriptor = vd;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> pso = [d newRenderPipelineStateWithDescriptor:rpd error:&e];
        ms_out = now_ms() - t0;
        if (!pso) {
            fprintf(stderr, "[FAIL] Test 1: SkyLight PSO failed: %s\n",
                    e ? e.localizedDescription.UTF8String : "(null)");
            return false;
        }
        return true;
    };

    double cold_ms = 0.0, warm_ms = 0.0;
    if (!compile_sl_pso(dev1, slLib1, cold_ms)) return false;

    /* Fresh device bypasses in-memory cache so we exercise the on-disk .phxaco cache! */
    id<MTLDevice> dev2 = create_standalone_device(devCls, accelSvc);
    id<MTLLibrary> slLib2 = [dev2 newLibraryWithURL:[NSURL fileURLWithPath:slPath] error:&err];
    if (!dev2 || !slLib2) { fprintf(stderr, "[FAIL] Test 1: dev2/slLib2 nil\n"); return false; }
    if (!compile_sl_pso(dev2, slLib2, warm_ms)) return false;

    printf("[PASS] Test 1: SkyLight (%lu fns) + QuartzCore (%lu fns) OK | cold=%.2fms warm_disk=%.2fms\n",
           (unsigned long)slLib1.functionNames.count,
           (unsigned long)qcLib.functionNames.count,
           cold_ms, warm_ms);
    return true;
}

/* --------------------------------------------------------------------------
 * Test 2: Multi-MRT FB Fetch ([[color(0..2)]]) + DCC PWS Flush Coherence
 * -------------------------------------------------------------------------- */
bool test_2_mrt_fbfetch_pws(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- Test 2: Multi-MRT FB Fetch ([[color(0..2)]]) + DCC PWS Flush ---\n");
    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct V { float4 pos [[position]]; };\n"
         "vertex V vs_q(uint vid [[vertex_id]]) {\n"
         "    const float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
         "    V o; o.pos = float4(p[vid], 0, 1); return o;\n"
         "}\n"
         "struct MRT3 { float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; float4 c2 [[color(2)]]; };\n"
         "fragment MRT3 fs_seed() {\n"
         "    MRT3 o;\n"
         "    o.c0 = float4(0.20, 0.40, 0.60, 1.0);\n"
         "    o.c1 = float4(0.50, 0.10, 0.20, 1.0);\n"
         "    o.c2 = float4(0.10, 0.30, 0.10, 1.0);\n"
         "    return o;\n"
         "}\n"
         "fragment float4 fs_fetch(float4 c0 [[color(0)]],\n"
         "                         float4 c1 [[color(1)]],\n"
         "                         float4 c2 [[color(2)]]) {\n"
         "    return float4(c0.rgb + c1.rgb + c2.rgb, 1.0);\n"
         "}\n";
    id<MTLLibrary> lib = compile_src(dev, src, "Test 2");
    if (!lib) return false;

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:128
                                                                                 height:128
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> rt0 = [dev newTextureWithDescriptor:td];
    id<MTLTexture> rt1 = [dev newTextureWithDescriptor:td];
    id<MTLTexture> rt2 = [dev newTextureWithDescriptor:td];

    NSError *err = nil;
    MTLRenderPipelineDescriptor *p1d = [MTLRenderPipelineDescriptor new];
    p1d.vertexFunction = [lib newFunctionWithName:@"vs_q"];
    p1d.fragmentFunction = [lib newFunctionWithName:@"fs_seed"];
    p1d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    p1d.colorAttachments[1].pixelFormat = MTLPixelFormatBGRA8Unorm;
    p1d.colorAttachments[2].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> psoSeed = [dev newRenderPipelineStateWithDescriptor:p1d error:&err];

    MTLRenderPipelineDescriptor *p2d = [MTLRenderPipelineDescriptor new];
    p2d.vertexFunction = [lib newFunctionWithName:@"vs_q"];
    p2d.fragmentFunction = [lib newFunctionWithName:@"fs_fetch"];
    p2d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    p2d.colorAttachments[1].pixelFormat = MTLPixelFormatBGRA8Unorm;
    p2d.colorAttachments[2].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> psoFetch = [dev newRenderPipelineStateWithDescriptor:p2d error:&err];
    if (!psoSeed || !psoFetch) {
        fprintf(stderr, "[FAIL] Test 2: PSO failed: %s\n", err ? err.localizedDescription.UTF8String : "(null)");
        return false;
    }

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    id<MTLTexture> rts[3] = { rt0, rt1, rt2 };
    for (NSUInteger i = 0u; i < 3u; ++i) {
        rpd.colorAttachments[i].texture = rts[i];
        rpd.colorAttachments[i].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[i].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[i].clearColor = MTLClearColorMake(0, 0, 0, 1);
    }

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    [enc setRenderPipelineState:psoSeed];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    [enc textureBarrier]; /* Exercises GFX11 PWS CB+DB+DCC+L1+L2 flush! */
#pragma clang diagnostic pop
    [enc setRenderPipelineState:psoFetch];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    auto px = readback_tex(dev, q, rt0, 4u);
    const size_t off = (64u * 128u + 64u) * 4u;
    /* BGRA8: expected R=0.8(204), G=0.8(204), B=0.9(230), A=1.0(255) */
    const uint8_t b = px[off + 0], g = px[off + 1], r = px[off + 2], a = px[off + 3];
    if (!near_u8(r, 204, 3) || !near_u8(g, 204, 3) || !near_u8(b, 230, 3) || a != 255u) {
        fprintf(stderr, "[FAIL] Test 2: got RGBA=(%u,%u,%u,%u) expected ~(204,204,230,255)\n", r, g, b, a);
        return false;
    }
    printf("[PASS] Test 2: 3-MRT FB fetch + DCC PWS flush RGBA=(%u,%u,%u,%u)\n", r, g, b, a);
    return true;
}

/* --------------------------------------------------------------------------
 * Test 3: PS image_store (texture2d<float, access::write>)
 * -------------------------------------------------------------------------- */
bool test_3_ps_image_store(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- Test 3: PS image_store (texture2d<float, access::write>) ---\n");
    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct V { float4 pos [[position]]; };\n"
         "vertex V vs_q(uint vid [[vertex_id]]) {\n"
         "    const float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
         "    V o; o.pos = float4(p[vid], 0, 1); return o;\n"
         "}\n"
         "fragment float4 fs_store(V in [[stage_in]],\n"
         "                         texture2d<float, access::write> outTex [[texture(0)]]) {\n"
         "    uint2 xy = uint2(in.pos.xy);\n"
         "    if (xy.x < outTex.get_width() && xy.y < outTex.get_height()) {\n"
         "        outTex.write(float4(0.25, 0.50, 0.75, 1.0), xy);\n"
         "    }\n"
         "    return float4(1.0, 0.0, 0.0, 1.0);\n"
         "}\n";
    id<MTLLibrary> lib = compile_src(dev, src, "Test 3");
    if (!lib) return false;

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:64
                                                                                 height:64
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
    id<MTLTexture> aux = [dev newTextureWithDescriptor:td];

    NSError *err = nil;
    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_q"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"fs_store"];
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!pso) {
        fprintf(stderr, "[FAIL] Test 3: PSO failed: %s\n", err ? err.localizedDescription.UTF8String : "(null)");
        return false;
    }

    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = rt;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    [enc setRenderPipelineState:pso];
    [enc setFragmentTexture:aux atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    auto pxRt = readback_tex(dev, q, rt, 4u);
    auto pxAux = readback_tex(dev, q, aux, 4u);
    const size_t off = (32u * 64u + 32u) * 4u;
    if (pxRt[off + 2] != 255u || pxRt[off + 1] != 0u || pxRt[off + 0] != 0u) {
        fprintf(stderr, "[FAIL] Test 3: RT pixel wrong BGRA=(%u,%u,%u,%u)\n",
                pxRt[off], pxRt[off+1], pxRt[off+2], pxRt[off+3]);
        return false;
    }
    /* aux BGRA8: expected R=64, G=128, B=191, A=255 */
    const uint8_t ab = pxAux[off + 0], ag = pxAux[off + 1], ar = pxAux[off + 2], aa = pxAux[off + 3];
    if (!near_u8(ar, 64, 2) || !near_u8(ag, 128, 2) || !near_u8(ab, 191, 2) || aa != 255u) {
        fprintf(stderr, "[FAIL] Test 3: aux image_store RGBA=(%u,%u,%u,%u) expected ~(64,128,191,255)\n",
                ar, ag, ab, aa);
        return false;
    }
    printf("[PASS] Test 3: PS image_store aux RGBA=(%u,%u,%u,%u) + RT red verified\n", ar, ag, ab, aa);
    return true;
}

/* --------------------------------------------------------------------------
 * Test 4: Semantic-Name Varying Linking (Out-of-Order) + [[point_coord]]
 * -------------------------------------------------------------------------- */
bool test_4_name_link_point_coord(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- Test 4: Semantic-Name Varying Linking + [[point_coord]] ---\n");
    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct VOut {\n"
         "    float4 pos [[position]];\n"
         "    float4 secondField;\n"
         "    float4 firstField;\n"
         "    float psize [[point_size]];\n"
         "};\n"
         "struct FIn {\n"
         "    float4 firstField;\n"
         "    float4 secondField;\n"
         "};\n"
         "vertex VOut vs_pt(uint vid [[vertex_id]]) {\n"
         "    VOut o;\n"
         "    o.pos = float4(0.0, 0.0, 0.0, 1.0);\n"
         "    o.secondField = float4(0.2, 0.8, 0.4, 1.0);\n"
         "    o.firstField  = float4(0.9, 0.1, 0.3, 1.0);\n"
         "    o.psize = 16.0;\n"
         "    return o;\n"
         "}\n"
         "fragment float4 fs_pt(FIn in [[stage_in]], float2 pc [[point_coord]]) {\n"
         "    return float4(in.firstField.r, in.secondField.g, pc.x, 1.0);\n"
         "}\n";
    id<MTLLibrary> lib = compile_src(dev, src, "Test 4");
    if (!lib) return false;

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:64
                                                                                 height:64
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:td];

    NSError *err = nil;
    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_pt"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"fs_pt"];
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!pso) {
        fprintf(stderr, "[FAIL] Test 4: PSO failed: %s\n", err ? err.localizedDescription.UTF8String : "(null)");
        return false;
    }

    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = rt;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    [enc setRenderPipelineState:pso];
    [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:1];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    auto px = readback_tex(dev, q, rt, 4u);
    const size_t offL = (32u * 64u + 25u) * 4u;
    const size_t offR = (32u * 64u + 38u) * 4u;
    const uint8_t rL = px[offL + 2], gL = px[offL + 1], bL = px[offL + 0];
    const uint8_t rR = px[offR + 2], gR = px[offR + 1], bR = px[offR + 0];
    if (!near_u8(rL, 230, 3) || !near_u8(gL, 204, 3) ||
        !near_u8(rR, 230, 3) || !near_u8(gR, 204, 3) ||
        !(bR > bL + 150)) {
        fprintf(stderr, "[FAIL] Test 4: L=(%u,%u,%u) R=(%u,%u,%u) expected R~230,G~204,B_R>B_L+150\n",
                rL, gL, bL, rR, gR, bR);
        return false;
    }
    printf("[PASS] Test 4: swapped varying names + [[point_coord]] L=(%u,%u,%u) R=(%u,%u,%u)\n",
           rL, gL, bL, rR, gR, bR);
    return true;
}

/* --------------------------------------------------------------------------
 * Test 5: MTLPixelFormatA8Unorm Native Render + Blend + Alpha Mask + Sample
 * -------------------------------------------------------------------------- */
bool test_5_a8unorm_render_blend_sample(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- Test 5: A8Unorm Native Render + Alpha Blend + WriteMaskAlpha + Sample ---\n");
    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct V { float4 pos [[position]]; float2 uv; };\n"
         "vertex V vs_q(uint vid [[vertex_id]]) {\n"
         "    const float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
         "    V o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
         "}\n"
         "fragment float4 fs_a8() { return float4(0.9, 0.8, 0.7, 0.5); }\n"
         "fragment float4 fs_samp(V in [[stage_in]], texture2d<float> t [[texture(0)]]) {\n"
         "    constexpr sampler s(filter::nearest);\n"
         "    return t.sample(s, float2(0.5, 0.5));\n"
         "}\n";
    id<MTLLibrary> lib = compile_src(dev, src, "Test 5");
    if (!lib) return false;

    MTLTextureDescriptor *a8d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatA8Unorm
                                                                                   width:64 height:64 mipmapped:NO];
    a8d.storageMode = MTLStorageModePrivate;
    a8d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> a8Tex = [dev newTextureWithDescriptor:a8d];

    MTLTextureDescriptor *bgd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                   width:64 height:64 mipmapped:NO];
    bgd.storageMode = MTLStorageModePrivate;
    bgd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> bgTex = [dev newTextureWithDescriptor:bgd];

    NSError *err = nil;
    MTLRenderPipelineDescriptor *pA8 = [MTLRenderPipelineDescriptor new];
    pA8.vertexFunction = [lib newFunctionWithName:@"vs_q"];
    pA8.fragmentFunction = [lib newFunctionWithName:@"fs_a8"];
    pA8.colorAttachments[0].pixelFormat = MTLPixelFormatA8Unorm;
    pA8.colorAttachments[0].blendingEnabled = YES;
    pA8.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
    pA8.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
    pA8.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
    pA8.colorAttachments[0].writeMask = MTLColorWriteMaskAlpha;
    id<MTLRenderPipelineState> psoA8 = [dev newRenderPipelineStateWithDescriptor:pA8 error:&err];

    MTLRenderPipelineDescriptor *pSamp = [MTLRenderPipelineDescriptor new];
    pSamp.vertexFunction = [lib newFunctionWithName:@"vs_q"];
    pSamp.fragmentFunction = [lib newFunctionWithName:@"fs_samp"];
    pSamp.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> psoSamp = [dev newRenderPipelineStateWithDescriptor:pSamp error:&err];
    if (!psoA8 || !psoSamp) {
        fprintf(stderr, "[FAIL] Test 5: PSO failed: %s\n", err ? err.localizedDescription.UTF8String : "(null)");
        return false;
    }

    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
    rp1.colorAttachments[0].texture = a8Tex;
    rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp1.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0.25);
    id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
    [e1 setRenderPipelineState:psoA8];
    [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e1 endEncoding];

    MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
    rp2.colorAttachments[0].texture = bgTex;
    rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
    [e2 setRenderPipelineState:psoSamp];
    [e2 setFragmentTexture:a8Tex atIndex:0];
    [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e2 endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    auto px = readback_tex(dev, q, bgTex, 4u);
    const size_t off = (32u * 64u + 32u) * 4u;
    const uint8_t b = px[off + 0], g = px[off + 1], r = px[off + 2], a = px[off + 3];
    if (r != 0u || g != 0u || b != 0u || !near_u8(a, 191, 3)) {
        fprintf(stderr, "[FAIL] Test 5: sampled A8 RGBA=(%u,%u,%u,%u) expected (0,0,0,~191)\n", r, g, b, a);
        return false;
    }
    printf("[PASS] Test 5: A8Unorm clear(0.25)+blend(0.50)+mask(Alpha)+sample -> RGBA=(%u,%u,%u,%u)\n", r, g, b, a);
    return true;
}

/* --------------------------------------------------------------------------
 * Test 6: MTLTextureSwizzleChannels + Nested View Swizzle Composition
 * -------------------------------------------------------------------------- */
bool test_6_texture_swizzle(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- Test 6: MTLTextureSwizzleChannels + Nested View Swizzle ---\n");
    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct V { float4 pos [[position]]; };\n"
         "vertex V vs_q(uint vid [[vertex_id]]) {\n"
         "    const float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
         "    V o; o.pos = float4(p[vid], 0, 1); return o;\n"
         "}\n"
         "fragment float4 fs_s(texture2d<float> t [[texture(0)]]) {\n"
         "    constexpr sampler s(filter::nearest);\n"
         "    return t.sample(s, float2(0.5, 0.5));\n"
         "}\n";
    id<MTLLibrary> lib = compile_src(dev, src, "Test 6");
    if (!lib) return false;

    MTLTextureDescriptor *rgd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm
                                                                                   width:32 height:32 mipmapped:NO];
    rgd.storageMode = MTLStorageModeShared;
    rgd.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> rgTex = [dev newTextureWithDescriptor:rgd];
    std::vector<uint8_t> rgBytes(32u * 32u * 2u);
    for (size_t i = 0u; i < 32u * 32u; ++i) {
        rgBytes[i * 2u + 0u] = 200u;
        rgBytes[i * 2u + 1u] = 50u;
    }
    [rgTex replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:rgBytes.data() bytesPerRow:64];

    MTLTextureSwizzleChannels sw1 = MTLTextureSwizzleChannelsMake(
        MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleGreen);
    id<MTLTexture> v1 = [rgTex newTextureViewWithPixelFormat:MTLPixelFormatRG8Unorm
                                                 textureType:MTLTextureType2D
                                                      levels:NSMakeRange(0, 1)
                                                      slices:NSMakeRange(0, 1)
                                                     swizzle:sw1];
    MTLTextureSwizzleChannels sw2 = MTLTextureSwizzleChannelsMake(
        MTLTextureSwizzleAlpha, MTLTextureSwizzleBlue, MTLTextureSwizzleZero, MTLTextureSwizzleOne);
    id<MTLTexture> v2 = [v1 newTextureViewWithPixelFormat:MTLPixelFormatRG8Unorm
                                              textureType:MTLTextureType2D
                                                   levels:NSMakeRange(0, 1)
                                                   slices:NSMakeRange(0, 1)
                                                  swizzle:sw2];
    if (!v1 || !v2 || v1.swizzle.red != MTLTextureSwizzleRed || v1.swizzle.alpha != MTLTextureSwizzleGreen) {
        fprintf(stderr, "[FAIL] Test 6: swizzle view creation/getter failed\n");
        return false;
    }

    MTLTextureDescriptor *rtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                   width:32 height:32 mipmapped:NO];
    rtd.storageMode = MTLStorageModePrivate;
    rtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> rt1 = [dev newTextureWithDescriptor:rtd];
    id<MTLTexture> rt2 = [dev newTextureWithDescriptor:rtd];

    NSError *err = nil;
    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_q"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"fs_s"];
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!pso) { fprintf(stderr, "[FAIL] Test 6: PSO nil\n"); return false; }

    auto draw_view = [&](id<MTLTexture> srcTex, id<MTLTexture> dstTex) {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = dstTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:srcTex atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
    };
    draw_view(v1, rt1);
    draw_view(v2, rt2);

    auto p1 = readback_tex(dev, q, rt1, 4u);
    auto p2 = readback_tex(dev, q, rt2, 4u);
    const size_t off = (16u * 32u + 16u) * 4u;
    if (!near_u8(p1[off+2], 200) || !near_u8(p1[off+1], 200) || !near_u8(p1[off+0], 200) || !near_u8(p1[off+3], 50)) {
        fprintf(stderr, "[FAIL] Test 6: v1 RGBA=(%u,%u,%u,%u) expected (200,200,200,50)\n",
                p1[off+2], p1[off+1], p1[off+0], p1[off+3]);
        return false;
    }
    if (!near_u8(p2[off+2], 50) || !near_u8(p2[off+1], 200) || p2[off+0] != 0u || p2[off+3] != 255u) {
        fprintf(stderr, "[FAIL] Test 6: v2 RGBA=(%u,%u,%u,%u) expected (50,200,0,255)\n",
                p2[off+2], p2[off+1], p2[off+0], p2[off+3]);
        return false;
    }
    printf("[PASS] Test 6: swizzle v1=(%u,%u,%u,%u) nested v2=(%u,%u,%u,%u)\n",
           p1[off+2], p1[off+1], p1[off+0], p1[off+3],
           p2[off+2], p2[off+1], p2[off+0], p2[off+3]);
    return true;
}

/* --------------------------------------------------------------------------
 * Test 7: CoreAnimation Odd-Pitch Buffer Textures + Mipmapped Tiled Buffer
 * -------------------------------------------------------------------------- */
bool test_7_buffer_textures_shadow(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- Test 7: Odd-Pitch Buffer Textures (_bufferShadow) + Mipmapped Tiled Buffer ---\n");
    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct V { float4 pos [[position]]; };\n"
         "vertex V vs_q(uint vid [[vertex_id]]) {\n"
         "    const float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
         "    V o; o.pos = float4(p[vid], 0, 1); return o;\n"
         "}\n"
         "fragment float4 fs_samp(texture2d<float> t [[texture(0)]]) {\n"
         "    constexpr sampler s(filter::nearest);\n"
         "    return t.sample(s, float2(0.5, 0.5));\n"
         "}\n"
         "fragment float4 fs_samp_lod3(texture2d<float> t [[texture(0)]]) {\n"
         "    constexpr sampler s(filter::nearest, mip_filter::nearest);\n"
         "    return t.sample(s, float2(0.5, 0.5), level(3.0));\n"
         "}\n"
         "fragment float4 fs_solid() { return float4(0.25, 0.50, 0.75, 1.0); }\n";
    id<MTLLibrary> lib = compile_src(dev, src, "Test 7");
    if (!lib) return false;

    id<MTLBuffer> buf = [dev newBufferWithLength:256u * 1024u options:MTLResourceStorageModeShared];
    memset(buf.contents, 0, buf.length);

    /* 7a: A8 29x29 bpr=64 offset=32 (odd pitch + unaligned offset) */
    uint8_t *a8Dst = static_cast<uint8_t *>(buf.contents) + 32u;
    for (NSUInteger y = 0u; y < 29u; ++y) {
        memset(a8Dst + y * 64u, 0xA0, 29u);
    }
    MTLTextureDescriptor *a8d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatA8Unorm
                                                                                   width:29 height:29 mipmapped:NO];
    a8d.storageMode = MTLStorageModeShared;
    a8d.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> a8BufTex = [buf newTextureWithDescriptor:a8d offset:32 bytesPerRow:64];
    if (!a8BufTex) { fprintf(stderr, "[FAIL] Test 7a: odd-pitch A8 buffer texture nil\n"); return false; }

    /* 7b: BGRA8 234x18 bpr=960 offset=4096 -> render target writeback to CPU buffer */
    MTLTextureDescriptor *bgd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                   width:234 height:18 mipmapped:NO];
    bgd.storageMode = MTLStorageModeShared;
    bgd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> bgBufTex = [buf newTextureWithDescriptor:bgd offset:4096 bytesPerRow:960];
    if (!bgBufTex) { fprintf(stderr, "[FAIL] Test 7b: odd-pitch BGRA8 buffer texture nil\n"); return false; }

    MTLTextureDescriptor *rtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                   width:32 height:32 mipmapped:NO];
    rtd.storageMode = MTLStorageModePrivate;
    rtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> rtCheck = [dev newTextureWithDescriptor:rtd];

    NSError *err = nil;
    MTLRenderPipelineDescriptor *pS = [MTLRenderPipelineDescriptor new];
    pS.vertexFunction = [lib newFunctionWithName:@"vs_q"];
    pS.fragmentFunction = [lib newFunctionWithName:@"fs_samp"];
    pS.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> psoSamp = [dev newRenderPipelineStateWithDescriptor:pS error:&err];

    MTLRenderPipelineDescriptor *pSolid = [MTLRenderPipelineDescriptor new];
    pSolid.vertexFunction = [lib newFunctionWithName:@"vs_q"];
    pSolid.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
    pSolid.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> psoSolid = [dev newRenderPipelineStateWithDescriptor:pSolid error:&err];

    MTLRenderPipelineDescriptor *pLod3 = [MTLRenderPipelineDescriptor new];
    pLod3.vertexFunction = [lib newFunctionWithName:@"vs_q"];
    pLod3.fragmentFunction = [lib newFunctionWithName:@"fs_samp_lod3"];
    pLod3.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> psoLod3 = [dev newRenderPipelineStateWithDescriptor:pLod3 error:&err];
    if (!psoSamp || !psoSolid || !psoLod3) { fprintf(stderr, "[FAIL] Test 7: PSO nil\n"); return false; }

    /* Execute 7a + 7b + 7d (same-CB multi-pass render->sample of odd-pitch _bufferShadow) */
    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
    rp1.colorAttachments[0].texture = rtCheck;
    rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
    [e1 setRenderPipelineState:psoSamp];
    [e1 setFragmentTexture:a8BufTex atIndex:0];
    [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e1 endEncoding];

    MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
    rp2.colorAttachments[0].texture = bgBufTex;
    rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
    [e2 setRenderPipelineState:psoSolid];
    [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e2 endEncoding];

    /* Pass 3 in SAME CB samples bgBufTex — must NOT clobber Pass 2's output with stale parentBuffer! */
    id<MTLTexture> rtSameCb = [dev newTextureWithDescriptor:rtd];
    MTLRenderPassDescriptor *rp2b = [MTLRenderPassDescriptor renderPassDescriptor];
    rp2b.colorAttachments[0].texture = rtSameCb;
    rp2b.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp2b.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e2b = [cb renderCommandEncoderWithDescriptor:rp2b];
    [e2b setRenderPipelineState:psoSamp];
    [e2b setFragmentTexture:bgBufTex atIndex:0];
    [e2b drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e2b endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    auto px7a = readback_tex(dev, q, rtCheck, 4u);
    const uint8_t a7a = px7a[(16u * 32u + 16u) * 4u + 3u];
    if (!near_u8(a7a, 0xA0, 2)) {
        fprintf(stderr, "[FAIL] Test 7a: odd-pitch A8 sample alpha=%u expected 160\n", a7a);
        return false;
    }

    auto px7d = readback_tex(dev, q, rtSameCb, 4u);
    const size_t o7d = (16u * 32u + 16u) * 4u;
    if (!near_u8(px7d[o7d+2], 64, 2) || !near_u8(px7d[o7d+1], 128, 2) || !near_u8(px7d[o7d+0], 191, 2)) {
        fprintf(stderr, "[FAIL] Test 7d: same-CB shadow render->sample RGBA=(%u,%u,%u,%u) expected ~(64,128,191,255)\n",
                px7d[o7d+2], px7d[o7d+1], px7d[o7d+0], px7d[o7d+3]);
        return false;
    }

    const uint8_t *cpu7b = static_cast<const uint8_t *>(buf.contents) + 4096u + 9u * 960u + 100u * 4u;
    if (!near_u8(cpu7b[2], 64, 2) || !near_u8(cpu7b[1], 128, 2) || !near_u8(cpu7b[0], 191, 2) || cpu7b[3] != 255u) {
        fprintf(stderr, "[FAIL] Test 7b: odd-pitch BGRA8 CPU writeback RGBA=(%u,%u,%u,%u) expected ~(64,128,191,255)\n",
                cpu7b[2], cpu7b[1], cpu7b[0], cpu7b[3]);
        return false;
    }

    /* 7c: Mipmapped tiled buffer texture (64x64, mipmapped=YES, Private desc on Shared buf) */
    uint8_t *mipSrc = static_cast<uint8_t *>(buf.contents) + 65536u;
    for (size_t i = 0u; i < 64u * 64u; ++i) {
        mipSrc[i * 4u + 0u] = 40u;  /* B */
        mipSrc[i * 4u + 1u] = 220u; /* G */
        mipSrc[i * 4u + 2u] = 80u;  /* R */
        mipSrc[i * 4u + 3u] = 255u; /* A */
    }
    MTLTextureDescriptor *mipDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                       width:64 height:64 mipmapped:YES];
    mipDesc.storageMode = MTLStorageModePrivate;
    mipDesc.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> mipTex = [(id)buf newTiledTextureWithDescriptor:mipDesc offset:65536 bytesPerRow:256];
    if (!mipTex || mipTex.mipmapLevelCount != 7u) {
        fprintf(stderr, "[FAIL] Test 7c: newTiledTextureWithDescriptor failed (mip=%lu)\n",
                (unsigned long)(mipTex ? mipTex.mipmapLevelCount : 0u));
        return false;
    }
    id<MTLCommandBuffer> cb2 = [q commandBuffer];
    id<MTLRenderCommandEncoder> e3 = [cb2 renderCommandEncoderWithDescriptor:rp1];
    [e3 setRenderPipelineState:psoLod3];
    [e3 setFragmentTexture:mipTex atIndex:0];
    [e3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e3 endEncoding];
    [cb2 commit];
    [cb2 waitUntilCompleted];
    auto px7c = readback_tex(dev, q, rtCheck, 4u);
    const size_t o7c = (16u * 32u + 16u) * 4u;
    if (!near_u8(px7c[o7c+2], 80, 3) || !near_u8(px7c[o7c+1], 220, 3) || !near_u8(px7c[o7c+0], 40, 3)) {
        fprintf(stderr, "[FAIL] Test 7c: mip3 RGBA=(%u,%u,%u,%u) expected ~(80,220,40,255)\n",
                px7c[o7c+2], px7c[o7c+1], px7c[o7c+0], px7c[o7c+3]);
        return false;
    }
    printf("[PASS] Test 7: A8 odd-pitch a=%u | BGRA8 writeback (%u,%u,%u) | tiled mip3 (%u,%u,%u)\n",
           a7a, cpu7b[2], cpu7b[1], cpu7b[0], px7c[o7c+2], px7c[o7c+1], px7c[o7c+0]);
    return true;
}

/* --------------------------------------------------------------------------
 * Test 8: Dual-Source Blending (OneMinusSource1Color / [[index(1)]])
 * -------------------------------------------------------------------------- */
bool test_8_dual_source_blend(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- Test 8: Dual-Source Blending ([[index(1)]] / OneMinusSource1Color) ---\n");
    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct V { float4 pos [[position]]; };\n"
         "vertex V vs_q(uint vid [[vertex_id]]) {\n"
         "    const float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
         "    V o; o.pos = float4(p[vid], 0, 1); return o;\n"
         "}\n"
         "struct DualOut {\n"
         "    float4 c0 [[color(0), index(0)]];\n"
         "    float4 c1 [[color(0), index(1)]];\n"
         "};\n"
         "fragment DualOut fs_dual() {\n"
         "    DualOut o;\n"
         "    o.c0 = float4(0.10, 0.20, 0.30, 1.0);\n"
         "    o.c1 = float4(0.50, 0.25, 0.75, 1.0);\n"
         "    return o;\n"
         "}\n";
    id<MTLLibrary> lib = compile_src(dev, src, "Test 8");
    if (!lib) return false;

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:64 height:64 mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:td];

    NSError *err = nil;
    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_q"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"fs_dual"];
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    rpd.colorAttachments[0].blendingEnabled = YES;
    rpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
    rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSource1Color;
    rpd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
    rpd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
    rpd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!pso) {
        fprintf(stderr, "[FAIL] Test 8: PSO failed: %s\n", err ? err.localizedDescription.UTF8String : "(null)");
        return false;
    }

    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = rt;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0.80, 0.60, 0.40, 1.0);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc setRenderPipelineState:pso];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    auto px = readback_tex(dev, q, rt, 4u);
    const size_t off = (32u * 64u + 32u) * 4u;
    /* Expected: R=0.1+0.8*0.5=0.5(128), G=0.2+0.6*0.75=0.65(166), B=0.3+0.4*0.25=0.4(102) */
    const uint8_t b = px[off + 0], g = px[off + 1], r = px[off + 2];
    if (!near_u8(r, 128, 3) || !near_u8(g, 166, 3) || !near_u8(b, 102, 3)) {
        fprintf(stderr, "[FAIL] Test 8: dual-src RGB=(%u,%u,%u) expected ~(128,166,102)\n", r, g, b);
        return false;
    }
    printf("[PASS] Test 8: dual-source blend RGB=(%u,%u,%u)\n", r, g, b);
    return true;
}

/* --------------------------------------------------------------------------
 * Test 9: Dynamic Sampler lodMinClamp / lodMaxClamp on Same Encoder
 * -------------------------------------------------------------------------- */
bool test_9_dynamic_sampler_lod(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- Test 9: Dynamic Sampler lodMinClamp / lodMaxClamp ---\n");
    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct V { float4 pos [[position]]; float2 uv; };\n"
         "vertex V vs_half(uint vid [[vertex_id]], constant float2 &xRange [[buffer(0)]]) {\n"
         "    const float2 q[6] = {\n"
         "        float2(xRange.x, -1), float2(xRange.y, -1), float2(xRange.x, 1),\n"
         "        float2(xRange.y, -1), float2(xRange.y,  1), float2(xRange.x, 1)\n"
         "    };\n"
         "    V o; o.pos = float4(q[vid], 0, 1); o.uv = q[vid] * 0.5 + 0.5; return o;\n"
         "}\n"
         "fragment float4 fs_lod(V in [[stage_in]],\n"
         "                       texture2d<float> t [[texture(0)]],\n"
         "                       sampler s [[sampler(0)]]) {\n"
         "    return t.sample(s, in.uv);\n"
         "}\n";
    id<MTLLibrary> lib = compile_src(dev, src, "Test 9");
    if (!lib) return false;

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:64 height:64 mipmapped:YES];
    td.mipmapLevelCount = 4;
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> mipTex = [dev newTextureWithDescriptor:td];
    const uint8_t mipBGRA[4][4] = {
        {   0,   0, 255, 255 }, /* mip0: RED */
        {   0, 255,   0, 255 }, /* mip1: GREEN */
        { 255,   0,   0, 255 }, /* mip2: BLUE */
        { 255, 255, 255, 255 }, /* mip3: WHITE */
    };
    for (NSUInteger lv = 0u; lv < 4u; ++lv) {
        const NSUInteger dim = 64u >> lv;
        std::vector<uint8_t> data(dim * dim * 4u);
        for (size_t i = 0u; i < dim * dim; ++i) memcpy(&data[i * 4u], mipBGRA[lv], 4u);
        [mipTex replaceRegion:MTLRegionMake2D(0, 0, dim, dim) mipmapLevel:lv withBytes:data.data() bytesPerRow:dim * 4u];
    }

    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterNearest;
    sd.magFilter = MTLSamplerMinMagFilterNearest;
    sd.mipFilter = MTLSamplerMipFilterNearest;
    id<MTLSamplerState> samp = [dev newSamplerStateWithDescriptor:sd];

    MTLTextureDescriptor *rtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                   width:64 height:64 mipmapped:NO];
    rtd.storageMode = MTLStorageModePrivate;
    rtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:rtd];

    NSError *err = nil;
    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_half"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"fs_lod"];
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!pso) { fprintf(stderr, "[FAIL] Test 9: PSO nil\n"); return false; }

    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = rt;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc setRenderPipelineState:pso];
    [enc setFragmentTexture:mipTex atIndex:0];

    float leftX[2] = { -1.0f, 0.0f };
    [enc setVertexBytes:leftX length:sizeof(leftX) atIndex:0];
    [enc setFragmentSamplerState:samp lodMinClamp:0.0f lodMaxClamp:0.0f atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

    float rightX[2] = { 0.0f, 1.0f };
    [enc setVertexBytes:rightX length:sizeof(rightX) atIndex:0];
    [enc setFragmentSamplerState:samp lodMinClamp:2.0f lodMaxClamp:2.0f atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    auto px = readback_tex(dev, q, rt, 4u);
    const size_t oL = (32u * 64u + 16u) * 4u;
    const size_t oR = (32u * 64u + 48u) * 4u;
    if (px[oL+2] != 255u || px[oL+1] != 0u || px[oL+0] != 0u ||
        px[oR+2] != 0u || px[oR+1] != 0u || px[oR+0] != 255u) {
        fprintf(stderr, "[FAIL] Test 9: L=(%u,%u,%u) R=(%u,%u,%u) expected RED / BLUE\n",
                px[oL+2], px[oL+1], px[oL+0], px[oR+2], px[oR+1], px[oR+0]);
        return false;
    }
    printf("[PASS] Test 9: dynamic sampler LOD clamp L=(255,0,0) mip0 | R=(0,0,255) mip2\n");
    return true;
}

/* --------------------------------------------------------------------------
 * Test 10: DCC-Enabled BGRA8Unorm -> BGRA8Unorm_sRGB View Coherence
 * -------------------------------------------------------------------------- */
bool test_10_dcc_srgb_view(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- Test 10: DCC-Enabled BGRA8Unorm -> BGRA8Unorm_sRGB View Coherence ---\n");
    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct V { float4 pos [[position]]; };\n"
         "vertex V vs_q(uint vid [[vertex_id]]) {\n"
         "    const float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
         "    V o; o.pos = float4(p[vid], 0, 1); return o;\n"
         "}\n"
         "fragment float4 fs_lin() { return float4(0.214, 0.214, 0.214, 1.0); }\n"
         "fragment float4 fs_samp(texture2d<float> t [[texture(0)]]) {\n"
         "    constexpr sampler s(filter::nearest);\n"
         "    return t.sample(s, float2(0.5, 0.5));\n"
         "}\n";
    id<MTLLibrary> lib = compile_src(dev, src, "Test 10");
    if (!lib) return false;

    /* 256x256 (256 KiB >= kNinpiaSlabMaxAlloc) without PixelFormatView so GFX11 DCC is ACTUALLY enabled! */
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:256 height:256 mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> linTex = [dev newTextureWithDescriptor:td];
    id<MTLTexture> srgbView = [linTex newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
    /* Also verify a 2DArray view of a DCC-enabled texture does not carry invalid DCC flag. */
    id<MTLTexture> arrView = [linTex newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                       textureType:MTLTextureType2DArray
                                                            levels:NSMakeRange(0, 1)
                                                            slices:NSMakeRange(0, 1)];
    id<MTLTexture> outLin = [dev newTextureWithDescriptor:td];
    id<MTLTexture> outSrgb = [dev newTextureWithDescriptor:td];
    if (!srgbView || !arrView) { fprintf(stderr, "[FAIL] Test 10: sRGB/2DArray view nil\n"); return false; }

    NSError *err = nil;
    MTLRenderPipelineDescriptor *pW = [MTLRenderPipelineDescriptor new];
    pW.vertexFunction = [lib newFunctionWithName:@"vs_q"];
    pW.fragmentFunction = [lib newFunctionWithName:@"fs_lin"];
    pW.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm_sRGB;
    id<MTLRenderPipelineState> psoWrite = [dev newRenderPipelineStateWithDescriptor:pW error:&err];

    MTLRenderPipelineDescriptor *pS = [MTLRenderPipelineDescriptor new];
    pS.vertexFunction = [lib newFunctionWithName:@"vs_q"];
    pS.fragmentFunction = [lib newFunctionWithName:@"fs_samp"];
    pS.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> psoSamp = [dev newRenderPipelineStateWithDescriptor:pS error:&err];
    if (!psoWrite || !psoSamp) { fprintf(stderr, "[FAIL] Test 10: PSO nil\n"); return false; }

    id<MTLCommandBuffer> cb = [q commandBuffer];
    /* Render linear 0.214 into sRGB view -> stored byte should be ~127 */
    MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
    rp1.colorAttachments[0].texture = srgbView;
    rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
    [e1 setRenderPipelineState:psoWrite];
    [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e1 endEncoding];

    /* Sample through linear parent -> expect ~127 */
    MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
    rp2.colorAttachments[0].texture = outLin;
    rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
    [e2 setRenderPipelineState:psoSamp];
    [e2 setFragmentTexture:linTex atIndex:0];
    [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e2 endEncoding];

    /* Sample through sRGB view -> linearizes ~127 back to ~0.214 -> ~55 */
    MTLRenderPassDescriptor *rp3 = [MTLRenderPassDescriptor renderPassDescriptor];
    rp3.colorAttachments[0].texture = outSrgb;
    rp3.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp3.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e3 = [cb renderCommandEncoderWithDescriptor:rp3];
    [e3 setRenderPipelineState:psoSamp];
    [e3 setFragmentTexture:srgbView atIndex:0];
    [e3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e3 endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    auto pLin = readback_tex(dev, q, outLin, 4u);
    auto pSrgb = readback_tex(dev, q, outSrgb, 4u);
    const size_t off = (128u * 256u + 128u) * 4u;
    if (!near_u8(pLin[off+2], 127, 3) || !near_u8(pSrgb[off+2], 55, 3)) {
        fprintf(stderr, "[FAIL] Test 10: linRead=%u (exp ~127) srgbRead=%u (exp ~55)\n",
                pLin[off+2], pSrgb[off+2]);
        return false;
    }
    printf("[PASS] Test 10: DCC BGRA8<->sRGB view coherent: rawByte=%u linearized=%u\n",
           pLin[off+2], pSrgb[off+2]);
    return true;
}

/* --------------------------------------------------------------------------
 * Test 11: MTLParallelRenderCommandEncoder Out-of-Order Sub-Encoder Replay
 * -------------------------------------------------------------------------- */
bool test_11_parallel_render_encoder(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- Test 11: MTLParallelRenderCommandEncoder Creation-Order Determinism ---\n");
    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct V { float4 pos [[position]]; };\n"
         "struct RectU { float4 bounds; float4 color; };\n"
         "vertex V vs_rect(uint vid [[vertex_id]], constant RectU &u [[buffer(0)]]) {\n"
         "    const float2 p[6] = {\n"
         "        float2(u.bounds.x, u.bounds.y), float2(u.bounds.z, u.bounds.y), float2(u.bounds.x, u.bounds.w),\n"
         "        float2(u.bounds.z, u.bounds.y), float2(u.bounds.z, u.bounds.w), float2(u.bounds.x, u.bounds.w)\n"
         "    };\n"
         "    V o; o.pos = float4(p[vid], 0, 1); return o;\n"
         "}\n"
         "fragment float4 fs_rect(constant RectU &u [[buffer(0)]]) { return u.color; }\n";
    id<MTLLibrary> lib = compile_src(dev, src, "Test 11");
    if (!lib) return false;

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:64 height:64 mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:td];

    NSError *err = nil;
    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_rect"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"fs_rect"];
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!pso) { fprintf(stderr, "[FAIL] Test 11: PSO nil\n"); return false; }

    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = rt;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLParallelRenderCommandEncoder> penc = [cb parallelRenderCommandEncoderWithDescriptor:rp];
    if (!penc) { fprintf(stderr, "[FAIL] Test 11: parallel encoder nil\n"); return false; }

    /* Create sub0, sub1, sub2 in order, then encode in REVERSE order (sub2, sub1, sub0). */
    id<MTLRenderCommandEncoder> sub0 = [penc renderCommandEncoder];
    id<MTLRenderCommandEncoder> sub1 = [penc renderCommandEncoder];
    id<MTLRenderCommandEncoder> sub2 = [penc renderCommandEncoder];
    if (!sub0 || !sub1 || !sub2) { fprintf(stderr, "[FAIL] Test 11: sub-encoder nil\n"); return false; }

    struct RectU { float bounds[4]; float color[4]; };
    /* In Metal NDC: y=+1 is top (row 0), y=-1 is bottom (row 63). */
    RectU u2 = { { -1.0f, -1.0f,  1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f, 1.0f } }; /* bottom half BLUE */
    RectU u1 = { { -1.0f, -1.0f,  0.0f, 1.0f }, { 0.0f, 1.0f, 0.0f, 1.0f } }; /* left half GREEN */
    RectU u0 = { { -1.0f, -1.0f,  1.0f, 1.0f }, { 1.0f, 0.0f, 0.0f, 1.0f } }; /* full RED */

    [sub2 setRenderPipelineState:pso];
    [sub2 setVertexBytes:&u2 length:sizeof(u2) atIndex:0];
    [sub2 setFragmentBytes:&u2 length:sizeof(u2) atIndex:0];
    [sub2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [sub2 endEncoding];

    [sub1 setRenderPipelineState:pso];
    [sub1 setVertexBytes:&u1 length:sizeof(u1) atIndex:0];
    [sub1 setFragmentBytes:&u1 length:sizeof(u1) atIndex:0];
    [sub1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [sub1 endEncoding];

    [sub0 setRenderPipelineState:pso];
    [sub0 setVertexBytes:&u0 length:sizeof(u0) atIndex:0];
    [sub0 setFragmentBytes:&u0 length:sizeof(u0) atIndex:0];
    [sub0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [sub0 endEncoding];

    [penc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    auto px = readback_tex(dev, q, rt, 4u);
    auto rgb_at = [&](NSUInteger x, NSUInteger y, uint8_t &r, uint8_t &g, uint8_t &b) {
        const size_t o = (y * 64u + x) * 4u;
        b = px[o + 0]; g = px[o + 1]; r = px[o + 2];
    };
    uint8_t rTL, gTL, bTL, rTR, gTR, bTR, rBL, gBL, bBL, rBR, gBR, bBR;
    rgb_at(16, 16, rTL, gTL, bTL); /* top-left: GREEN */
    rgb_at(48, 16, rTR, gTR, bTR); /* top-right: RED */
    rgb_at(16, 48, rBL, gBL, bBL); /* bottom-left: BLUE */
    rgb_at(48, 48, rBR, gBR, bBR); /* bottom-right: BLUE */
    if (rTL != 0 || gTL != 255 || bTL != 0 ||
        rTR != 255 || gTR != 0 || bTR != 0 ||
        rBL != 0 || gBL != 0 || bBL != 255 ||
        rBR != 0 || gBR != 0 || bBR != 255) {
        fprintf(stderr, "[FAIL] Test 11: TL(%u,%u,%u) TR(%u,%u,%u) BL(%u,%u,%u) BR(%u,%u,%u)\n",
                rTL, gTL, bTL, rTR, gTR, bTR, rBL, gBL, bBL, rBR, gBR, bBR);
        return false;
    }
    printf("[PASS] Test 11: ParallelRenderEncoder reverse-encoded -> TL=G TR=R BL=B BR=B\n");
    return true;
}

/* --------------------------------------------------------------------------
 * Test 12: Expanded Vertex Formats, Dynamic Stride, Render State & Formats
 * -------------------------------------------------------------------------- */
bool test_12_formats_and_render_state(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- Test 12: Expanded Vertex Formats, Dynamic Stride, Render State & Formats ---\n");
    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct VIn {\n"
         "    float2 pos [[attribute(0)]];\n"
         "    float4 cBGRA [[attribute(1)]];\n"
         "    float4 c1010102 [[attribute(2)]];\n"
         "};\n"
         "struct VOut { float4 pos [[position]]; float4 col; };\n"
         "vertex VOut vs_fmt(VIn in [[stage_in]]) {\n"
         "    VOut o;\n"
         "    o.pos = float4(in.pos * 2.0 - 1.0, 1.5, 1.0);\n" /* z=1.5 tests DepthClipModeClamp! */
         "    o.col = float4(in.cBGRA.r, in.cBGRA.g, in.c1010102.b, 1.0);\n"
         "    return o;\n"
         "}\n"
         "fragment float4 fs_fmt(VOut in [[stage_in]]) { return in.col; }\n"
         "vertex float4 vs_q(uint vid [[vertex_id]]) {\n"
         "    const float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
         "    return float4(p[vid], 0, 1);\n"
         "}\n"
         "fragment float4 fs_rg11b10() { return float4(0.5, 1.0, 2.0, 1.0); }\n"
         "fragment uint4 fs_u10() { return uint4(512u, 256u, 128u, 3u); }\n";
    id<MTLLibrary> lib = compile_src(dev, src, "Test 12");
    if (!lib) return false;

    /* Vertex record (stride=16 passed dynamically via attributeStride!):
     *   +0: ushort2 norm pos (0..65535 -> 0..1 -> NDC -1..1)
     *   +4: uchar4 norm BGRA { B=20, G=160, R=220, A=255 }
     *   +8: uint1010102 norm { R=0, G=0, B=1023 (1.0), A=3 }
     *  +12: pad 4 bytes */
    struct Vtx {
        uint16_t px, py;
        uint8_t b, g, r, a;
        uint32_t packed1010102;
        uint32_t pad;
    };
    static_assert(sizeof(Vtx) == 16u, "Vtx size");
    const uint32_t blue10 = (1023u << 20) | (3u << 30);
    Vtx verts[6] = {
        {     0,     0, 20, 160, 220, 255, blue10, 0 },
        { 65535,     0, 20, 160, 220, 255, blue10, 0 },
        {     0, 65535, 20, 160, 220, 255, blue10, 0 },
        { 65535,     0, 20, 160, 220, 255, blue10, 0 },
        { 65535, 65535, 20, 160, 220, 255, blue10, 0 },
        {     0, 65535, 20, 160, 220, 255, blue10, 0 },
    };
    id<MTLBuffer> vbuf = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];

    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    vd.attributes[0].format = MTLVertexFormatUShort2Normalized;
    vd.attributes[0].offset = 0;
    vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatUChar4Normalized_BGRA;
    vd.attributes[1].offset = 4;
    vd.attributes[1].bufferIndex = 0;
    vd.attributes[2].format = MTLVertexFormatUInt1010102Normalized;
    vd.attributes[2].offset = 8;
    vd.attributes[2].bufferIndex = 0;
    vd.layouts[0].stride = MTLBufferLayoutStrideDynamic;

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:64 height:64 mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:td];

    MTLTextureDescriptor *dsd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                   width:64 height:64 mipmapped:NO];
    dsd.storageMode = MTLStorageModePrivate;
    dsd.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> dsTex = [dev newTextureWithDescriptor:dsd];

    NSError *err = nil;
    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_fmt"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"fs_fmt"];
    rpd.vertexDescriptor = vd;
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    rpd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    rpd.alphaToCoverageEnabled = YES;
    id<MTLRenderPipelineState> psoFmt = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

    /* Also test rasterizationEnabled = NO PSO */
    MTLRenderPipelineDescriptor *rpdNoRast = [MTLRenderPipelineDescriptor new];
    rpdNoRast.vertexFunction = [lib newFunctionWithName:@"vs_q"];
    rpdNoRast.rasterizationEnabled = NO;
    rpdNoRast.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    rpdNoRast.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    rpdNoRast.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    id<MTLRenderPipelineState> psoNoRast = [dev newRenderPipelineStateWithDescriptor:rpdNoRast error:&err];
    if (!psoFmt || !psoNoRast) {
        fprintf(stderr, "[FAIL] Test 12a: PSO failed: %s\n", err ? err.localizedDescription.UTF8String : "(null)");
        return false;
    }

    /* Separate front/back stencil readMask/writeMask */
    MTLDepthStencilDescriptor *dsDesc = [MTLDepthStencilDescriptor new];
    dsDesc.depthCompareFunction = MTLCompareFunctionAlways;
    dsDesc.depthWriteEnabled = YES;
    dsDesc.frontFaceStencil.readMask = 0x0F;
    dsDesc.frontFaceStencil.writeMask = 0x33;
    dsDesc.backFaceStencil.readMask = 0xF0;
    dsDesc.backFaceStencil.writeMask = 0xCC;
    id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsDesc];

    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = rt;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    rp.depthAttachment.texture = dsTex;
    rp.depthAttachment.loadAction = MTLLoadActionClear;
    rp.depthAttachment.clearDepth = 1.0;
    rp.stencilAttachment.texture = dsTex;
    rp.stencilAttachment.loadAction = MTLLoadActionClear;

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc setDepthStencilState:dss];
    [enc setDepthClipMode:MTLDepthClipModeClamp];
    [enc setDepthBias:1.0f slopeScale:1.0f clamp:0.0f];
    [enc setTriangleFillMode:MTLTriangleFillModeFill];
    [enc setRenderPipelineState:psoFmt];
    [enc setVertexBuffer:vbuf offset:0 attributeStride:sizeof(Vtx) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    /* Exercise wireframe + rasterizationEnabled=NO without corrupting output */
    [enc setTriangleFillMode:MTLTriangleFillModeLines];
    [enc setRenderPipelineState:psoNoRast];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    auto px = readback_tex(dev, q, rt, 4u);
    const size_t off = (32u * 64u + 32u) * 4u;
    /* Expected R=220 (BGRA.r), G=160 (BGRA.g), B=255 (1010102.b) — rendered ONLY because Z=1.5 clamped! */
    if (!near_u8(px[off+2], 220, 3) || !near_u8(px[off+1], 160, 3) || !near_u8(px[off+0], 255, 3)) {
        fprintf(stderr, "[FAIL] Test 12a: RGB=(%u,%u,%u) expected ~(220,160,255)\n",
                px[off+2], px[off+1], px[off+0]);
        return false;
    }

    /* 12b: RG11B10Float + RGB10A2Uint + R8Unorm_sRGB render & clear */
    MTLTextureDescriptor *f11d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG11B10Float
                                                                                    width:32 height:32 mipmapped:NO];
    f11d.storageMode = MTLStorageModePrivate;
    f11d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> t11 = [dev newTextureWithDescriptor:f11d];

    MTLTextureDescriptor *u10d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGB10A2Uint
                                                                                    width:32 height:32 mipmapped:NO];
    u10d.storageMode = MTLStorageModePrivate;
    u10d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> tU10 = [dev newTextureWithDescriptor:u10d];

    MTLTextureDescriptor *r8sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm_sRGB
                                                                                    width:32 height:32 mipmapped:NO];
    r8sd.storageMode = MTLStorageModePrivate;
    r8sd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> tR8s = [dev newTextureWithDescriptor:r8sd];

    MTLRenderPipelineDescriptor *p11 = [MTLRenderPipelineDescriptor new];
    p11.vertexFunction = [lib newFunctionWithName:@"vs_q"];
    p11.fragmentFunction = [lib newFunctionWithName:@"fs_rg11b10"];
    p11.colorAttachments[0].pixelFormat = MTLPixelFormatRG11B10Float;
    id<MTLRenderPipelineState> pso11 = [dev newRenderPipelineStateWithDescriptor:p11 error:&err];

    MTLRenderPipelineDescriptor *pU10 = [MTLRenderPipelineDescriptor new];
    pU10.vertexFunction = [lib newFunctionWithName:@"vs_q"];
    pU10.fragmentFunction = [lib newFunctionWithName:@"fs_u10"];
    pU10.colorAttachments[0].pixelFormat = MTLPixelFormatRGB10A2Uint;
    id<MTLRenderPipelineState> psoU10 = [dev newRenderPipelineStateWithDescriptor:pU10 error:&err];
    if (!t11 || !tU10 || !tR8s || !pso11 || !psoU10) {
        fprintf(stderr, "[FAIL] Test 12b: secondary format texture/PSO failed: %s\n",
                err ? err.localizedDescription.UTF8String : "(null)");
        return false;
    }

    id<MTLCommandBuffer> cb2 = [q commandBuffer];
    MTLRenderPassDescriptor *rp11 = [MTLRenderPassDescriptor renderPassDescriptor];
    rp11.colorAttachments[0].texture = t11;
    rp11.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp11.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e11 = [cb2 renderCommandEncoderWithDescriptor:rp11];
    [e11 setRenderPipelineState:pso11];
    [e11 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e11 endEncoding];

    MTLRenderPassDescriptor *rpU10 = [MTLRenderPassDescriptor renderPassDescriptor];
    rpU10.colorAttachments[0].texture = tU10;
    rpU10.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpU10.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> eU10 = [cb2 renderCommandEncoderWithDescriptor:rpU10];
    [eU10 setRenderPipelineState:psoU10];
    [eU10 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [eU10 endEncoding];

    MTLRenderPassDescriptor *rpR8s = [MTLRenderPassDescriptor renderPassDescriptor];
    rpR8s.colorAttachments[0].texture = tR8s;
    rpR8s.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpR8s.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpR8s.colorAttachments[0].clearColor = MTLClearColorMake(0.214, 0, 0, 1);
    id<MTLRenderCommandEncoder> eR8s = [cb2 renderCommandEncoderWithDescriptor:rpR8s];
    [eR8s endEncoding];
    [cb2 commit];
    [cb2 waitUntilCompleted];

    auto b11 = readback_tex(dev, q, t11, 4u);
    auto bU10 = readback_tex(dev, q, tU10, 4u);
    auto bR8s = readback_tex(dev, q, tR8s, 1u);
    uint32_t w11 = 0u, wU10 = 0u;
    memcpy(&w11, b11.data() + (16u * 32u + 16u) * 4u, 4u);
    memcpy(&wU10, bU10.data() + (16u * 32u + 16u) * 4u, 4u);
    const uint8_t vR8s = bR8s[16u * 32u + 16u];
    const uint32_t uR = wU10 & 0x3FFu, uG = (wU10 >> 10) & 0x3FFu, uB = (wU10 >> 20) & 0x3FFu, uA = (wU10 >> 30) & 0x3u;
    /* RG11B10F(0.5, 1.0, 2.0): R=0x380, G=0x3C0, B=0x200 -> 0x200<<22 | 0x3C0<<11 | 0x380 = 0x801E0380 */
    if (w11 != 0x801E0380u || uR != 512u || uG != 256u || uB != 128u || uA != 3u || !near_u8(vR8s, 127, 3)) {
        fprintf(stderr, "[FAIL] Test 12b: RG11B10F=0x%08x (exp 0x801E0380) RGB10A2U=(%u,%u,%u,%u) R8s=%u\n",
                w11, uR, uG, uB, uA, vR8s);
        return false;
    }
    printf("[PASS] Test 12: vtx/dyn-stride/Z-clamp RGB=(%u,%u,%u) | RG11B10F=0x%08x RGB10A2U=(%u,%u,%u,%u) R8s=%u\n",
           px[off+2], px[off+1], px[off+0], w11, uR, uG, uB, uA, vR8s);
    return true;
}

/* --------------------------------------------------------------------------
 * Test 13: 200-Frame 2880x1800 BGRA8 + BGR10A2 IOSurface Compositing Stress
 * -------------------------------------------------------------------------- */
bool test_13_2880x1800_iosurface_stress(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- Test 13: 200-Frame 2880x1800 BGRA8 + BGR10A2 IOSurface Stress ---\n");
    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct V { float4 pos [[position]]; float2 uv; };\n"
         "struct LayerU { float4 rect; float4 tint; };\n"
         "vertex V vs_layer(uint vid [[vertex_id]], constant LayerU &u [[buffer(0)]]) {\n"
         "    const float2 p[6] = {\n"
         "        float2(u.rect.x, u.rect.y), float2(u.rect.z, u.rect.y), float2(u.rect.x, u.rect.w),\n"
         "        float2(u.rect.z, u.rect.y), float2(u.rect.z, u.rect.w), float2(u.rect.x, u.rect.w)\n"
         "    };\n"
         "    const float2 t[6] = {\n"
         "        float2(0,0), float2(1,0), float2(0,1),\n"
         "        float2(1,0), float2(1,1), float2(0,1)\n"
         "    };\n"
         "    V o; o.pos = float4(p[vid], 0, 1); o.uv = t[vid]; return o;\n"
         "}\n"
         "fragment float4 fs_layer(V in [[stage_in]],\n"
         "                         constant LayerU &u [[buffer(0)]],\n"
         "                         texture2d<float> tex [[texture(0)]]) {\n"
         "    constexpr sampler s(filter::linear, address::clamp_to_edge);\n"
         "    float4 c = tex.sample(s, in.uv);\n"
         "    return float4(c.rgb * u.tint.rgb, u.tint.a);\n"
         "}\n";
    id<MTLLibrary> lib = compile_src(dev, src, "Test 13");
    if (!lib) return false;

    const NSUInteger W = 2880u, H = 1800u;
    const NSUInteger bpr = ((W * 4u) + 255u) & ~255u;
    auto make_iosurf = [&](uint32_t fmt) -> IOSurfaceRef {
        NSDictionary *props = @{
            (id)kIOSurfaceWidth: @(W),
            (id)kIOSurfaceHeight: @(H),
            (id)kIOSurfaceBytesPerElement: @(4),
            (id)kIOSurfaceBytesPerRow: @(bpr),
            (id)kIOSurfaceAllocSize: @(bpr * H),
            (id)kIOSurfacePixelFormat: @(fmt),
        };
        return IOSurfaceCreate((__bridge CFDictionaryRef)props);
    };
    IOSurfaceRef surfBGRA = make_iosurf(fourcc('B', 'G', 'R', 'A'));
    IOSurfaceRef surf10   = make_iosurf(fourcc('l', '1', '0', 'r'));
    if (!surfBGRA || !surf10) {
        fprintf(stderr, "[FAIL] Test 13: IOSurfaceCreate failed\n");
        if (surfBGRA) CFRelease(surfBGRA);
        if (surf10) CFRelease(surf10);
        return false;
    }

    MTLTextureDescriptor *dBGRA = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                     width:W height:H mipmapped:NO];
    dBGRA.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> texBGRA = [dev newTextureWithDescriptor:dBGRA iosurface:surfBGRA plane:0];

    MTLTextureDescriptor *d10 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGR10A2Unorm
                                                                                   width:W height:H mipmapped:NO];
    d10.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> tex10 = [dev newTextureWithDescriptor:d10 iosurface:surf10 plane:0];

    /* 512x512 wallpaper/window layer source texture */
    MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:512 height:512 mipmapped:NO];
    sd.storageMode = MTLStorageModeShared;
    sd.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> layerTex = [dev newTextureWithDescriptor:sd];
    std::vector<uint8_t> lbytes(512u * 512u * 4u);
    for (size_t i = 0u; i < 512u * 512u; ++i) {
        lbytes[i * 4u + 0u] = 200u;
        lbytes[i * 4u + 1u] = 160u;
        lbytes[i * 4u + 2u] = 120u;
        lbytes[i * 4u + 3u] = 255u;
    }
    [layerTex replaceRegion:MTLRegionMake2D(0, 0, 512, 512) mipmapLevel:0 withBytes:lbytes.data() bytesPerRow:512u * 4u];

    auto make_pso = [&](MTLPixelFormat fmt) -> id<MTLRenderPipelineState> {
        NSError *e = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_layer"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_layer"];
        rpd.colorAttachments[0].pixelFormat = fmt;
        rpd.colorAttachments[0].blendingEnabled = YES;
        rpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        rpd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        rpd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        return [dev newRenderPipelineStateWithDescriptor:rpd error:&e];
    };
    id<MTLRenderPipelineState> psoBGRA = make_pso(MTLPixelFormatBGRA8Unorm);
    id<MTLRenderPipelineState> pso10   = make_pso(MTLPixelFormatBGR10A2Unorm);
    if (!texBGRA || !tex10 || !psoBGRA || !pso10) {
        fprintf(stderr, "[FAIL] Test 13: IOSurface texture/PSO failed\n");
        CFRelease(surfBGRA); CFRelease(surf10);
        return false;
    }

    struct LayerU { float rect[4]; float tint[4]; };
    const double rss0 = current_rss_mb();
    const double t0 = now_ms();
    constexpr int kFrames = 200;
    for (int f = 0; f < kFrames; ++f) {
        @autoreleasepool {
            const bool use10 = (f & 1) != 0;
            id<MTLTexture> dst = use10 ? tex10 : texBGRA;
            id<MTLRenderPipelineState> pso = use10 ? pso10 : psoBGRA;

            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = dst;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.15, 1.0);

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:layerTex atIndex:0];
            for (int l = 0; l < 4; ++l) {
                const float shift = static_cast<float>((f + l * 7) % 40) * 0.01f;
                LayerU u = {
                    { -0.9f + shift, -0.9f + shift * 0.5f, 0.9f - shift * 0.5f, 0.9f - shift * 0.25f },
                    { 1.0f, 0.9f, 0.85f, (l == 0) ? 1.0f : 0.45f }
                };
                [enc setVertexBytes:&u length:sizeof(u) atIndex:0];
                [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            }
            [enc endEncoding];
            if ([cb respondsToSelector:@selector(commitAndWaitUntilSubmitted)]) {
                [(id)cb commitAndWaitUntilSubmitted];
            } else {
                [cb commit];
            }
            [cb waitUntilCompleted];
        }
    }
    const double dt_ms = now_ms() - t0;
    const double rss1 = current_rss_mb();
    const double fps = static_cast<double>(kFrames) / (dt_ms / 1000.0);

    /* Verify non-zero rendered center pixel on BGRA8 IOSurface directly via IOSurfaceLock */
    IOSurfaceLock(surfBGRA, kIOSurfaceLockReadOnly, nullptr);
    const uint8_t *base = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(surfBGRA));
    const uint8_t *cp = base + (H / 2u) * bpr + (W / 2u) * 4u;
    const uint8_t cb_b = cp[0], cb_g = cp[1], cb_r = cp[2], cb_a = cp[3];
    IOSurfaceUnlock(surfBGRA, kIOSurfaceLockReadOnly, nullptr);

    CFRelease(surfBGRA);
    CFRelease(surf10);

    if (cb_r == 0u && cb_g == 0u && cb_b == 0u) {
        fprintf(stderr, "[FAIL] Test 13: 2880x1800 IOSurface center pixel is black!\n");
        return false;
    }
    if ((rss1 - rss0) > 256.0) {
        fprintf(stderr, "[FAIL] Test 13: RSS grew excessively: %.1f -> %.1f MiB (+%.1f MiB)\n",
                rss0, rss1, rss1 - rss0);
        return false;
    }
    printf("[PASS] Test 13: %d x 2880x1800 IOSurface (BGRA8+BGR10A2) in %.1fms (%.1f FPS) | "
           "center RGBA=(%u,%u,%u,%u) | RSS %.1f->%.1f MiB (delta %+.1f MiB)\n",
           kFrames, dt_ms, fps, cb_r, cb_g, cb_b, cb_a, rss0, rss1, rss1 - rss0);
    return true;
}

/* --------------------------------------------------------------------------
 * Test 14: MTLStorageModePrivate Direct getBytes: / replaceRegion:
 *          (RenderBox RBSurface::copyCGImageUsingDevice: — tiled sRGB, DCC
 *           RGBA16Float gradient, and small linear Private textures)
 * -------------------------------------------------------------------------- */
bool test_14_private_texture_cpu_transfer(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- Test 14: MTLStorageModePrivate getBytes:/replaceRegion: (RenderBox pattern) ---\n");
    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct V { float4 pos [[position]]; float2 uv; };\n"
         "vertex V vs_grad(uint vid [[vertex_id]]) {\n"
         "    const float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
         "    V o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
         "}\n"
         "fragment float4 fs_grad(V in [[stage_in]]) {\n"
         "    return float4(clamp(in.uv.x, 0.0f, 1.0f), clamp(in.uv.y, 0.0f, 1.0f), 0.25f, 1.0f);\n"
         "}\n";
    id<MTLLibrary> lib = compile_src(dev, src, "Test 14");
    if (!lib) return false;

    auto run_rt_case = [&](const char *label, MTLPixelFormat fmt, NSUInteger w, NSUInteger h, size_t bpe) -> bool {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                                      width:w height:h mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        if (!tex) {
            fprintf(stderr, "[FAIL] Test 14 (%s): texture creation failed\n", label);
            return false;
        }
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_grad"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_grad"];
        rpd.colorAttachments[0].pixelFormat = fmt;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!pso) {
            fprintf(stderr, "[FAIL] Test 14 (%s): PSO failed: %s\n",
                    label, err ? err.localizedDescription.UTF8String : "(null)");
            return false;
        }
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = tex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];

        const size_t bpr = static_cast<size_t>(w) * bpe;
        std::vector<uint8_t> direct(static_cast<size_t>(h) * bpr, 0u);
        [tex getBytes:direct.data() bytesPerRow:bpr fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];

        auto viaBlit = readback_tex(dev, q, tex, bpe);
        if (viaBlit.size() != direct.size()) {
            fprintf(stderr, "[FAIL] Test 14 (%s): readback size mismatch\n", label);
            return false;
        }
        size_t nonZero = 0u;
        size_t diffBytes = 0u;
        for (size_t i = 0u; i < direct.size(); ++i) {
            if (direct[i] != 0u) ++nonZero;
            if (direct[i] != viaBlit[i]) ++diffBytes;
        }
        if (nonZero == 0u || diffBytes != 0u) {
            fprintf(stderr, "[FAIL] Test 14 (%s): nonZero=%zu/%zu diffBytes=%zu\n",
                    label, nonZero, direct.size(), diffBytes);
            return false;
        }

        /* Also verify replaceRegion: -> getBytes: round-trip on MTLStorageModePrivate */
        std::vector<uint8_t> pat(static_cast<size_t>(h) * bpr);
        for (size_t i = 0u; i < pat.size(); ++i) {
            pat[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);
        }
        [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:pat.data() bytesPerRow:bpr];
        std::vector<uint8_t> roundtrip(static_cast<size_t>(h) * bpr, 0u);
        [tex getBytes:roundtrip.data() bytesPerRow:bpr fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
        if (memcmp(pat.data(), roundtrip.data(), pat.size()) != 0) {
            fprintf(stderr, "[FAIL] Test 14 (%s): replaceRegion->getBytes mismatch on Private texture\n", label);
            return false;
        }
        printf("  [OK] %s (%lux%lu bpe=%zu): direct==blit (diff=0, nonZero=%zu) + replaceRegion roundtrip OK\n",
               label, (unsigned long)w, (unsigned long)h, bpe, nonZero);
        return true;
    };

    if (!run_rt_case("tiled-BGRA8_sRGB-128", MTLPixelFormatBGRA8Unorm_sRGB, 128, 128, 4u)) return false;
    if (!run_rt_case("dcc-RGBA16Float-256",  MTLPixelFormatRGBA16Float,     256, 256, 8u)) return false;
    if (!run_rt_case("linear-BGRA8-16",      MTLPixelFormatBGRA8Unorm,       16,  16, 4u)) return false;

    printf("[PASS] Test 14: MTLStorageModePrivate direct getBytes:/replaceRegion: (tiled, DCC FP16, linear) verified\n");
    return true;
}

/* --------------------------------------------------------------------------
 * Test 15: RenderBox Squircle Pattern — Sparse MRT1-Only Compacted
 *          SPI_SHADER_COL_FORMAT + 0xFFFF Primitive Restart Triangle Strip +
 *          In-Pass RT-as-Texture Readback Hazard (without fb_fetch/barrier)
 * -------------------------------------------------------------------------- */
bool test_15_sparse_mrt1_prim_restart_inpass_read(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- Test 15: Sparse MRT1 + 0xFFFF Primitive Restart + In-Pass RT Readback ---\n");
    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct V { float4 pos [[position]]; half sign_h; half2 scale_h; };\n"
         "struct Out1 { half2 cov [[color(1)]]; };\n"
         "vertex V vs_pts(uint vid [[vertex_id]], const device float2 *pts [[buffer(0)]]) {\n"
         "    V o; o.pos = float4(pts[vid], 0.0f, 1.0f); o.sign_h = 1.0h; o.scale_h = half2(0.5h, -1.0h); return o;\n"
         "}\n"
         "fragment Out1 fs_mrt1_only(V in [[stage_in]], bool ff [[front_facing]]) {\n"
         "    /* Exercises interpolated 16-bit half varying (+1.0h/-1.0h) alongside sparse MRT1 export. */\n"
         "    half w = in.sign_h * (-in.scale_h.y) * in.scale_h.x;\n"
         "    Out1 o; o.cov = half2(0.0h, ff ? w : (w * 0.5h)); return o;\n"
         "}\n"
         "vertex V vs_quad(uint vid [[vertex_id]]) {\n"
         "    const float2 p[4] = { float2(-1,-1), float2(1,-1), float2(-1,1), float2(1,1) };\n"
         "    V o; o.pos = float4(p[vid], 0.0f, 1.0f); return o;\n"
         "}\n"
         "fragment half4 fs_copy_rt1(float4 pos [[position]], texture2d<half> rt1 [[texture(0)]]) {\n"
         "    half2 v = rt1.read(uint2(pos.xy)).xy;\n"
         "    return half4(v.y, v.y, 0.0h, v.y > 0.0h ? 1.0h : 0.0h);\n"
         "}\n";
    id<MTLLibrary> lib = compile_src(dev, src, "Test 15");
    if (!lib) return false;

    const NSUInteger W = 64, H = 64;
    MTLTextureDescriptor *td0 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                   width:W height:H mipmapped:NO];
    td0.storageMode = MTLStorageModePrivate;
    td0.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> rt0 = [dev newTextureWithDescriptor:td0];

    MTLTextureDescriptor *td1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG16Float
                                                                                   width:W height:H mipmapped:NO];
    td1.storageMode = MTLStorageModePrivate;
    td1.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> rt1 = [dev newTextureWithDescriptor:td1];
    if (!rt0 || !rt1) {
        fprintf(stderr, "[FAIL] Test 15: failed to allocate MRT0/MRT1 textures\n");
        return false;
    }

    NSError *err = nil;
    MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
    rpd1.vertexFunction = [lib newFunctionWithName:@"vs_pts"];
    rpd1.fragmentFunction = [lib newFunctionWithName:@"fs_mrt1_only"];
    rpd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
    rpd1.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
    rpd1.colorAttachments[1].pixelFormat = MTLPixelFormatRG16Float;
    rpd1.colorAttachments[1].writeMask = MTLColorWriteMaskGreen;
    rpd1.colorAttachments[1].blendingEnabled = YES;
    rpd1.colorAttachments[1].rgbBlendOperation = MTLBlendOperationAdd;
    rpd1.colorAttachments[1].sourceRGBBlendFactor = MTLBlendFactorOne;
    rpd1.colorAttachments[1].destinationRGBBlendFactor = MTLBlendFactorOne;
    rpd1.colorAttachments[1].alphaBlendOperation = MTLBlendOperationAdd;
    rpd1.colorAttachments[1].sourceAlphaBlendFactor = MTLBlendFactorOne;
    rpd1.colorAttachments[1].destinationAlphaBlendFactor = MTLBlendFactorOne;
    id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];
    if (!pso1) {
        fprintf(stderr, "[FAIL] Test 15: pso1 failed: %s\n", err ? err.localizedDescription.UTF8String : "(null)");
        return false;
    }

    MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
    rpd2.vertexFunction = [lib newFunctionWithName:@"vs_quad"];
    rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_copy_rt1"];
    rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
    rpd2.colorAttachments[1].pixelFormat = MTLPixelFormatRG16Float;
    rpd2.colorAttachments[1].writeMask = MTLColorWriteMaskNone;
    id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];
    if (!pso2) {
        fprintf(stderr, "[FAIL] Test 15: pso2 failed: %s\n", err ? err.localizedDescription.UTF8String : "(null)");
        return false;
    }

    /* Two disjoint quads in left [-0.8,-0.2] and right [+0.2,+0.8] separated by 0xFFFF restart.
     * Center x=0 MUST stay untouched (0.0); if primitive restart is disabled, a connecting
     * degenerate/bridging triangle cuts straight across center (32,32). */
    const float pts[8][2] = {
        { -0.8f, -0.5f }, { -0.2f, -0.5f }, { -0.8f,  0.5f }, { -0.2f,  0.5f },
        {  0.2f, -0.5f }, {  0.8f, -0.5f }, {  0.2f,  0.5f }, {  0.8f,  0.5f },
    };
    const uint16_t idx[9] = { 0, 1, 2, 3, 0xFFFFu, 4, 5, 6, 7 };
    id<MTLBuffer> vbuf = [dev newBufferWithBytes:pts length:sizeof(pts) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibuf = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];

    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = rt0;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    rp.colorAttachments[1].texture = rt1;
    rp.colorAttachments[1].loadAction = MTLLoadActionClear;
    rp.colorAttachments[1].storeAction = MTLStoreActionStore;
    rp.colorAttachments[1].clearColor = MTLClearColorMake(0, 0, 0, 0);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc setRenderPipelineState:pso1];
    [enc setVertexBuffer:vbuf offset:0 atIndex:0];
    /* Draw twice with additive blend to MRT1 G channel (0.5 + 0.5 or 0.25 + 0.25) */
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip
                    indexCount:9 indexType:MTLIndexTypeUInt16 indexBuffer:ibuf indexBufferOffset:0];
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip
                    indexCount:9 indexType:MTLIndexTypeUInt16 indexBuffer:ibuf indexBufferOffset:0];
    /* Same pass: sample active rt1 into rt0 WITHOUT fb_fetch or explicit textureBarrier */
    [enc setRenderPipelineState:pso2];
    [enc setFragmentTexture:rt1 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.error) {
        fprintf(stderr, "[FAIL] Test 15: CB error: %s\n", cb.error.localizedDescription.UTF8String);
        return false;
    }

    auto raw0 = readback_tex(dev, q, rt0, 8u);
    auto sample_r = [&](NSUInteger x, NSUInteger y) -> float {
        const _Float16 *p = reinterpret_cast<const _Float16 *>(raw0.data() + (y * W + x) * 8u);
        return static_cast<float>(p[0]);
    };
    const float leftVal   = sample_r(16, 32); /* inside left quad */
    const float midVal    = sample_r(32, 32); /* gap between quads — MUST be 0 (primitive restart!) */
    const float rightVal  = sample_r(48, 32); /* inside right quad */
    if (!(leftVal >= 0.49f) || !(rightVal >= 0.49f) || !(midVal < 0.01f)) {
        fprintf(stderr, "[FAIL] Test 15: left=%.3f mid=%.3f right=%.3f (expect >=0.5, 0.0, >=0.5)\n",
                leftVal, midVal, rightVal);
        return false;
    }
    printf("[PASS] Test 15: sparse MRT1 (compacted SPI_SHADER_COL_FORMAT) + 0xFFFF prim-restart + "
           "in-pass RT readback verified (left=%.2f mid=%.2f right=%.2f)\n",
           leftVal, midVal, rightVal);
    return true;
}

} // namespace

int main(void) {
    @autoreleasepool {
        printf("=== NinpiaMetal M7C WindowServer Offscreen Readiness Suite ===\n");
        print_gpu_diag("pre");
        const uint32_t kills0 = read_stat_u32("debug.ninpia_hang_stat", "kills=");
        const uint32_t nores0 = read_stat_u32("debug.ninpia_vm_diag", "bo_nores=");
        const uint32_t nomem0 = read_stat_u32("debug.ninpia_vm_diag", "bo_nomem=");

        NSString *bpath = resolve_bundle_path();
        NSBundle *bundle = [NSBundle bundleWithPath:bpath];
        NSError *berr = nil;
        if (!bundle || ![bundle loadAndReturnError:&berr]) {
            fprintf(stderr, "[FAIL] Could not load bundle %s: %s\n",
                    bpath.UTF8String, berr ? berr.localizedDescription.UTF8String : "(null)");
            return 1;
        }
        Class devCls = [bundle classNamed:@"NinpiaMTLDevice"];
        if (!devCls) {
            fprintf(stderr, "[FAIL] NinpiaMTLDevice class missing from bundle\n");
            return 1;
        }

        io_service_t accel = IOServiceGetMatchingService(kIOMainPortDefault,
                                                         IOServiceMatching("IOAccelerator"));
        if (accel == IO_OBJECT_NULL) {
            fprintf(stderr, "[FAIL] No IOAccelerator service found\n");
            return 1;
        }

        id<MTLDevice> dev = create_standalone_device(devCls, accel);
        if (!dev) {
            IOObjectRelease(accel);
            fprintf(stderr, "[FAIL] Failed to create NinpiaMTLDevice\n");
            return 1;
        }
        printf("Device: %s (class=%s)\n",
               dev.name.UTF8String, NSStringFromClass([dev class]).UTF8String);

        id<MTLCommandQueue> q = [dev newCommandQueue];
        int fails = 0;
        if (!test_1_compositor_cache(devCls, accel))        ++fails;
        if (!test_2_mrt_fbfetch_pws(dev, q))                ++fails;
        if (!test_3_ps_image_store(dev, q))                 ++fails;
        if (!test_4_name_link_point_coord(dev, q))          ++fails;
        if (!test_5_a8unorm_render_blend_sample(dev, q))    ++fails;
        if (!test_6_texture_swizzle(dev, q))                ++fails;
        if (!test_7_buffer_textures_shadow(dev, q))         ++fails;
        if (!test_8_dual_source_blend(dev, q))              ++fails;
        if (!test_9_dynamic_sampler_lod(dev, q))            ++fails;
        if (!test_10_dcc_srgb_view(dev, q))                 ++fails;
        if (!test_11_parallel_render_encoder(dev, q))       ++fails;
        if (!test_12_formats_and_render_state(dev, q))      ++fails;
        if (!test_13_2880x1800_iosurface_stress(dev, q))    ++fails;
        if (!test_14_private_texture_cpu_transfer(dev, q))  ++fails;
        if (!test_15_sparse_mrt1_prim_restart_inpass_read(dev, q)) ++fails;
        if (!check_zero_vulkan_loaded())                    ++fails;

        IOObjectRelease(accel);

        print_gpu_diag("post");
        const uint32_t kills1 = read_stat_u32("debug.ninpia_hang_stat", "kills=");
        const uint32_t nores1 = read_stat_u32("debug.ninpia_vm_diag", "bo_nores=");
        const uint32_t nomem1 = read_stat_u32("debug.ninpia_vm_diag", "bo_nomem=");
        const uint32_t fault1 = read_stat_u32("debug.ninpia_gcfault_stat", "STATUS ");

        if (kills1 != kills0) {
            fprintf(stderr, "[FAIL] GPU hang kills increased: %u -> %u\n", kills0, kills1);
            ++fails;
        }
        if (fault1 != 0u) {
            fprintf(stderr, "[FAIL] GC VM fault STATUS=0x%08x\n", fault1);
            ++fails;
        }
        if (nores1 != nores0 || nomem1 != nomem0) {
            fprintf(stderr, "[FAIL] VM pressure delta: bo_nores %u->%u bo_nomem %u->%u\n",
                    nores0, nores1, nomem0, nomem1);
            ++fails;
        }

        if (fails == 0) {
            printf("\nSTATUS: ALL 15 M7C WINDOWSERVER READINESS TESTS PASSED (ZERO VULKAN / ZERO HANGS / ZERO FAULTS)\n");
            return 0;
        }
        fprintf(stderr, "\nSTATUS: %d M7C TEST(S) FAILED\n", fails);
        return 1;
    }
}
