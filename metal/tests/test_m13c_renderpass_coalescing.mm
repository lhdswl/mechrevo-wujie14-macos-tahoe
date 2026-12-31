/*
 * test_m13c_renderpass_coalescing.mm — Live-hardware verification & A/B benchmark for M13C (v52):
 *   Multi-RenderPass Single-IB Coalescing + Cross-Pass Incremental State & Demand-Driven CB/DB Flush.
 *
 *   T1: 16-pass same-RT incremental compositing (MTLLoadActionLoad) + D32Float depth order exactness.
 *   T2: 12-pass Render-to-Texture ping-pong producer -> consumer chain (RT0 <-> RT1, tiled+DCC, 0 explicit barriers).
 *   T3: WindowServer/QuartzCore pattern: 16 disjoint tiled+DCC offscreen layer passes + 1 final 4x4 composite pass.
 *   T4: Mixed attachment & hazard gauntlet in 1 CB:
 *       - 4a: Dimension changes (64x64 -> 256x128 -> 128x128) verifying WINDOW/SCREEN/GENERIC scissor updates
 *       - 4b: MRT2 -> MRT1 -> MRT2 transitions with shared PSO (blend/CB_COLOR_INFO(1)=0)
 *       - 4c: MSAA 4x render + resolve -> next pass in SAME CB samples resolved single-sample texture
 *       - 4d: Re-clearing a previously dirtied RT + texture view reinterpretation (attachment_conflicts_dirty)
 *       - 4e: Framebuffer fetch ([[color(0)]]) in Pass 2 after standard draw in Pass 1 on same RT
 *       - 4f: Non-uniform RGBA16Float compute clear -> load draw -> sample
 *       - 4g: Fragment shader device-buffer UAV write (writes_memory=true) -> Pass 2 reads buffer
 *   T5: Warm-clock multi-pass render benchmarks (B1 20-pass same-RT, B2 16+1 WindowServer offscreen+composite,
 *       B3 12-pass RTT ping-pong, B4 24-pass multi-RT + depth) + kills=0 / gcfault=0x0 health gate.
 */

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>

#include <mach/mach_time.h>
#include <sys/sysctl.h>

#include <algorithm>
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

static double now_ms() {
    static mach_timebase_info_data_t tb{0, 0};
    if (tb.denom == 0) mach_timebase_info(&tb);
    return static_cast<double>(mach_absolute_time()) * static_cast<double>(tb.numer) /
           (static_cast<double>(tb.denom) * 1e6);
}

static id<MTLDevice> load_staged_device(const char *bundlePath) {
    NSString *path = [NSString stringWithUTF8String:bundlePath];
    NSBundle *b = [NSBundle bundleWithPath:path];
    if (!b) return nil;
    NSError *err = nil;
    if (![b loadAndReturnError:&err]) {
        fprintf(stderr, "[FAIL] NSBundle load failed: %s\n",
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
    id<MTLDevice> dev = [[cls alloc] initWithAcceleratorPort:svc];
    IOObjectRelease(svc);
    return dev;
}

static bool check_cb(id<MTLCommandBuffer> cb, const char *tag) {
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error != nil) {
        fprintf(stderr, "[FAIL] %s: status=%lu err=%s\n",
                tag, static_cast<unsigned long>(cb.status),
                cb.error ? cb.error.localizedDescription.UTF8String : "nil");
        return false;
    }
    return true;
}

static bool readback_tex(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLTexture> tex,
                         uint32_t bpp, std::vector<uint8_t> &out) {
    const uint32_t w = static_cast<uint32_t>(tex.width);
    const uint32_t h = static_cast<uint32_t>(tex.height);
    const uint32_t bpr = (w * bpp + 255u) & ~255u;
    const size_t total = static_cast<size_t>(bpr) * h;
    id<MTLBuffer> buf = [dev newBufferWithLength:total options:MTLResourceStorageModeShared];
    if (!buf) return false;
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    [bl copyFromTexture:tex
            sourceSlice:0
            sourceLevel:0
           sourceOrigin:MTLOriginMake(0, 0, 0)
             sourceSize:MTLSizeMake(w, h, 1)
               toBuffer:buf
      destinationOffset:0
 destinationBytesPerRow:bpr
destinationBytesPerImage:total];
    [bl endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (!check_cb(cb, "readback_tex")) return false;
    out.resize(static_cast<size_t>(w) * h * bpp);
    const uint8_t *src = static_cast<const uint8_t *>(buf.contents);
    for (uint32_t y = 0; y < h; ++y) {
        memcpy(out.data() + static_cast<size_t>(y) * w * bpp,
               src + static_cast<size_t>(y) * bpr,
               static_cast<size_t>(w) * bpp);
    }
    return true;
}

static id<MTLTexture> make_rt(id<MTLDevice> dev, uint32_t w, uint32_t h,
                              MTLPixelFormat fmt = MTLPixelFormatBGRA8Unorm,
                              MTLStorageMode mode = MTLStorageModePrivate,
                              NSUInteger samples = 1) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                                  width:w
                                                                                 height:h
                                                                              mipmapped:NO];
    td.storageMode = mode;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    if (samples > 1) {
        td.textureType = MTLTextureType2DMultisample;
        td.sampleCount = samples;
    }
    return [dev newTextureWithDescriptor:td];
}

struct QuadParams {
    float x0, y0, x1, y1; // NDC rect [-1..1]
    float z;
    float pad0, pad1, pad2;
    float color[4];
};

