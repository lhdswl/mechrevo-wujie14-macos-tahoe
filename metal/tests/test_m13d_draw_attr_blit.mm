/*
 * test_m13d_draw_attr_blit.mm — Live-hardware verification & A/B benchmark for M13D (v53):
 *   1. Zero-Context-Roll Draw Deduplication (VGT_MULTI_PRIM_IB_RESET_INDX, VGT_PRIMITIVE_TYPE,
 *      VGT_INDEX_TYPE, NUM_INSTANCES: 17 DW + 1 roll -> 6 DW + 0 rolls indexed; 8 -> 3 DW auto).
 *   2. Persistent 4-SGPR-Aligned USER_DATA_GS_8..11 Attribute-Ring SRD & 64 B VS Resource Tables
 *      (eliminating per-VS-wave s_load_b128 + 5.1 KiB VS rtbl tail & ring_bo overflow at >395 draws).
 *   3. Multi-Blit Single-IB Coalescing, Blit Compute State Dedup, Hot-GL2 Blit Chains,
 *      Compact 576 B Blit Resource Tables (9.8x smaller), & Lazy Shadow Containers.
 *
 *   T1: Mixed indexed(u32/u16 w/ primitive restart) / non-indexed / instanced / indirect draw gauntlet.
 *   T2: 1,024-tile mutating-setVertexBytes indexed draw stress (zero ring_bo overflow) + Mesh shader test.
 *   T3: 16-encoder coalesced blit chain (CP-DMA <-> tiled B2T/T2T/GenMips/T2B <-> CP-DMA) +
 *       16-slice 2DArray tiled blit + odd-pitch IOSurface shadow texture multi-encoder blit.
 *   T4: Warm-clock A/B benchmarks (B1 2000 mutating indexed draws, B2 1000 shared indexed draws,
 *       B3 16-encoder coalesced blit chain, B4 2048^2 12-level genMipmaps + 16-slice 2DArray)
 *       + kills=0 / gcfault=0x0 health gate.
 */

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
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

static id<MTLTexture> make_private_tex2d(id<MTLDevice> dev, uint32_t w, uint32_t h,
                                         MTLPixelFormat fmt, MTLTextureUsage usage,
                                         uint32_t mips = 1u) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                                  width:w
                                                                                 height:h
                                                                              mipmapped:(mips > 1u)];
    td.mipmapLevelCount = mips;
    td.storageMode = MTLStorageModePrivate;
    td.usage = usage;
    return [dev newTextureWithDescriptor:td];
}

static id<MTLTexture> make_private_tex2d_array(id<MTLDevice> dev, uint32_t w, uint32_t h,
                                               uint32_t slices, MTLPixelFormat fmt,
                                               MTLTextureUsage usage, uint32_t mips = 1u) {
    MTLTextureDescriptor *td = [[MTLTextureDescriptor alloc] init];
    td.textureType = MTLTextureType2DArray;
    td.pixelFormat = fmt;
    td.width = w;
    td.height = h;
    td.arrayLength = slices;
    td.mipmapLevelCount = mips;
    td.storageMode = MTLStorageModePrivate;
    td.usage = usage;
    return [dev newTextureWithDescriptor:td];
}

static bool readback_tex2d(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLTexture> tex,
                           uint32_t mip, uint32_t slice, std::vector<uint8_t> &out) {
    const uint32_t w = std::max(1u, static_cast<uint32_t>(tex.width >> mip));
    const uint32_t h = std::max(1u, static_cast<uint32_t>(tex.height >> mip));
    const uint32_t bpr = ((w * 4u + 255u) & ~255u);
    const size_t total = static_cast<size_t>(bpr) * h;
    id<MTLBuffer> rb = [dev newBufferWithLength:total options:MTLResourceStorageModeShared];
    if (!rb) return false;
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    [bl copyFromTexture:tex
            sourceSlice:slice
            sourceLevel:mip
           sourceOrigin:MTLOriginMake(0, 0, 0)
             sourceSize:MTLSizeMake(w, h, 1)
               toBuffer:rb
      destinationOffset:0
 destinationBytesPerRow:bpr
destinationBytesPerImage:total];
    [bl endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) return false;
    out.resize(static_cast<size_t>(w) * h * 4u);
    const uint8_t *src = static_cast<const uint8_t *>(rb.contents);
    for (uint32_t y = 0u; y < h; ++y) {
        memcpy(out.data() + static_cast<size_t>(y) * w * 4u,
               src + static_cast<size_t>(y) * bpr,
               static_cast<size_t>(w) * 4u);
    }
    return true;
}

static const char *kShaders = R"(
#include <metal_stdlib>
using namespace metal;

struct TileUniform {
    float4 rect;   // x0, y0, x1, y1 in NDC
    float4 color;  // rgba
    float4 step;   // dx, dy per instance
};

struct VOut {
    float4 pos [[position]];
    float4 color;
};

vertex VOut vs_tile(uint vid [[vertex_id]],
                    uint iid [[instance_id]],
                    constant TileUniform &u [[buffer(0)]],
                    device const float2 *quadPos [[buffer(1)]]) {
    float2 q = quadPos[vid];
    float x = mix(u.rect.x, u.rect.z, q.x) + u.step.x * float(iid);
    float y = mix(u.rect.y, u.rect.w, q.y) + u.step.y * float(iid);
    VOut o;
    o.pos = float4(x, y, 0.0, 1.0);
    o.color = float4(saturate(u.color.r + 0.15f * float(iid)),
                     u.color.g,
                     u.color.b,
                     u.color.a);
    return o;
}

fragment float4 fs_color(VOut in [[stage_in]]) {
    return in.color;
}

struct MeshVtx {
    float4 pos [[position]];
    float4 color;
};
using TriMesh = metal::mesh<MeshVtx, void, 3, 1, metal::topology::triangle>;