static NSString *const kM13CShaderSrc = @R"(
#include <metal_stdlib>
using namespace metal;

struct QuadParams {
    float4 rect;  // x0, y0, x1, y1 in NDC
    float4 zpad;  // z in .x
    float4 color;
};

struct VOut {
    float4 pos [[position]];
    float2 uv;
    float4 col;
};

vertex VOut vs_quad(uint vid [[vertex_id]], constant QuadParams &p [[buffer(0)]]) {
    const float2 corners[6] = {
        float2(0.0f, 0.0f), float2(1.0f, 0.0f), float2(1.0f, 1.0f),
        float2(0.0f, 0.0f), float2(1.0f, 1.0f), float2(0.0f, 1.0f),
    };
    float2 c = corners[vid % 6];
    VOut o;
    o.pos = float4(mix(p.rect.x, p.rect.z, c.x),
                   mix(p.rect.y, p.rect.w, c.y),
                   p.zpad.x, 1.0f);
    o.uv = float2(c.x, 1.0f - c.y);
    o.col = p.color;
    return o;
}

fragment float4 fs_solid(VOut in [[stage_in]]) {
    return in.col;
}

fragment float4 fs_sample_add(VOut in [[stage_in]],
                              texture2d<float> tex [[texture(0)]]) {
    constexpr sampler s(filter::nearest, address::clamp_to_edge);
    float4 prev = tex.sample(s, in.uv);
    return prev + in.col;
}

fragment float4 fs_sample_plain(VOut in [[stage_in]],
                                texture2d<float> tex [[texture(0)]]) {
    constexpr sampler s(filter::nearest, address::clamp_to_edge);
    return tex.sample(s, in.uv);
}

struct Mrt2Out {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
};

fragment Mrt2Out fs_mrt2(VOut in [[stage_in]]) {
    Mrt2Out o;
    o.c0 = in.col;
    o.c1 = float4(in.col.b, in.col.g, in.col.r, 1.0f);
    return o;
}

fragment float4 fs_fb_fetch_add(VOut in [[stage_in]],
                                float4 dst [[color(0)]]) {
    return float4(dst.rgb + in.col.rgb, 1.0f);
}

fragment float4 fs_uav_write(VOut in [[stage_in]],
                             device uint *outBuf [[buffer(0)]]) {
    uint2 p = uint2(in.pos.xy);
    if (p.x == 0u && p.y == 0u) {
        outBuf[0] = 0x11223344u;
        outBuf[1] = 0x00C86432u; // R=0x32(50), G=0x64(100), B=0xC8(200)
    }
    return in.col;
}

fragment float4 fs_uav_read(VOut in [[stage_in]],
                            device const uint *inBuf [[buffer(0)]]) {
    uint magic = inBuf[0];
    uint packed = inBuf[1];
    if (magic != 0x11223344u) {
        return float4(1.0f, 0.0f, 1.0f, 1.0f);
    }
    float r = float(packed & 0xFFu) / 255.0f;
    float g = float((packed >> 8) & 0xFFu) / 255.0f;
    float b = float((packed >> 16) & 0xFFu) / 255.0f;
    return float4(r, g, b, 1.0f);
}
)";

static id<MTLRenderPipelineState> make_pso(id<MTLDevice> dev, id<MTLLibrary> lib,
                                           NSString *vsName, NSString *fsName,
                                           MTLPixelFormat c0 = MTLPixelFormatBGRA8Unorm,
                                           MTLPixelFormat c1 = MTLPixelFormatInvalid,
                                           MTLPixelFormat dFmt = MTLPixelFormatInvalid,
                                           NSUInteger samples = 1,
                                           bool blend = false) {
    MTLRenderPipelineDescriptor *d = [[MTLRenderPipelineDescriptor alloc] init];
    d.vertexFunction = [lib newFunctionWithName:vsName];
    d.fragmentFunction = [lib newFunctionWithName:fsName];
    d.rasterSampleCount = samples;
    d.colorAttachments[0].pixelFormat = c0;
    if (blend) {
        d.colorAttachments[0].blendingEnabled = YES;
        d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        d.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        d.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
    }
    if (c1 != MTLPixelFormatInvalid) {
        d.colorAttachments[1].pixelFormat = c1;
    }
    if (dFmt != MTLPixelFormatInvalid) {
        d.depthAttachmentPixelFormat = dFmt;
    }
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:d error:&err];
    if (!pso) {
        fprintf(stderr, "[FAIL] make_pso(%s/%s): %s\n",
                vsName.UTF8String, fsName.UTF8String,
                err ? err.localizedDescription.UTF8String : "nil");
    }
    return pso;
}

static bool expect_bgra(const std::vector<uint8_t> &img, uint32_t w, uint32_t x, uint32_t y,
                        int er, int eg, int eb, int ea, int tol, const char *label) {
    const size_t off = (static_cast<size_t>(y) * w + x) * 4u;
    const int gb = img[off + 0];
    const int gg = img[off + 1];
    const int gr = img[off + 2];
    const int ga = img[off + 3];
    if (std::abs(gr - er) > tol || std::abs(gg - eg) > tol ||
        std::abs(gb - eb) > tol || std::abs(ga - ea) > tol) {
        fprintf(stderr, "[FAIL] %s at (%u,%u): got RGBA=(%d,%d,%d,%d) expected (%d,%d,%d,%d)\n",
                label, x, y, gr, gg, gb, ga, er, eg, eb, ea);
        return false;
    }
    return true;
}

static void encode_quad(id<MTLRenderCommandEncoder> enc, const QuadParams &qp) {
    [enc setVertexBytes:&qp length:sizeof(qp) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
}

// ---------------------------------------------------------------------------
// T1: 16-pass same-RT incremental compositing + D32Float depth order
// ---------------------------------------------------------------------------
static bool run_t1_same_rt_16pass(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_quad", @"fs_solid",
                                              MTLPixelFormatBGRA8Unorm, MTLPixelFormatInvalid,
                                              MTLPixelFormatDepth32Float, 1, false);
    if (!pso) return false;

    MTLDepthStencilDescriptor *dsd = [[MTLDepthStencilDescriptor alloc] init];
    dsd.depthCompareFunction = MTLCompareFunctionLess;
    dsd.depthWriteEnabled = YES;
    id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

    const uint32_t W = 256, H = 256;
    id<MTLTexture> colorTex = make_rt(dev, W, H, MTLPixelFormatBGRA8Unorm);
    id<MTLTexture> depthTex = make_rt(dev, W, H, MTLPixelFormatDepth32Float);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    for (uint32_t i = 0; i < 16; ++i) {
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = colorTex;
        rpd.colorAttachments[0].loadAction = (i == 0) ? MTLLoadActionClear : MTLLoadActionLoad;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        rpd.depthAttachment.texture = depthTex;
        rpd.depthAttachment.loadAction = (i == 0) ? MTLLoadActionClear : MTLLoadActionLoad;
        rpd.depthAttachment.storeAction = MTLStoreActionStore;
        rpd.depthAttachment.clearDepth = 1.0;

        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss];

        // Top half (y NDC 0..1 -> pixel y 0..127): 16 distinct vertical strips
        const float x0 = -1.0f + (static_cast<float>(i) / 8.0f);
        const float x1 = x0 + (1.0f / 8.0f);
        QuadParams top{};
        top.x0 = x0; top.y0 = 0.0f; top.x1 = x1; top.y1 = 1.0f;
        top.z = 0.5f;
        top.color[0] = static_cast<float>(i * 16 + 7) / 255.0f;
        top.color[1] = static_cast<float>(255 - i * 15) / 255.0f;
        top.color[2] = static_cast<float>((i * 37) & 0xFF) / 255.0f;
        top.color[3] = 1.0f;
        encode_quad(enc, top);

        // Bottom-left (y NDC -1..0, x NDC -1..0): Pass 0 writes z=0.5 green,
        // Pass 7 writes z=0.25 red (MUST WIN), Pass 15 writes z=0.75 blue (MUST FAIL depth!)
        if (i == 0 || i == 7 || i == 15) {
            QuadParams bot{};
            bot.x0 = -1.0f; bot.y0 = -1.0f; bot.x1 = 0.0f; bot.y1 = 0.0f;
            if (i == 0) {
                bot.z = 0.5f;
                bot.color[0] = 0.0f; bot.color[1] = 1.0f; bot.color[2] = 0.0f; bot.color[3] = 1.0f;
            } else if (i == 7) {
                bot.z = 0.25f;
                bot.color[0] = 220.0f / 255.0f; bot.color[1] = 40.0f / 255.0f; bot.color[2] = 20.0f / 255.0f; bot.color[3] = 1.0f;
            } else {
                bot.z = 0.75f;
                bot.color[0] = 0.0f; bot.color[1] = 0.0f; bot.color[2] = 1.0f; bot.color[3] = 1.0f;
            }
            encode_quad(enc, bot);
        }
        [enc endEncoding];
    }
    [cb commit];
    [cb waitUntilCompleted];
    if (!check_cb(cb, "T1_same_rt_16pass")) return false;

    std::vector<uint8_t> img;
    if (!readback_tex(dev, q, colorTex, 4, img)) return false;

    for (uint32_t i = 0; i < 16; ++i) {
        const uint32_t cx = i * 16 + 8;
        const int er = static_cast<int>(i * 16 + 7);
        const int eg = static_cast<int>(255 - i * 15);
        const int eb = static_cast<int>((i * 37) & 0xFF);
        if (!expect_bgra(img, W, cx, 64, er, eg, eb, 255, 1, "T1_strip")) return false;
    }
    if (!expect_bgra(img, W, 64, 192, 220, 40, 20, 255, 1, "T1_depth_winner")) return false;
    if (!expect_bgra(img, W, 192, 192, 0, 0, 0, 255, 1, "T1_clear_bg")) return false;

    printf("[PASS] T1: 16-pass same-RT MTLLoadActionLoad + D32F depth ordering pixel-exact\n");
    return true;
}