[[mesh]] void ms_tri(TriMesh outMesh,
                     uint tid [[thread_index_in_threadgroup]],
                     constant float4 &col [[buffer(0)]]) {
    if (tid == 0) {
        outMesh.set_primitive_count(1);
        MeshVtx v0; v0.pos = float4(-0.8f, -0.8f, 0.0f, 1.0f); v0.color = col;
        MeshVtx v1; v1.pos = float4( 0.8f, -0.8f, 0.0f, 1.0f); v1.color = col;
        MeshVtx v2; v2.pos = float4( 0.0f,  0.8f, 0.0f, 1.0f); v2.color = col;
        outMesh.set_vertex(0, v0);
        outMesh.set_vertex(1, v1);
        outMesh.set_vertex(2, v2);
        outMesh.set_index(0, 0);
        outMesh.set_index(1, 1);
        outMesh.set_index(2, 2);
    }
}
)";

struct TileUniform {
    float rect[4];
    float color[4];
    float step[4];
};

static bool px_near(const std::vector<uint8_t> &img, uint32_t w, uint32_t x, uint32_t y,
                    uint8_t er, uint8_t eg, uint8_t eb, uint8_t ea, int tol = 2) {
    const size_t off = (static_cast<size_t>(y) * w + x) * 4u;
    const int dr = std::abs(static_cast<int>(img[off + 0]) - er);
    const int dg = std::abs(static_cast<int>(img[off + 1]) - eg);
    const int db = std::abs(static_cast<int>(img[off + 2]) - eb);
    const int da = std::abs(static_cast<int>(img[off + 3]) - ea);
    if (dr > tol || dg > tol || db > tol || da > tol) {
        fprintf(stderr, "  pixel mismatch @(%u,%u): got=(%u,%u,%u,%u) exp=(%u,%u,%u,%u)\n",
                x, y, img[off + 0], img[off + 1], img[off + 2], img[off + 3], er, eg, eb, ea);
        return false;
    }
    return true;
}