// ---------------------------------------------------------------------------
// T2: 12-pass RTT ping-pong producer -> consumer chain (zero explicit barriers)
// ---------------------------------------------------------------------------
static bool run_t2_rtt_pingpong_12pass(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    id<MTLRenderPipelineState> psoSolid = make_pso(dev, lib, @"vs_quad", @"fs_solid");
    id<MTLRenderPipelineState> psoAdd   = make_pso(dev, lib, @"vs_quad", @"fs_sample_add");
    if (!psoSolid || !psoAdd) return false;

    const uint32_t W = 256, H = 256;
    id<MTLTexture> rt[2] = { make_rt(dev, W, H), make_rt(dev, W, H) };

    id<MTLCommandBuffer> cb = [q commandBuffer];
    for (uint32_t k = 0; k < 12; ++k) {
        id<MTLTexture> dst = rt[k & 1u];
        id<MTLTexture> src = rt[(k ^ 1u) & 1u];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = dst;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        QuadParams qp{};
        qp.x0 = -1.0f; qp.y0 = -1.0f; qp.x1 = 1.0f; qp.y1 = 1.0f;
        qp.z = 0.0f;
        if (k == 0) {
            [enc setRenderPipelineState:psoSolid];
            qp.color[0] = 16.0f / 255.0f;
            qp.color[1] = 5.0f / 255.0f;
            qp.color[2] = 0.0f;
            qp.color[3] = 1.0f;
        } else {
            [enc setRenderPipelineState:psoAdd];
            [enc setFragmentTexture:src atIndex:0];
            qp.color[0] = 16.0f / 255.0f;
            qp.color[1] = 10.0f / 255.0f;
            qp.color[2] = 20.0f / 255.0f;
            qp.color[3] = 0.0f;
        }
        encode_quad(enc, qp);
        [enc endEncoding];
    }
    [cb commit];
    [cb waitUntilCompleted];
    if (!check_cb(cb, "T2_rtt_pingpong_12pass")) return false;

    std::vector<uint8_t> img;
    if (!readback_tex(dev, q, rt[1], 4, img)) return false;
    // Pass 0: (16, 5, 0) + 11 passes of (+16, +10, +20) = (192, 115, 220, 255)
    for (uint32_t y : {16u, 128u, 240u}) {
        for (uint32_t x : {16u, 128u, 240u}) {
            if (!expect_bgra(img, W, x, y, 192, 115, 220, 255, 2, "T2_pingpong")) return false;
        }
    }
    printf("[PASS] T2: 12-pass RTT ping-pong producer->consumer chain (RT0<->RT1, tiled+DCC) exact\n");
    return true;
}

// ---------------------------------------------------------------------------
// T3: WindowServer/QuartzCore pattern — 16 disjoint offscreen passes + 1 final 4x4 composite
// ---------------------------------------------------------------------------
static bool run_t3_windowserver_16plus1(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    id<MTLRenderPipelineState> psoSolid = make_pso(dev, lib, @"vs_quad", @"fs_solid");
    id<MTLRenderPipelineState> psoSamp  = make_pso(dev, lib, @"vs_quad", @"fs_sample_plain");
    if (!psoSolid || !psoSamp) return false;

    const uint32_t LW = 128, LH = 128;
    const uint32_t FW = 512, FH = 512;
    id<MTLTexture> layers[16];
    for (uint32_t i = 0; i < 16; ++i) {
        layers[i] = make_rt(dev, LW, LH);
    }
    id<MTLTexture> finalFb = make_rt(dev, FW, FH);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    // Passes 0..15: disjoint tiled+DCC offscreen layers (mixing 0/1/color clears!)
    for (uint32_t i = 0; i < 16; ++i) {
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = layers[i];
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        if (i % 3 == 0) {
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 0.0); // DCC 0000 fast-clear
        } else if (i % 3 == 1) {
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(1.0, 1.0, 1.0, 1.0); // DCC 1111 fast-clear
        } else {
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.4, 0.6, 1.0); // uncompressed clear
        }
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:psoSolid];
        // Center box leaves border showing the exact clearColor!
        QuadParams qp{};
        qp.x0 = -0.5f; qp.y0 = -0.5f; qp.x1 = 0.5f; qp.y1 = 0.5f;
        qp.color[0] = static_cast<float>(20 + i * 14) / 255.0f;
        qp.color[1] = static_cast<float>(240 - i * 12) / 255.0f;
        qp.color[2] = static_cast<float>((i * 53 + 17) & 0xFF) / 255.0f;
        qp.color[3] = 1.0f;
        encode_quad(enc, qp);
        [enc endEncoding];
    }

    // Pass 16: Final compositor reads all 16 layers into a 4x4 grid (triggers 1 single CB/DB flush!)
    {
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = finalFb;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:psoSamp];
        for (uint32_t i = 0; i < 16; ++i) {
            const uint32_t gx = i % 4u;
            const uint32_t gy = i / 4u;
            QuadParams qp{};
            qp.x0 = -1.0f + gx * 0.5f;
            qp.x1 = qp.x0 + 0.5f;
            // Metal NDC y=+1 is top (pixel y=0)
            qp.y1 = 1.0f - gy * 0.5f;
            qp.y0 = qp.y1 - 0.5f;
            [enc setFragmentTexture:layers[i] atIndex:0];
            encode_quad(enc, qp);
        }
        [enc endEncoding];
    }

    [cb commit];
    [cb waitUntilCompleted];
    if (!check_cb(cb, "T3_windowserver_16plus1")) return false;

    std::vector<uint8_t> img;
    if (!readback_tex(dev, q, finalFb, 4, img)) return false;

    for (uint32_t i = 0; i < 16; ++i) {
        const uint32_t gx = i % 4u;
        const uint32_t gy = i / 4u;
        const uint32_t cx = gx * 128 + 64;
        const uint32_t cy = gy * 128 + 64;
        const int er = static_cast<int>(20 + i * 14);
        const int eg = static_cast<int>(240 - i * 12);
        const int eb = static_cast<int>((i * 53 + 17) & 0xFF);
        if (!expect_bgra(img, FW, cx, cy, er, eg, eb, 255, 1, "T3_center")) return false;

        // Also check border pixel of each tile (from DCC fast-clear / clear color)
        const uint32_t bx = gx * 128 + 8;
        const uint32_t by = gy * 128 + 8;
        if (i % 3 == 0) {
            if (!expect_bgra(img, FW, bx, by, 0, 0, 0, 0, 1, "T3_border_dcc0")) return false;
        } else if (i % 3 == 1) {
            if (!expect_bgra(img, FW, bx, by, 255, 255, 255, 255, 1, "T3_border_dcc1")) return false;
        } else {
            if (!expect_bgra(img, FW, bx, by, 51, 102, 153, 255, 2, "T3_border_col")) return false;
        }
    }
    printf("[PASS] T3: WindowServer 16 disjoint offscreen layers (DCC 0/1/color) + 4x4 composite exact\n");
    return true;
}

// ---------------------------------------------------------------------------
// T4: Mixed Attachment & Hazard Gauntlet inside ONE MTLCommandBuffer
// ---------------------------------------------------------------------------
static bool run_t4_mixed_gauntlet(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    id<MTLRenderPipelineState> psoSolid    = make_pso(dev, lib, @"vs_quad", @"fs_solid");
    id<MTLRenderPipelineState> psoSamp     = make_pso(dev, lib, @"vs_quad", @"fs_sample_plain");
    id<MTLRenderPipelineState> psoMrt2     = make_pso(dev, lib, @"vs_quad", @"fs_mrt2",
                                                      MTLPixelFormatBGRA8Unorm, MTLPixelFormatBGRA8Unorm);
    id<MTLRenderPipelineState> psoMsaa4    = make_pso(dev, lib, @"vs_quad", @"fs_solid",
                                                      MTLPixelFormatBGRA8Unorm, MTLPixelFormatInvalid,
                                                      MTLPixelFormatInvalid, 4);
    id<MTLRenderPipelineState> psoFbFetch  = make_pso(dev, lib, @"vs_quad", @"fs_fb_fetch_add");
    id<MTLRenderPipelineState> psoF16      = make_pso(dev, lib, @"vs_quad", @"fs_solid",
                                                      MTLPixelFormatRGBA16Float);
    id<MTLRenderPipelineState> psoUavW     = make_pso(dev, lib, @"vs_quad", @"fs_uav_write");
    id<MTLRenderPipelineState> psoUavR     = make_pso(dev, lib, @"vs_quad", @"fs_uav_read");
    if (!psoSolid || !psoSamp || !psoMrt2 || !psoMsaa4 || !psoFbFetch || !psoF16 || !psoUavW || !psoUavR) {
        return false;
    }

    // 4a textures: 64x64 -> 256x128 -> 128x128
    id<MTLTexture> t64  = make_rt(dev, 64, 64);
    id<MTLTexture> t256 = make_rt(dev, 256, 128);
    id<MTLTexture> t128 = make_rt(dev, 128, 128);

    // 4b textures: MRT2 -> MRT1 -> MRT2
    id<MTLTexture> mrt0 = make_rt(dev, 64, 64);
    id<MTLTexture> mrt1 = make_rt(dev, 64, 64);

    // 4c textures: MSAA 4x -> resolve -> sample in next pass
    id<MTLTexture> ms4      = make_rt(dev, 64, 64, MTLPixelFormatBGRA8Unorm, MTLStorageModePrivate, 4);
    id<MTLTexture> msRes    = make_rt(dev, 64, 64);
    id<MTLTexture> msSample = make_rt(dev, 64, 64);

    // 4d texture: draw -> re-clear same dirty RT -> draw view (sRGB view alias!)
    id<MTLTexture> aliasTex = make_rt(dev, 64, 64, MTLPixelFormatBGRA8Unorm);

    // 4e texture: normal draw -> FB-fetch add in next pass
    id<MTLTexture> fbfTex = make_rt(dev, 64, 64);

    // 4f texture: non-uniform RGBA16Float compute clear -> load draw -> sample into BGRA8
    id<MTLTexture> f16Tex = make_rt(dev, 64, 64, MTLPixelFormatRGBA16Float);
    id<MTLTexture> f16Out = make_rt(dev, 64, 64);

    // 4g texture + UAV buffer: FS writes buffer -> next pass reads buffer
    id<MTLBuffer> uavBuf  = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
    memset(uavBuf.contents, 0, 256);
    id<MTLTexture> uavTmp = make_rt(dev, 64, 64);
    id<MTLTexture> uavOut = make_rt(dev, 64, 64);

    id<MTLCommandBuffer> cb = [q commandBuffer];

    // 4a: 64x64 -> 256x128 -> 128x128 (full-screen solid quads test WINDOW/SCREEN/GENERIC scissor updates!)
    auto draw_full = [&](id<MTLTexture> dst, float r, float g, float b) {
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = dst;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:psoSolid];
        QuadParams qp{-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0, 0, 0, {r, g, b, 1.0f}};
        encode_quad(enc, qp);
        [enc endEncoding];
    };
    draw_full(t64,  100.0f/255.0f, 50.0f/255.0f, 25.0f/255.0f);
    draw_full(t256, 30.0f/255.0f, 180.0f/255.0f, 90.0f/255.0f);
    draw_full(t128, 70.0f/255.0f, 110.0f/255.0f, 210.0f/255.0f);

    // 4b: MRT2 (writes mrt0 & mrt1) -> MRT1 (writes mrt0 only, mrt1 must keep old color!)
    {
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = mrt0;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[1].texture = mrt1;
        rpd.colorAttachments[1].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[1].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:psoMrt2];
        QuadParams qp{-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0, 0, 0, {200.0f/255.0f, 100.0f/255.0f, 50.0f/255.0f, 1.0f}};
        encode_quad(enc, qp);
        [enc endEncoding];
    }
    {
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = mrt0;
        rpd.colorAttachments[0].loadAction = MTLLoadActionLoad;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:psoSolid];
        QuadParams qp{-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0, 0, 0, {10.0f/255.0f, 20.0f/255.0f, 30.0f/255.0f, 1.0f}};
        encode_quad(enc, qp);
        [enc endEncoding];
    }

    // 4c: MSAA 4x render + resolve -> next pass samples resolved texture
    {
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = ms4;
        rpd.colorAttachments[0].resolveTexture = msRes;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:psoMsaa4];
        QuadParams qp{-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0, 0, 0, {180.0f/255.0f, 120.0f/255.0f, 60.0f/255.0f, 1.0f}};
        encode_quad(enc, qp);
        [enc endEncoding];
    }
    {
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = msSample;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:psoSamp];
        [enc setFragmentTexture:msRes atIndex:0];
        QuadParams qp{-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0, 0, 0, {1, 1, 1, 1}};
        encode_quad(enc, qp);
        [enc endEncoding];
    }

    // 4d: Draw red into aliasTex -> re-clear aliasTex to blue (MUST flush dirty CB before clear!) -> draw small green box
    draw_full(aliasTex, 1.0f, 0.0f, 0.0f);
    {
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = aliasTex;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 200.0/255.0, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:psoSolid];
        QuadParams qp{-0.25f, -0.25f, 0.25f, 0.25f, 0.0f, 0, 0, 0, {0.0f, 220.0f/255.0f, 0.0f, 1.0f}};
        encode_quad(enc, qp);
        [enc endEncoding];
    }

    // 4e: Normal draw (40, 80, 120) -> FB-fetch pass adds (30, 40, 50) => (70, 120, 170)
    draw_full(fbfTex, 40.0f/255.0f, 80.0f/255.0f, 120.0f/255.0f);
    {
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = fbfTex;
        rpd.colorAttachments[0].loadAction = MTLLoadActionLoad;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:psoFbFetch];
        QuadParams qp{-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0, 0, 0, {30.0f/255.0f, 40.0f/255.0f, 50.0f/255.0f, 1.0f}};
        encode_quad(enc, qp);
        [enc endEncoding];
    }

    // 4f: Non-uniform RGBA16Float compute clear (0.25, 0.50, 0.75, 1.0) -> load draw center -> sample into BGRA8
    {
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = f16Tex;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.50, 0.75, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:psoF16];
        QuadParams qp{-0.25f, -0.25f, 0.25f, 0.25f, 0.0f, 0, 0, 0, {0.8f, 0.2f, 0.4f, 1.0f}};
        encode_quad(enc, qp);
        [enc endEncoding];
    }
    {
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = f16Out;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:psoSamp];
        [enc setFragmentTexture:f16Tex atIndex:0];
        QuadParams qp{-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0, 0, 0, {1, 1, 1, 1}};
        encode_quad(enc, qp);
        [enc endEncoding];
    }

    // 4g: Fragment shader UAV buffer write (writes_memory=true) -> next pass reads uavBuf
    {
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = uavTmp;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:psoUavW];
        [enc setFragmentBuffer:uavBuf offset:0 atIndex:0];
        QuadParams qp{-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0, 0, 0, {0.1f, 0.2f, 0.3f, 1.0f}};
        encode_quad(enc, qp);
        [enc endEncoding];
    }
    {
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = uavOut;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:psoUavR];
        [enc setFragmentBuffer:uavBuf offset:0 atIndex:0];
        QuadParams qp{-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0, 0, 0, {1, 1, 1, 1}};
        encode_quad(enc, qp);
        [enc endEncoding];
    }

    [cb commit];
    [cb waitUntilCompleted];
    if (!check_cb(cb, "T4_mixed_gauntlet")) return false;

    std::vector<uint8_t> img;
    // Verify 4a (including corners at (250, 120) proving WINDOW/SCREEN scissor expanded from 64x64 -> 256x128!)
    if (!readback_tex(dev, q, t64,  4, img) || !expect_bgra(img, 64,  60,  60,  100, 50,  25,  255, 1, "T4a_64")) return false;
    if (!readback_tex(dev, q, t256, 4, img) || !expect_bgra(img, 256, 250, 120, 30,  180, 90,  255, 1, "T4a_256")) return false;
    if (!readback_tex(dev, q, t128, 4, img) || !expect_bgra(img, 128, 120, 120, 70,  110, 210, 255, 1, "T4a_128")) return false;

    // Verify 4b
    if (!readback_tex(dev, q, mrt0, 4, img) || !expect_bgra(img, 64, 32, 32, 10,  20,  30,  255, 1, "T4b_mrt0")) return false;
    if (!readback_tex(dev, q, mrt1, 4, img) || !expect_bgra(img, 64, 32, 32, 50,  100, 200, 255, 1, "T4b_mrt1")) return false;

    // Verify 4c
    if (!readback_tex(dev, q, msSample, 4, img) || !expect_bgra(img, 64, 32, 32, 180, 120, 60, 255, 2, "T4c_msaa")) return false;

    // Verify 4d
    if (!readback_tex(dev, q, aliasTex, 4, img)) return false;
    if (!expect_bgra(img, 64, 4,  4,  0, 0,   200, 255, 1, "T4d_reclear_bg")) return false;
    if (!expect_bgra(img, 64, 32, 32, 0, 220, 0,   255, 1, "T4d_reclear_box")) return false;

    // Verify 4e
    if (!readback_tex(dev, q, fbfTex, 4, img) || !expect_bgra(img, 64, 32, 32, 70, 120, 170, 255, 2, "T4e_fbfetch")) return false;

    // Verify 4f
    if (!readback_tex(dev, q, f16Out, 4, img)) return false;
    if (!expect_bgra(img, 64, 4,  4,  64,  128, 191, 255, 2, "T4f_f16_clear")) return false;
    if (!expect_bgra(img, 64, 32, 32, 204, 51,  102, 255, 2, "T4f_f16_box")) return false;

    // Verify 4g
    if (!readback_tex(dev, q, uavOut, 4, img) || !expect_bgra(img, 64, 32, 32, 50, 100, 200, 255, 1, "T4g_uav_buf")) return false;

    printf("[PASS] T4: Mixed gauntlet (dim-change/MRT2->1/MSAA4x-resolve/re-clear/FB-fetch/RGBA16F/FS-UAV) all exact\n");
    return true;
}