/* T1: Mixed indexed(u32/u16 + prim restart), non-indexed, instanced, and indirect draws. */
static bool run_t1_draw_dedup_gauntlet(id<MTLDevice> dev, id<MTLCommandQueue> q,
                                       id<MTLRenderPipelineState> pso) {
    const uint32_t W = 256u, H = 256u;
    id<MTLTexture> rt = make_private_tex2d(dev, W, H, MTLPixelFormatRGBA8Unorm,
                                           MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    /* Unit quad vertices: 4 corners for strip/indexed + 6 verts for auto Triangle draw. */
    const float quadVerts[10][2] = {
        {0.0f, 0.0f}, {1.0f, 0.0f}, {0.0f, 1.0f}, {1.0f, 1.0f}, // 0..3: unit quad (strip / indexed)
        {0.0f, 0.0f}, {1.0f, 0.0f}, {1.0f, 1.0f},               // 4..6: tri 1 (for auto draw)
        {0.0f, 0.0f}, {1.0f, 1.0f}, {0.0f, 1.0f},               // 7..9: tri 2
    };
    id<MTLBuffer> vbuf = [dev newBufferWithBytes:quadVerts
                                          length:sizeof(quadVerts)
                                         options:MTLResourceStorageModeShared];

    /* U32 triangle list (2 tris) + U32 triangle strip with 0xFFFFFFFF primitive restart (2 disjoint strips). */
    const uint32_t idxU32Tri[6] = { 0, 1, 3, 0, 3, 2 };
    /* Two strips separated by 0xFFFFFFFF: strip0=[0,1,2,3], restart, strip1=[0,1,2,3] (same vertices, tests restart doesn't corrupt). */
    const uint32_t idxU32Restart[9] = { 0, 1, 2, 3, 0xFFFFFFFFu, 0, 1, 2, 3 };
    const uint16_t idxU16Restart[9] = { 0, 1, 2, 3, 0xFFFFu, 0, 1, 2, 3 };

    id<MTLBuffer> ibU32 = [dev newBufferWithBytes:idxU32Tri length:sizeof(idxU32Tri) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibU32R = [dev newBufferWithBytes:idxU32Restart length:sizeof(idxU32Restart) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibU16R = [dev newBufferWithBytes:idxU16Restart length:sizeof(idxU16Restart) options:MTLResourceStorageModeShared];

    /* Indirect draw buffers: non-indexed (16B) and indexed (20B). */
    struct DrawIndArgs { uint32_t vtxCnt, instCnt, vtxStart, baseInst; };
    struct DrawIdxIndArgs { uint32_t idxCnt, instCnt, idxStart; int32_t baseVtx; uint32_t baseInst; };
    DrawIndArgs indAuto = { 6u, 1u, 4u, 0u };
    DrawIdxIndArgs indIdx = { 6u, 1u, 0u, 0, 0u };
    id<MTLBuffer> indAutoBuf = [dev newBufferWithBytes:&indAuto length:sizeof(indAuto) options:MTLResourceStorageModeShared];
    id<MTLBuffer> indIdxBuf = [dev newBufferWithBytes:&indIdx length:sizeof(indIdx) options:MTLResourceStorageModeShared];

    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = rt;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc setRenderPipelineState:pso];
    [enc setVertexBuffer:vbuf offset:0 atIndex:1];

    /* Divide 256x256 into 4x2 grid of 64x128 tiles in NDC (note Metal Y+ is up, screen y=0 is top = NDC +1). */
    auto draw_rect_ndc = [](int gx, int gy, float outRect[4]) {
        outRect[0] = -1.0f + 0.5f * gx + 0.05f;
        outRect[2] = -1.0f + 0.5f * (gx + 1) - 0.05f;
        /* gy=0 -> top half (NDC +1..0), gy=1 -> bottom half (NDC 0..-1) */
        outRect[1] = 1.0f - 1.0f * (gy + 1) + 0.05f;
        outRect[3] = 1.0f - 1.0f * gy - 0.05f;
    };

    /* Cell (0,0): U32 indexed Triangle, instanceCount=1 (tests preamble reset_indx=0xFFFFFFFF dedup!). */
    TileUniform u{};
    draw_rect_ndc(0, 0, u.rect);
    u.color[0] = 0.80f; u.color[1] = 0.10f; u.color[2] = 0.10f; u.color[3] = 1.0f;
    [enc setVertexBytes:&u length:sizeof(u) atIndex:0];
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32 indexBuffer:ibU32 indexBufferOffset:0 instanceCount:1];

    /* Cell (1,0): Repeated U32 indexed Triangle, instanceCount=1 (pure 6 DW steady-state, 0 context rolls!). */
    draw_rect_ndc(1, 0, u.rect);
    u.color[0] = 0.10f; u.color[1] = 0.80f; u.color[2] = 0.10f; u.color[3] = 1.0f;
    [enc setVertexBytes:&u length:sizeof(u) atIndex:0];
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32 indexBuffer:ibU32 indexBufferOffset:0 instanceCount:1];

    /* Cell (2,0): Switch to U16 TriangleStrip w/ 0xFFFF primitive restart (must emit reset_indx=0xFFFF + prim + idxType!). */
    draw_rect_ndc(2, 0, u.rect);
    u.color[0] = 0.10f; u.color[1] = 0.10f; u.color[2] = 0.80f; u.color[3] = 1.0f;
    [enc setVertexBytes:&u length:sizeof(u) atIndex:0];
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt16 indexBuffer:ibU16R indexBufferOffset:0 instanceCount:1];

    /* Cell (3,0): Switch back to U32 TriangleStrip w/ 0xFFFFFFFF primitive restart (must emit reset_indx=0xFFFFFFFF + idxType=32!). */
    draw_rect_ndc(3, 0, u.rect);
    u.color[0] = 0.80f; u.color[1] = 0.80f; u.color[2] = 0.10f; u.color[3] = 1.0f;
    [enc setVertexBytes:&u length:sizeof(u) atIndex:0];
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt32 indexBuffer:ibU32R indexBufferOffset:0 instanceCount:1];

    /* Cells (0,1) & (1,1): Non-indexed instanced draw (instanceCount=2, shifts X by +0.5 -> draws BOTH (0,1) and (1,1)!). */
    draw_rect_ndc(0, 1, u.rect);
    u.color[0] = 0.40f; u.color[1] = 0.20f; u.color[2] = 0.70f; u.color[3] = 1.0f;
    u.step[0] = 0.50f; u.step[1] = 0.0f;
    [enc setVertexBytes:&u length:sizeof(u) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:4 vertexCount:6 instanceCount:2];

    /* Cell (2,1): Indirect non-indexed draw (invalidates cur_num_instances; prim=Triangle), followed by indexed indirect! */
    u.step[0] = 0.0f;
    draw_rect_ndc(2, 1, u.rect);
    u.color[0] = 0.20f; u.color[1] = 0.75f; u.color[2] = 0.75f; u.color[3] = 1.0f;
    [enc setVertexBytes:&u length:sizeof(u) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:indAutoBuf indirectBufferOffset:0];

    /* Cell (3,1): Indexed indirect U32 (must keep state coherent), then direct indexed U32 instanceCount=1! */
    draw_rect_ndc(3, 1, u.rect);
    u.color[0] = 0.75f; u.color[1] = 0.45f; u.color[2] = 0.15f; u.color[3] = 1.0f;
    [enc setVertexBytes:&u length:sizeof(u) atIndex:0];
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt32 indexBuffer:ibU32 indexBufferOffset:0 indirectBuffer:indIdxBuf indirectBufferOffset:0];

    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "[FAIL] T1 CB failed (status=%lu)\n", (unsigned long)cb.status);
        return false;
    }

    std::vector<uint8_t> img;
    if (!readback_tex2d(dev, q, rt, 0, 0, img)) return false;

    bool ok = true;
    ok &= px_near(img, W,  32,  64, 204,  26,  26, 255); // (0,0) U32 tri
    ok &= px_near(img, W,  96,  64,  26, 204,  26, 255); // (1,0) U32 tri steady-state
    ok &= px_near(img, W, 160,  64,  26,  26, 204, 255); // (2,0) U16 strip w/ restart
    ok &= px_near(img, W, 224,  64, 204, 204,  26, 255); // (3,0) U32 strip w/ restart
    ok &= px_near(img, W,  32, 192, 102,  51, 179, 255); // (0,1) inst 0 (r=0.40)
    ok &= px_near(img, W,  96, 192, 140,  51, 179, 255); // (1,1) inst 1 (r=0.55)
    ok &= px_near(img, W, 160, 192,  51, 191, 191, 255); // (2,1) indirect auto
    ok &= px_near(img, W, 224, 192, 191, 115,  38, 255); // (3,1) indirect indexed
    printf("  [%s] T1_draw_dedup_gauntlet (U32/U16 restart, strip/list, instanced, indirect)\n", ok ? "PASS" : "FAIL");
    return ok;
}

/* T2: 1,024-tile mutating-setVertexBytes indexed draw stress + Mesh shader USER_DATA_GS_8..11 check. */
static bool run_t2_attr_srd_and_1024_draws(id<MTLDevice> dev, id<MTLCommandQueue> q,
                                           id<MTLRenderPipelineState> pso,
                                           id<MTLRenderPipelineState> meshPso) {
    const uint32_t W = 256u, H = 256u; // 32x32 grid of 8x8 pixel tiles = 1,024 draws!
    id<MTLTexture> rt = make_private_tex2d(dev, W, H, MTLPixelFormatRGBA8Unorm,
                                           MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    const float quadVerts[4][2] = { {0,0}, {1,0}, {0,1}, {1,1} };
    const uint32_t idxU32[6] = { 0, 1, 3, 0, 3, 2 };
    id<MTLBuffer> vbuf = [dev newBufferWithBytes:quadVerts length:sizeof(quadVerts) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibuf = [dev newBufferWithBytes:idxU32 length:sizeof(idxU32) options:MTLResourceStorageModeShared];

    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = rt;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc setRenderPipelineState:pso];
    [enc setVertexBuffer:vbuf offset:0 atIndex:1];

    for (uint32_t gy = 0u; gy < 32u; ++gy) {
        for (uint32_t gx = 0u; gx < 32u; ++gx) {
            TileUniform u{};
            u.rect[0] = -1.0f + (2.0f / 32.0f) * gx;
            u.rect[2] = -1.0f + (2.0f / 32.0f) * (gx + 1u);
            u.rect[1] =  1.0f - (2.0f / 32.0f) * (gy + 1u);
            u.rect[3] =  1.0f - (2.0f / 32.0f) * gy;
            u.color[0] = static_cast<float>(gx * 8u) / 255.0f;
            u.color[1] = static_cast<float>(gy * 8u) / 255.0f;
            u.color[2] = static_cast<float>(((gx ^ gy) * 8u) & 0xFFu) / 255.0f;
            u.color[3] = 1.0f;
            [enc setVertexBytes:&u length:sizeof(u) atIndex:0];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                            indexCount:6
                             indexType:MTLIndexTypeUInt32
                           indexBuffer:ibuf
                     indexBufferOffset:0
                         instanceCount:1];
        }
    }
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "[FAIL] T2a 1024-draw CB failed\n");
        return false;
    }

    std::vector<uint8_t> img;
    if (!readback_tex2d(dev, q, rt, 0, 0, img)) return false;

    uint32_t bad = 0u;
    for (uint32_t gy = 0u; gy < 32u; ++gy) {
        for (uint32_t gx = 0u; gx < 32u; ++gx) {
            const uint8_t er = static_cast<uint8_t>(gx * 8u);
            const uint8_t eg = static_cast<uint8_t>(gy * 8u);
            const uint8_t eb = static_cast<uint8_t>(((gx ^ gy) * 8u) & 0xFFu);
            if (!px_near(img, W, gx * 8u + 4u, gy * 8u + 4u, er, eg, eb, 255u, 1)) {
                ++bad;
                if (bad >= 5u) break;
            }
        }
        if (bad >= 5u) break;
    }
    if (bad > 0u) {
        fprintf(stderr, "[FAIL] T2a 1024-tile mosaic had %u+ bad tiles\n", bad);
        return false;
    }

    /* T2b: Mesh shader param export via USER_DATA_GS_8..11 */
    bool meshOk = true;
    if (meshPso) {
        id<MTLTexture> mrt = make_private_tex2d(dev, 64, 64, MTLPixelFormatRGBA8Unorm,
                                                MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLCommandBuffer> mcb = [q commandBuffer];
        MTLRenderPassDescriptor *mrp = [MTLRenderPassDescriptor renderPassDescriptor];
        mrp.colorAttachments[0].texture = mrt;
        mrp.colorAttachments[0].loadAction = MTLLoadActionClear;
        mrp.colorAttachments[0].storeAction = MTLStoreActionStore;
        mrp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        id<MTLRenderCommandEncoder> menc = [mcb renderCommandEncoderWithDescriptor:mrp];
        [menc setRenderPipelineState:meshPso];
        float mcol[4] = { 0.25f, 0.75f, 0.50f, 1.0f };
        [menc setMeshBytes:mcol length:sizeof(mcol) atIndex:0];
        [menc drawMeshThreadgroups:MTLSizeMake(1, 1, 1)
       threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1)
         threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
        [menc endEncoding];
        [mcb commit];
        [mcb waitUntilCompleted];
        std::vector<uint8_t> mimg;
        meshOk = (mcb.status == MTLCommandBufferStatusCompleted) &&
                 readback_tex2d(dev, q, mrt, 0, 0, mimg) &&
                 px_near(mimg, 64, 32, 32, 64, 191, 128, 255) &&
                 px_near(mimg, 64, 2, 2, 0, 0, 0, 255);
    }
    printf("  [%s] T2_gs8_attr_srd (1024/1024 mutating-UBO tiles exact + Mesh shader param export)\n",
           meshOk ? "PASS" : "FAIL");
    return meshOk;
}