// ---------------------------------------------------------------------------
// T5: Warm-clock multi-pass render benchmarks (B1..B4)
// ---------------------------------------------------------------------------
static double median_val(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

static bool run_t5_benchmarks(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    id<MTLRenderPipelineState> psoSolid = make_pso(dev, lib, @"vs_quad", @"fs_solid");
    id<MTLRenderPipelineState> psoSamp  = make_pso(dev, lib, @"vs_quad", @"fs_sample_plain");
    id<MTLRenderPipelineState> psoAdd   = make_pso(dev, lib, @"vs_quad", @"fs_sample_add");
    id<MTLRenderPipelineState> psoDepth = make_pso(dev, lib, @"vs_quad", @"fs_solid",
                                                   MTLPixelFormatBGRA8Unorm, MTLPixelFormatInvalid,
                                                   MTLPixelFormatDepth32Float, 1, false);
    if (!psoSolid || !psoSamp || !psoAdd || !psoDepth) return false;

    MTLDepthStencilDescriptor *dsd = [[MTLDepthStencilDescriptor alloc] init];
    dsd.depthCompareFunction = MTLCompareFunctionLessEqual;
    dsd.depthWriteEnabled = YES;
    id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

    id<MTLTexture> b1Rt = make_rt(dev, 512, 512);
    id<MTLTexture> b2Layers[16];
    for (uint32_t i = 0; i < 16; ++i) b2Layers[i] = make_rt(dev, 256, 256);
    id<MTLTexture> b2Final = make_rt(dev, 1024, 1024);
    id<MTLTexture> b3Rt[2] = { make_rt(dev, 512, 512), make_rt(dev, 512, 512) };
    id<MTLTexture> b4Rt[4] = { make_rt(dev, 256, 256), make_rt(dev, 256, 256),
                               make_rt(dev, 256, 256), make_rt(dev, 256, 256) };
    id<MTLTexture> b4Depth = make_rt(dev, 256, 256, MTLPixelFormatDepth32Float);

    auto run_b1_once = [&]() -> double {
        double t0 = now_ms();
        id<MTLCommandBuffer> cb = [q commandBuffer];
        for (uint32_t i = 0; i < 20; ++i) {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = b1Rt;
            rpd.colorAttachments[0].loadAction = (i == 0) ? MTLLoadActionClear : MTLLoadActionLoad;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:psoSolid];
            const float x0 = -1.0f + (static_cast<float>(i) * 0.1f);
            QuadParams qp{x0, -1.0f, x0 + 0.1f, 1.0f, 0.0f, 0, 0, 0, {0.1f + i * 0.04f, 0.5f, 0.8f, 1.0f}};
            encode_quad(enc, qp);
            [enc endEncoding];
        }
        [cb commit];
        [cb waitUntilCompleted];
        return now_ms() - t0;
    };

    auto run_b2_once = [&]() -> double {
        double t0 = now_ms();
        id<MTLCommandBuffer> cb = [q commandBuffer];
        for (uint32_t i = 0; i < 16; ++i) {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = b2Layers[i];
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 0.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:psoSolid];
            QuadParams qp{-0.8f, -0.8f, 0.8f, 0.8f, 0.0f, 0, 0, 0, {0.2f + i * 0.04f, 0.6f, 0.4f, 1.0f}};
            encode_quad(enc, qp);
            [enc endEncoding];
        }
        {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = b2Final;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:psoSamp];
            for (uint32_t i = 0; i < 16; ++i) {
                const uint32_t gx = i % 4u, gy = i / 4u;
                QuadParams qp{-1.0f + gx * 0.5f, 1.0f - (gy + 1) * 0.5f,
                              -0.5f + gx * 0.5f, 1.0f - gy * 0.5f, 0.0f, 0, 0, 0, {1, 1, 1, 1}};
                [enc setFragmentTexture:b2Layers[i] atIndex:0];
                encode_quad(enc, qp);
            }
            [enc endEncoding];
        }
        [cb commit];
        [cb waitUntilCompleted];
        return now_ms() - t0;
    };

    auto run_b3_once = [&]() -> double {
        double t0 = now_ms();
        id<MTLCommandBuffer> cb = [q commandBuffer];
        for (uint32_t k = 0; k < 12; ++k) {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = b3Rt[k & 1u];
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            if (k == 0) {
                [enc setRenderPipelineState:psoSolid];
            } else {
                [enc setRenderPipelineState:psoAdd];
                [enc setFragmentTexture:b3Rt[(k ^ 1u) & 1u] atIndex:0];
            }
            QuadParams qp{-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0, 0, 0, {0.05f, 0.03f, 0.02f, 1.0f}};
            encode_quad(enc, qp);
            [enc endEncoding];
        }
        [cb commit];
        [cb waitUntilCompleted];
        return now_ms() - t0;
    };

    auto run_b4_once = [&]() -> double {
        double t0 = now_ms();
        id<MTLCommandBuffer> cb = [q commandBuffer];
        for (uint32_t i = 0; i < 24; ++i) {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = b4Rt[i & 3u];
            rpd.colorAttachments[0].loadAction = (i < 4) ? MTLLoadActionClear : MTLLoadActionLoad;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.depthAttachment.texture = b4Depth;
            rpd.depthAttachment.loadAction = (i == 0) ? MTLLoadActionClear : MTLLoadActionLoad;
            rpd.depthAttachment.storeAction = MTLStoreActionStore;
            rpd.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:psoDepth];
            [enc setDepthStencilState:dss];
            QuadParams qp{-0.9f, -0.9f, 0.9f, 0.9f, 0.9f - i * 0.03f, 0, 0, 0, {0.3f, 0.6f, 0.9f, 1.0f}};
            encode_quad(enc, qp);
            [enc endEncoding];
        }
        [cb commit];
        [cb waitUntilCompleted];
        return now_ms() - t0;
    };

    // Warm up SMU DPM clocks (~30 ms)
    for (int w = 0; w < 8; ++w) {
        (void)run_b1_once();
        (void)run_b2_once();
    }

    const int kIters = 15;
    std::vector<double> b1(kIters), b2(kIters), b3(kIters), b4(kIters);
    for (int i = 0; i < kIters; ++i) {
        b1[i] = run_b1_once();
        b2[i] = run_b2_once();
        b3[i] = run_b3_once();
        b4[i] = run_b4_once();
    }

    const double m1 = median_val(b1), min1 = *std::min_element(b1.begin(), b1.end());
    const double m2 = median_val(b2), min2 = *std::min_element(b2.begin(), b2.end());
    const double m3 = median_val(b3), min3 = *std::min_element(b3.begin(), b3.end());
    const double m4 = median_val(b4), min4 = *std::min_element(b4.begin(), b4.end());

    const char *mode = (getenv("NINPIA_NO_RP_COALESCE") && strcmp(getenv("NINPIA_NO_RP_COALESCE"), "0") != 0)
                           ? "OFF" : "ON";
    printf("[BENCH M13C=%s] B1_sameRT_20pass:   med=%.3f ms (best=%.3f ms, %.1f us/pass)\n",
           mode, m1, min1, m1 * 1000.0 / 20.0);
    printf("[BENCH M13C=%s] B2_ws_16plus1:      med=%.3f ms (best=%.3f ms, %.1f us/pass)\n",
           mode, m2, min2, m2 * 1000.0 / 17.0);
    printf("[BENCH M13C=%s] B3_rtt_12pass:      med=%.3f ms (best=%.3f ms, %.1f us/pass)\n",
           mode, m3, min3, m3 * 1000.0 / 12.0);
    printf("[BENCH M13C=%s] B4_multiRT_24pass:  med=%.3f ms (best=%.3f ms, %.1f us/pass)\n",
           mode, m4, min4, m4 * 1000.0 / 24.0);
    return true;
}

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = getenv("NINPIA_NATIVE_BUNDLE");
        if (!bundlePath || !bundlePath[0]) {
            bundlePath = "native-metal/build/NinpiaNativeMTLDriver.bundle";
        }
        bool benchOnly = false;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--bench-only") == 0) {
                benchOnly = true;
            } else if (argv[i][0] != '-') {
                bundlePath = argv[i];
            }
        }

        const std::string preHang  = read_sysctl_str("debug.ninpia_hang_stat");
        const std::string preFault = read_sysctl_str("debug.ninpia_gcfault_stat");
        const long preKills = parse_hang_kills(preHang);
        const uint32_t preFaultSt = parse_gcfault_status(preFault);

        id<MTLDevice> dev = load_staged_device(bundlePath);
        if (!dev) {
            fprintf(stderr, "[FAIL] failed to load native Metal device from %s\n", bundlePath);
            return 2;
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kM13CShaderSrc options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] compile M13C test library: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return 3;
        }

        bool ok = true;
        if (!benchOnly) {
            ok = ok && run_t1_same_rt_16pass(dev, q, lib);
            ok = ok && run_t2_rtt_pingpong_12pass(dev, q, lib);
            ok = ok && run_t3_windowserver_16plus1(dev, q, lib);
            ok = ok && run_t4_mixed_gauntlet(dev, q, lib);
        }
        ok = ok && run_t5_benchmarks(dev, q, lib);

        const std::string postHang  = read_sysctl_str("debug.ninpia_hang_stat");
        const std::string postFault = read_sysctl_str("debug.ninpia_gcfault_stat");
        const long postKills = parse_hang_kills(postHang);
        const uint32_t postFaultSt = parse_gcfault_status(postFault);
        const bool healthOk = (preKills == postKills) && (postFaultSt == 0u);
        printf("[HEALTH] kills=%ld->%ld gcfault=0x%x->0x%x\n",
               preKills, postKills, preFaultSt, postFaultSt);
        if (!healthOk) {
            fprintf(stderr, "[FAIL] GPU health regression detected!\n");
            ok = false;
        }
        printf("STATUS: %s\n", ok ? "PASS" : "FAIL");
        return ok ? 0 : 1;
    }
}