/* T3: Multi-blit coalescing + CP-DMA<->Compute coherency + 2DArray + odd-pitch IOSurface shadow. */
static bool run_t3_blit_coalescing_gauntlet(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    /* T3a: 16-encoder chain: fillBuffer(DMA) -> copyBuf(DMA) -> tiled B2T -> 6x T2T -> GenMips(9 lvls) -> T2B -> copyBuf(DMA). */
    const uint32_t W = 256u, H = 256u, mips = 9u;
    const uint32_t bpr = W * 4u;
    const size_t imgBytes = static_cast<size_t>(bpr) * H;
    id<MTLBuffer> bufFill = [dev newBufferWithLength:imgBytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> bufStage = [dev newBufferWithLength:imgBytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> bufT2B = [dev newBufferWithLength:imgBytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> bufFinal = [dev newBufferWithLength:imgBytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> bufMip4 = [dev newBufferWithLength:16u * 16u * 4u options:MTLResourceStorageModeShared];
    id<MTLBuffer> bufMip8 = [dev newBufferWithLength:256u options:MTLResourceStorageModeShared];

    id<MTLTexture> texA = make_private_tex2d(dev, W, H, MTLPixelFormatRGBA8Unorm,
                                             MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, mips);
    id<MTLTexture> texB = make_private_tex2d(dev, W, H, MTLPixelFormatRGBA8Unorm,
                                             MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, mips);

    /* Fill pattern 0xAA = (170, 170, 170, 170), plus patch top-half with 0x66 so mip averages are non-trivial! */
    memset(bufFinal.contents, 0, imgBytes);
    memset(bufMip4.contents, 0, 16u * 16u * 4u);
    memset(bufMip8.contents, 0, 256u);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    /* Enc 0: CP-DMA fill top half = 0x40, bottom half = 0xC0 -> exact 1x1 mip average = 0x80 (128)! */
    {
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b fillBuffer:bufFill range:NSMakeRange(0, imgBytes / 2u) value:0x40];
        [b fillBuffer:bufFill range:NSMakeRange(imgBytes / 2u, imgBytes / 2u) value:0xC0];
        [b endEncoding];
    }
    /* Enc 1: CP-DMA copy bufFill -> bufStage */
    {
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b copyFromBuffer:bufFill sourceOffset:0 toBuffer:bufStage destinationOffset:0 size:imgBytes];
        [b endEncoding];
    }
    /* Enc 2: CP-DMA -> Compute barrier + Tiled B2T into texA */
    {
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b copyFromBuffer:bufStage sourceOffset:0 sourceBytesPerRow:bpr sourceBytesPerImage:imgBytes
               sourceSize:MTLSizeMake(W, H, 1) toTexture:texA destinationSlice:0 destinationLevel:0
        destinationOrigin:MTLOriginMake(0, 0, 0)];
        [b endEncoding];
    }
    /* Enc 3..8: 6 separate blit encoders ping-ponging T2T texA <-> texB (tests hot-GL2 L1_ONLY + PSO state dedup!). */
    for (int p = 0; p < 6; ++p) {
        id<MTLTexture> s = (p % 2 == 0) ? texA : texB;
        id<MTLTexture> d = (p % 2 == 0) ? texB : texA;
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b copyFromTexture:s sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                sourceSize:MTLSizeMake(W, H, 1)
                 toTexture:d destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [b endEncoding];
    }
    /* Enc 9: generateMipmaps on texA (levels 1..8) */
    {
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b generateMipmapsForTexture:texA];
        [b endEncoding];
    }
    /* Enc 10..12: T2B level 0, level 4 (16x16), level 8 (1x1) */
    {
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b copyFromTexture:texA sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                sourceSize:MTLSizeMake(W, H, 1) toBuffer:bufT2B destinationOffset:0
    destinationBytesPerRow:bpr destinationBytesPerImage:imgBytes];
        [b endEncoding];
    }
    {
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b copyFromTexture:texA sourceSlice:0 sourceLevel:4 sourceOrigin:MTLOriginMake(0, 0, 0)
                sourceSize:MTLSizeMake(16, 16, 1) toBuffer:bufMip4 destinationOffset:0
    destinationBytesPerRow:64 destinationBytesPerImage:16 * 64];
        [b endEncoding];
    }
    {
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b copyFromTexture:texA sourceSlice:0 sourceLevel:8 sourceOrigin:MTLOriginMake(0, 0, 0)
                sourceSize:MTLSizeMake(1, 1, 1) toBuffer:bufMip8 destinationOffset:0
    destinationBytesPerRow:4 destinationBytesPerImage:4];
        [b endEncoding];
    }
    /* Enc 13..15: Compute -> CP-DMA barrier + 3 chained buffer copies */
    {
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b copyFromBuffer:bufT2B sourceOffset:0 toBuffer:bufFinal destinationOffset:0 size:imgBytes / 2u];
        [b endEncoding];
    }
    {
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b copyFromBuffer:bufT2B sourceOffset:imgBytes / 2u toBuffer:bufFinal destinationOffset:imgBytes / 2u size:imgBytes / 2u];
        [b endEncoding];
    }
    {
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b copyFromBuffer:bufMip8 sourceOffset:0 toBuffer:bufMip8 destinationOffset:64 size:4];
        [b endEncoding];
    }
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "[FAIL] T3a 16-encoder blit CB failed\n");
        return false;
    }

    const uint8_t *fin = static_cast<const uint8_t *>(bufFinal.contents);
    const uint8_t *m4 = static_cast<const uint8_t *>(bufMip4.contents);
    const uint8_t *m8 = static_cast<const uint8_t *>(bufMip8.contents);
    bool t3aOk = (fin[0] == 0x40 && fin[imgBytes / 2u - 1u] == 0x40 &&
                  fin[imgBytes / 2u] == 0xC0 && fin[imgBytes - 1u] == 0xC0 &&
                  m4[0] == 0x40 && m4[15u * 64u] == 0xC0 &&
                  std::abs(static_cast<int>(m8[0]) - 0x80) <= 1 &&
                  m8[64] == m8[0]);
    if (!t3aOk) {
        fprintf(stderr, "[FAIL] T3a mismatch: fin[0]=0x%02x fin[half]=0x%02x m4=(0x%02x,0x%02x) m8=(0x%02x,0x%02x)\n",
                fin[0], fin[imgBytes / 2u], m4[0], m4[15u * 64u], m8[0], m8[64]);
        return false;
    }

    /* T3b: 16-slice 2DArray tiled B2T -> T2T -> GenMips -> T2B in 1 CB */
    const uint32_t AW = 64u, AH = 64u, NS = 16u;
    const size_t sBytes = AW * AH * 4u;
    id<MTLBuffer> arrSrc = [dev newBufferWithLength:sBytes * NS options:MTLResourceStorageModeShared];
    id<MTLBuffer> arrDst = [dev newBufferWithLength:sBytes * NS options:MTLResourceStorageModeShared];
    uint8_t *asPtr = static_cast<uint8_t *>(arrSrc.contents);
    for (uint32_t s = 0u; s < NS; ++s) {
        memset(asPtr + s * sBytes, static_cast<int>(0x10u + s * 0x0Du), sBytes);
    }
    id<MTLTexture> arrA = make_private_tex2d_array(dev, AW, AH, NS, MTLPixelFormatRGBA8Unorm,
                                                   MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 4u);
    id<MTLTexture> arrB = make_private_tex2d_array(dev, AW, AH, NS, MTLPixelFormatRGBA8Unorm,
                                                   MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 4u);
    id<MTLCommandBuffer> cb2 = [q commandBuffer];
    for (uint32_t s = 0u; s < NS; ++s) {
        id<MTLBlitCommandEncoder> b = [cb2 blitCommandEncoder];
        [b copyFromBuffer:arrSrc sourceOffset:s * sBytes sourceBytesPerRow:AW * 4u sourceBytesPerImage:sBytes
               sourceSize:MTLSizeMake(AW, AH, 1) toTexture:arrA destinationSlice:s destinationLevel:0
        destinationOrigin:MTLOriginMake(0, 0, 0)];
        [b endEncoding];
    }
    {
        id<MTLBlitCommandEncoder> b = [cb2 blitCommandEncoder];
        [b copyFromTexture:arrA sourceSlice:0 sourceLevel:0 toTexture:arrB destinationSlice:0 destinationLevel:0
                sliceCount:NS levelCount:1];
        [b generateMipmapsForTexture:arrB];
        [b endEncoding];
    }
    for (uint32_t s = 0u; s < NS; ++s) {
        id<MTLBlitCommandEncoder> b = [cb2 blitCommandEncoder];
        [b copyFromTexture:arrB sourceSlice:s sourceLevel:3 sourceOrigin:MTLOriginMake(0, 0, 0)
                sourceSize:MTLSizeMake(8, 8, 1) toBuffer:arrDst destinationOffset:s * 256u
    destinationBytesPerRow:32u destinationBytesPerImage:256u];
        [b endEncoding];
    }
    [cb2 commit];
    [cb2 waitUntilCompleted];
    bool t3bOk = (cb2.status == MTLCommandBufferStatusCompleted);
    const uint8_t *adPtr = static_cast<const uint8_t *>(arrDst.contents);
    for (uint32_t s = 0u; t3bOk && s < NS; ++s) {
        const uint8_t exp = static_cast<uint8_t>(0x10u + s * 0x0Du);
        if (std::abs(static_cast<int>(adPtr[s * 256u]) - exp) > 1) {
            fprintf(stderr, "[FAIL] T3b slice %u got=0x%02x exp=0x%02x\n", s, adPtr[s * 256u], exp);
            t3bOk = false;
        }
    }
    if (!t3bOk) return false;

    /* T3c: Odd-pitch IOSurface shadow texture multi-encoder blit (300x64 BGRA8, bpr=1200 != 256B aligned). */
    const uint32_t SW = 300u, SH = 64u, SBPR = SW * 4u;
    NSDictionary *surfProps = @{
        (id)kIOSurfaceWidth: @(SW),
        (id)kIOSurfaceHeight: @(SH),
        (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfaceBytesPerRow: @(SBPR),
        (id)kIOSurfaceAllocSize: @(SBPR * SH),
        (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA'),
    };
    IOSurfaceRef ioSurf = IOSurfaceCreate((__bridge CFDictionaryRef)surfProps);
    if (!ioSurf) {
        fprintf(stderr, "[FAIL] T3c IOSurfaceCreate failed\n");
        return false;
    }
    IOSurfaceLock(ioSurf, 0, nullptr);
    memset(IOSurfaceGetBaseAddress(ioSurf), 0x11, SBPR * SH);
    IOSurfaceUnlock(ioSurf, 0, nullptr);

    MTLTextureDescriptor *std = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                   width:SW height:SH mipmapped:NO];
    std.storageMode = MTLStorageModeManaged;
    std.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> shTex = [dev newTextureWithDescriptor:std iosurface:ioSurf plane:0];
    id<MTLBuffer> shUpload = [dev newBufferWithLength:SBPR * SH options:MTLResourceStorageModeShared];
    id<MTLBuffer> shRead = [dev newBufferWithLength:SBPR * SH options:MTLResourceStorageModeShared];
    memset(shUpload.contents, 0x5A, SBPR * SH);
    memset(shRead.contents, 0x00, SBPR * SH);

    id<MTLCommandBuffer> cb3 = [q commandBuffer];
    /* Blit Enc 0 writes shTex via B2T; Blit Enc 1 immediately reads shTex via T2B (must NOT re-sync stale 0x11!). */
    {
        id<MTLBlitCommandEncoder> b = [cb3 blitCommandEncoder];
        [b copyFromBuffer:shUpload sourceOffset:0 sourceBytesPerRow:SBPR sourceBytesPerImage:SBPR * SH
               sourceSize:MTLSizeMake(SW, SH, 1) toTexture:shTex destinationSlice:0 destinationLevel:0
        destinationOrigin:MTLOriginMake(0, 0, 0)];
        [b endEncoding];
    }
    {
        id<MTLBlitCommandEncoder> b = [cb3 blitCommandEncoder];
        [b copyFromTexture:shTex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                sourceSize:MTLSizeMake(SW, SH, 1) toBuffer:shRead destinationOffset:0
    destinationBytesPerRow:SBPR destinationBytesPerImage:SBPR * SH];
        [b endEncoding];
    }
    [cb3 commit];
    [cb3 waitUntilCompleted];

    IOSurfaceLock(ioSurf, kIOSurfaceLockReadOnly, nullptr);
    const uint8_t ioPx = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(ioSurf))[SBPR * 10u + 100u];
    IOSurfaceUnlock(ioSurf, kIOSurfaceLockReadOnly, nullptr);
    const uint8_t rbPx = static_cast<const uint8_t *>(shRead.contents)[SBPR * 10u + 100u];
    CFRelease(ioSurf);

    const bool t3cOk = (cb3.status == MTLCommandBufferStatusCompleted && rbPx == 0x5A && ioPx == 0x5A);
    if (!t3cOk) {
        fprintf(stderr, "[FAIL] T3c odd-pitch IOSurface shadow mismatch: rbPx=0x%02x ioPx=0x%02x (exp 0x5A)\n", rbPx, ioPx);
        return false;
    }
    printf("  [PASS] T3_blit_coalescing_gauntlet (16-enc DMA<->Compute+GenMips, 16-slice 2DArray, odd-pitch IOSurface shadow)\n");
    return true;
}

/* T4: Warm-clock benchmarks. */
static void run_t4_benchmarks(id<MTLDevice> dev, id<MTLCommandQueue> q,
                              id<MTLRenderPipelineState> pso) {
    const float quadVerts[4][2] = { {0,0}, {1,0}, {0,1}, {1,1} };
    const uint32_t idxU32[6] = { 0, 1, 3, 0, 3, 2 };
    id<MTLBuffer> vbuf = [dev newBufferWithBytes:quadVerts length:sizeof(quadVerts) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibuf = [dev newBufferWithBytes:idxU32 length:sizeof(idxU32) options:MTLResourceStorageModeShared];
    id<MTLTexture> rt = make_private_tex2d(dev, 512, 512, MTLPixelFormatRGBA8Unorm,
                                           MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);

    auto measure = [](int warmup, int iters, void (^fn)(void), double *outMed, double *outBest) {
        for (int i = 0; i < warmup; ++i) fn();
        std::vector<double> ts;
        ts.reserve(iters);
        for (int i = 0; i < iters; ++i) {
            const double t0 = now_ms();
            fn();
            ts.push_back(now_ms() - t0);
        }
        std::sort(ts.begin(), ts.end());
        *outMed = ts[ts.size() / 2u];
        *outBest = ts.front();
    };

    /* B1: 2,000 indexed draws with mutating setVertexBytes (draw dedup + 64B VS rtbl vs 5,184B). */
    double b1Med = 0, b1Best = 0;
    measure(5, 25, ^{
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso];
            [enc setVertexBuffer:vbuf offset:0 atIndex:1];
            for (int d = 0; d < 2000; ++d) {
                const float x0 = -0.95f + 0.03f * (d & 63);
                const float y0 = -0.95f + 0.03f * ((d >> 6) & 63);
                TileUniform u = { {x0, y0, x0 + 0.025f, y0 + 0.025f},
                                  {(d & 63) / 63.0f, 0.5f, 0.25f, 1.0f},
                                  {0, 0, 0, 0} };
                [enc setVertexBytes:&u length:sizeof(u) atIndex:0];
                [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6
                                 indexType:MTLIndexTypeUInt32 indexBuffer:ibuf
                         indexBufferOffset:0 instanceCount:1];
            }
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
        }
    }, &b1Med, &b1Best);

    /* B2: 1,000 indexed draws with shared bindings (pure 0-context-roll + 6 DW vs 17 DW PM4). */
    double b2Med = 0, b2Best = 0;
    TileUniform sharedU = { {-0.1f, -0.1f, 0.1f, 0.1f}, {0.3f, 0.6f, 0.9f, 1.0f}, {0,0,0,0} };
    id<MTLBuffer> ubuf = [dev newBufferWithBytes:&sharedU length:sizeof(sharedU) options:MTLResourceStorageModeShared];
    measure(5, 35, ^{
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso];
            [enc setVertexBuffer:ubuf offset:0 atIndex:0];
            [enc setVertexBuffer:vbuf offset:0 atIndex:1];
            for (int d = 0; d < 1000; ++d) {
                [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6
                                 indexType:MTLIndexTypeUInt32 indexBuffer:ibuf
                         indexBufferOffset:0 instanceCount:1];
            }
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
        }
    }, &b2Med, &b2Best);

    /* B3: 16 consecutive MTLBlitCommandEncoders in 1 CB (B2T + 12x T2T + GenMips + T2B + BufCopy). */
    const uint32_t BW = 256u, BH = 256u;
    const size_t bBytes = BW * BH * 4u;
    id<MTLBuffer> bSrc = [dev newBufferWithLength:bBytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> bDst = [dev newBufferWithLength:bBytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> bDst2 = [dev newBufferWithLength:bBytes options:MTLResourceStorageModeShared];
    id<MTLTexture> btA = make_private_tex2d(dev, BW, BH, MTLPixelFormatRGBA8Unorm,
                                            MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 9u);
    id<MTLTexture> btB = make_private_tex2d(dev, BW, BH, MTLPixelFormatRGBA8Unorm,
                                            MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 9u);
    double b3Med = 0, b3Best = 0;
    measure(5, 35, ^{
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            {
                id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
                [b copyFromBuffer:bSrc sourceOffset:0 sourceBytesPerRow:BW * 4u sourceBytesPerImage:bBytes
                       sourceSize:MTLSizeMake(BW, BH, 1) toTexture:btA destinationSlice:0 destinationLevel:0
                destinationOrigin:MTLOriginMake(0, 0, 0)];
                [b endEncoding];
            }
            for (int p = 0; p < 12; ++p) {
                id<MTLTexture> s = (p & 1) ? btB : btA;
                id<MTLTexture> d = (p & 1) ? btA : btB;
                id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
                [b copyFromTexture:s sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                        sourceSize:MTLSizeMake(BW, BH, 1) toTexture:d destinationSlice:0 destinationLevel:0
                 destinationOrigin:MTLOriginMake(0, 0, 0)];
                [b endEncoding];
            }
            {
                id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
                [b generateMipmapsForTexture:btA];
                [b endEncoding];
            }
            {
                id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
                [b copyFromTexture:btA sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                        sourceSize:MTLSizeMake(BW, BH, 1) toBuffer:bDst destinationOffset:0
            destinationBytesPerRow:BW * 4u destinationBytesPerImage:bBytes];
                [b endEncoding];
            }
            {
                id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
                [b copyFromBuffer:bDst sourceOffset:0 toBuffer:bDst2 destinationOffset:0 size:bBytes];
                [b endEncoding];
            }
            [cb commit];
            [cb waitUntilCompleted];
        }
    }, &b3Med, &b3Best);

    /* B4: 2048x2048 12-level generateMipmaps + 16-slice 256x256 2DArray tiled T2T in 1 CB. */
    id<MTLTexture> bigTex = make_private_tex2d(dev, 2048, 2048, MTLPixelFormatRGBA8Unorm,
                                               MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 12u);
    id<MTLTexture> arrA = make_private_tex2d_array(dev, 256, 256, 16, MTLPixelFormatRGBA8Unorm,
                                                   MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1u);
    id<MTLTexture> arrB = make_private_tex2d_array(dev, 256, 256, 16, MTLPixelFormatRGBA8Unorm,
                                                   MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1u);
    double b4Med = 0, b4Best = 0;
    measure(5, 25, ^{
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            {
                id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
                [b generateMipmapsForTexture:bigTex];
                [b endEncoding];
            }
            {
                id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
                [b copyFromTexture:arrA sourceSlice:0 sourceLevel:0 toTexture:arrB destinationSlice:0 destinationLevel:0
                        sliceCount:16 levelCount:1];
                [b endEncoding];
            }
            [cb commit];
            [cb waitUntilCompleted];
        }
    }, &b4Med, &b4Best);

    /* B5: 16x 16-slice 32x32 tiled 2DArray T2T (256 serial dispatches -> 16 parallel gridZ=16 dispatches). */
    id<MTLTexture> smArrA = make_private_tex2d_array(dev, 32, 32, 16, MTLPixelFormatRGBA8Unorm,
                                                     MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 2u);
    id<MTLTexture> smArrB = make_private_tex2d_array(dev, 32, 32, 16, MTLPixelFormatRGBA8Unorm,
                                                     MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 2u);
    /* Warm GPU P-state uniformly before B5 (independent of B1's 8x faster runtime). */
    for (int w = 0; w < 20; ++w) {
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
            [b generateMipmapsForTexture:bigTex];
            [b endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
        }
    }
    double b5Med = 0, b5Best = 0;
    measure(8, 35, ^{
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
            for (int rep = 0; rep < 16; ++rep) {
                [b copyFromTexture:(rep & 1) ? smArrB : smArrA sourceSlice:0 sourceLevel:0
                         toTexture:(rep & 1) ? smArrA : smArrB destinationSlice:0 destinationLevel:0
                        sliceCount:16 levelCount:1];
            }
            [b endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
        }
    }, &b5Med, &b5Best);

    printf("  BENCH B1_mutating_2000_idx   median=%.3f ms (best=%.3f ms, %.2f us/draw)\n",
           b1Med, b1Best, b1Med * 1000.0 / 2000.0);
    printf("  BENCH B2_shared_1000_idx     median=%.3f ms (best=%.3f ms, %.2f us/draw)\n",
           b2Med, b2Best, b2Med * 1000.0 / 1000.0);
    printf("  BENCH B3_blit_16enc_chain    median=%.3f ms (best=%.3f ms, %.2f us/enc)\n",
           b3Med, b3Best, b3Med * 1000.0 / 16.0);
    printf("  BENCH B4_genmip2048_arr16    median=%.3f ms (best=%.3f ms)\n",
           b4Med, b4Best);
    printf("  BENCH B5_arr16_t2t_16x32     median=%.3f ms (best=%.3f ms)\n",
           b5Med, b5Best);
}

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = "native-metal/build/NinpiaNativeMTLDriver.bundle";
        bool benchOnly = false;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--bench") == 0) {
                benchOnly = true;
            } else {
                bundlePath = argv[i];
            }
        }

        const std::string preHang = read_sysctl_str("debug.ninpia_hang_stat");
        const long preKills = parse_hang_kills(preHang);

        id<MTLDevice> dev = load_staged_device(bundlePath);
        if (!dev) {
            fprintf(stderr, "[FAIL] Could not load staged driver from %s\n", bundlePath);
            return 1;
        }
        printf("=== M13D (v53) Zero-Roll Draw + GS_8..11 Attr SRD + Multi-Blit Coalescing ===\n");
        printf("Device: %s\n", dev.name.UTF8String);

        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:kShaders]
                                               options:nil
                                                 error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] newLibraryWithSource: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }
        id<MTLFunction> vsFn = [lib newFunctionWithName:@"vs_tile"];
        id<MTLFunction> fsFn = [lib newFunctionWithName:@"fs_color"];
        id<MTLFunction> msFn = [lib newFunctionWithName:@"ms_tri"];

        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = vsFn;
        rpd.fragmentFunction = fsFn;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!pso) {
            fprintf(stderr, "[FAIL] PSO creation: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }

        id<MTLRenderPipelineState> meshPso = nil;
        if (msFn) {
            MTLMeshRenderPipelineDescriptor *mpd = [[MTLMeshRenderPipelineDescriptor alloc] init];
            mpd.meshFunction = msFn;
            mpd.fragmentFunction = fsFn;
            mpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            meshPso = [dev newRenderPipelineStateWithMeshDescriptor:mpd options:0 reflection:nil error:&err];
            if (!meshPso) {
                fprintf(stderr, "[FAIL] Mesh PSO creation: %s\n",
                        err ? err.localizedDescription.UTF8String : "nil");
                return 1;
            }
        }

        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!benchOnly) {
            if (!run_t1_draw_dedup_gauntlet(dev, q, pso)) return 1;
            if (!run_t2_attr_srd_and_1024_draws(dev, q, pso, meshPso)) return 1;
            if (!run_t3_blit_coalescing_gauntlet(dev, q)) return 1;
        }
        run_t4_benchmarks(dev, q, pso);

        const std::string postHang = read_sysctl_str("debug.ninpia_hang_stat");
        const long postKills = parse_hang_kills(postHang);
        const std::string gfStat = read_sysctl_str("debug.ninpia_gcfault_stat");
        const uint32_t gfStatus = parse_gcfault_status(gfStat);
        printf("Health: kills=%ld (delta=%ld) gcfault=0x%x\n",
               postKills, (preKills >= 0 && postKills >= 0) ? (postKills - preKills) : 0L, gfStatus);
        if ((preKills >= 0 && postKills > preKills) || gfStatus != 0u) {
            fprintf(stderr, "[FAIL] GPU health regressed (kills=%ld->%ld gcfault=0x%x)\n",
                    preKills, postKills, gfStatus);
            return 1;
        }
        printf("STATUS: PASS (M13D Zero-Roll Draw + GS_8..11 Attr SRD + Multi-Blit Coalescing)\n");
        return 0;
    }
}
