/*
 * test_m8_features.mm — Comprehensive live-hardware verification for Milestone M8
 *                       (M8A BC1-BC7, M8B Depth/Stencil & MSAA Blit + D24S8 +
 *                       Sampleable/Array Depth, M8C Argument Buffers Tier 1/2,
 *                       M8D 8x MSAA + image_atomic + texture_buffer + pull-model
 *                       interpolation + >16 textures, plus OpenGL bridge SPIs).
 *
 * Links ONLY system frameworks. Loads build/NinpiaNativeMTLDriver.bundle via NSBundle.
 */

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/message.h>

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

@interface NSObject (NinpiaOpenGLSPIs)
- (BOOL)isComplete;
- (BOOL)isWriteComplete;
- (void)waitUntilComplete;
- (void)commitAndHold;
- (id<MTLFunction>)newFunctionWithPluginData:(NSData *)pluginData bitcodeType:(uint8_t)bitcodeType;
- (id)reflectionWithOptions:(NSUInteger)options;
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
 * M8A: BC1-BC7 Compressed Textures (14 formats, mipmaps, NPOT, Array, Cube)
 * ========================================================================== */
static bool test_m8a_bc_textures(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- M8A: BC1-BC7 Compressed Textures ---\n");
    CHECK(dev.supportsBCTextureCompression, "supportsBCTextureCompression must be YES");

    /* 1. All 14 BC formats: create 16x16 mipmapped texture, B2T -> T2T -> T2B bit-exact */
    struct BcFmtCase {
        MTLPixelFormat fmt;
        const char *name;
        uint32_t bpb; /* bytes per 4x4 block */
    };
    const BcFmtCase cases[] = {
        { MTLPixelFormatBC1_RGBA,       "BC1_RGBA",       8 },
        { MTLPixelFormatBC1_RGBA_sRGB,  "BC1_RGBA_sRGB",  8 },
        { MTLPixelFormatBC2_RGBA,       "BC2_RGBA",      16 },
        { MTLPixelFormatBC2_RGBA_sRGB,  "BC2_RGBA_sRGB", 16 },
        { MTLPixelFormatBC3_RGBA,       "BC3_RGBA",      16 },
        { MTLPixelFormatBC3_RGBA_sRGB,  "BC3_RGBA_sRGB", 16 },
        { MTLPixelFormatBC4_RUnorm,     "BC4_RUnorm",     8 },
        { MTLPixelFormatBC4_RSnorm,     "BC4_RSnorm",     8 },
        { MTLPixelFormatBC5_RGUnorm,    "BC5_RGUnorm",   16 },
        { MTLPixelFormatBC5_RGSnorm,    "BC5_RGSnorm",   16 },
        { MTLPixelFormatBC6H_RGBFloat,  "BC6H_RGBFloat", 16 },
        { MTLPixelFormatBC6H_RGBUfloat, "BC6H_RGBUfloat",16 },
        { MTLPixelFormatBC7_RGBAUnorm,  "BC7_RGBAUnorm", 16 },
        { MTLPixelFormatBC7_RGBAUnorm_sRGB, "BC7_RGBAUnorm_sRGB", 16 },
    };

    for (const auto &c : cases) {
        const NSUInteger W = 16, H = 16;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:c.fmt
                                                                                      width:W
                                                                                     height:H
                                                                                  mipmapped:YES];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> t2 = [dev newTextureWithDescriptor:td];
        CHECK(t1 != nil && t2 != nil, "failed to create %s mipmapped texture", c.name);
        CHECK(t1.mipmapLevelCount == 5, "%s expected 5 mip levels, got %lu",
              c.name, (unsigned long)t1.mipmapLevelCount);

        /* Test mip 0 (16x16 -> 4x4 blocks) and mip 2 (4x4 -> 1x1 block) and mip 3 (2x2 -> 1x1 block) */
        const NSUInteger mipList[] = { 0, 2, 3 };
        for (NSUInteger mip : mipList) {
            const NSUInteger mw = std::max<NSUInteger>(1, W >> mip);
            const NSUInteger mh = std::max<NSUInteger>(1, H >> mip);
            const NSUInteger bw = (mw + 3) / 4;
            const NSUInteger bh = (mh + 3) / 4;
            const NSUInteger bpr = bw * c.bpb;
            const NSUInteger total = bpr * bh;

            id<MTLBuffer> srcBuf = [dev newBufferWithLength:std::max<NSUInteger>(total, 256)
                                                    options:MTLResourceStorageModeShared];
            id<MTLBuffer> dstBuf = [dev newBufferWithLength:std::max<NSUInteger>(total, 256)
                                                    options:MTLResourceStorageModeShared];
            uint8_t *sp = static_cast<uint8_t *>(srcBuf.contents);
            for (NSUInteger k = 0; k < total; ++k) {
                sp[k] = static_cast<uint8_t>((k * 37u + mip * 13u + c.bpb) & 0xFFu);
            }
            memset(dstBuf.contents, 0xCC, total);

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromBuffer:srcBuf
                    sourceOffset:0
               sourceBytesPerRow:bpr
             sourceBytesPerImage:total
                      sourceSize:MTLSizeMake(mw, mh, 1)
                       toTexture:t1
                destinationSlice:0
                destinationLevel:mip
               destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit copyFromTexture:t1
                      sourceSlice:0
                      sourceLevel:mip
                     sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake(mw, mh, 1)
                        toTexture:t2
                 destinationSlice:0
                 destinationLevel:mip
                destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit copyFromTexture:t2
                      sourceSlice:0
                      sourceLevel:mip
                     sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake(mw, mh, 1)
                         toBuffer:dstBuf
                destinationOffset:0
           destinationBytesPerRow:bpr
         destinationBytesPerImage:total];
            [blit endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            CHECK(cb.status == MTLCommandBufferStatusCompleted,
                  "%s mip %lu blit failed: %s", c.name, (unsigned long)mip,
                  cb.error ? cb.error.localizedDescription.UTF8String : "none");
            CHECK(memcmp(srcBuf.contents, dstBuf.contents, total) == 0,
                  "%s mip %lu B2T->T2T->T2B data mismatch", c.name, (unsigned long)mip);
        }
    }
    printf("  [OK] All 14 BC formats mipmapped B2T->T2T->T2B bit-exact\n");

    /* 2. GPU shader sampling on BC1 (red), BC3 (green, a=0.5), BC4 (r=0.75), BC5 (rg=0.5,1.0),
     *    BC7 (white), NPOT mipmapped BC1 (68x52), BC1 2DArray, and BC1 Cube! */
    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "kernel void k_sample_bc(texture2d<float> t_bc1 [[texture(0)]],\n"
         "                        texture2d<float> t_bc3 [[texture(1)]],\n"
         "                        texture2d<float> t_bc4 [[texture(2)]],\n"
         "                        texture2d<float> t_bc5 [[texture(3)]],\n"
         "                        texture2d<float> t_bc7 [[texture(4)]],\n"
         "                        texture2d<float> t_npot [[texture(5)]],\n"
         "                        texture2d_array<float> t_arr [[texture(6)]],\n"
         "                        texturecube<float> t_cube [[texture(7)]],\n"
         "                        device float4 *out [[buffer(0)]],\n"
         "                        uint gid [[thread_position_in_grid]]) {\n"
         "    if (gid != 0) return;\n"
         "    constexpr sampler s(filter::nearest, mip_filter::nearest);\n"
         "    out[0] = t_bc1.sample(s, float2(0.5, 0.5), level(0));\n"
         "    out[1] = t_bc3.sample(s, float2(0.5, 0.5), level(0));\n"
         "    out[2] = t_bc4.sample(s, float2(0.5, 0.5), level(0));\n"
         "    out[3] = t_bc5.sample(s, float2(0.5, 0.5), level(0));\n"
         "    out[4] = t_bc7.sample(s, float2(0.5, 0.5), level(0));\n"
         "    out[5] = t_npot.sample(s, float2(0.5, 0.5), level(2));\n"
         "    out[6] = t_arr.sample(s, float2(0.5, 0.5), 1, level(0));\n"
         "    out[7] = t_cube.sample(s, float3(0.0, 0.0, 1.0), level(0));\n"
         "}\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    CHECK(lib != nil, "BC shader compile failed: %s", err ? err.localizedDescription.UTF8String : "nil");
    id<MTLFunction> fn = [lib newFunctionWithName:@"k_sample_bc"];
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
    CHECK(pso != nil, "BC PSO failed: %s", err ? err.localizedDescription.UTF8String : "nil");

    auto make_bc1_block = [](uint16_t c0, uint16_t c1, uint8_t out[8]) {
        out[0] = c0 & 0xFF; out[1] = (c0 >> 8) & 0xFF;
        out[2] = c1 & 0xFF; out[3] = (c1 >> 8) & 0xFF;
        out[4] = out[5] = out[6] = out[7] = 0; /* all pick c0 */
    };
    auto fill_2d_bc = [&](MTLPixelFormat fmt, NSUInteger w, NSUInteger h, BOOL mip,
                          const uint8_t *blk, size_t bpb) -> id<MTLTexture> {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                                      width:w
                                                                                     height:h
                                                                                  mipmapped:mip];
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        if (!t) return nil;
        for (NSUInteger lv = 0; lv < t.mipmapLevelCount; ++lv) {
            NSUInteger mw = std::max<NSUInteger>(1, w >> lv);
            NSUInteger mh = std::max<NSUInteger>(1, h >> lv);
            NSUInteger bw = (mw + 3) / 4;
            NSUInteger bh = (mh + 3) / 4;
            std::vector<uint8_t> buf(bw * bh * bpb);
            for (NSUInteger i = 0; i < bw * bh; ++i) {
                memcpy(buf.data() + i * bpb, blk, bpb);
            }
            [t replaceRegion:MTLRegionMake2D(0, 0, mw, mh)
                 mipmapLevel:lv
                   withBytes:buf.data()
                 bytesPerRow:bw * bpb];
        }
        return t;
    };

    uint8_t blkRed[8]; make_bc1_block(0xF800, 0x001F, blkRed);
    uint8_t blkBlue[8]; make_bc1_block(0x001F, 0x0000, blkBlue);
    uint8_t blkGreen[8]; make_bc1_block(0x07E0, 0x0000, blkGreen);
    uint8_t blkBc3[16] = { 0x80, 0x40, 0,0,0,0,0,0 };
    make_bc1_block(0x07E0, 0x0000, blkBc3 + 8);
    uint8_t blkBc4[8] = { 0xC0, 0x40, 0,0,0,0,0,0 };
    uint8_t blkBc5[16] = { 0x80, 0x40, 0,0,0,0,0,0,  0xFF, 0x40, 0,0,0,0,0,0 };
    uint8_t blkBc7[16] = { 0xC0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                           0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };

    id<MTLTexture> tBc1 = fill_2d_bc(MTLPixelFormatBC1_RGBA, 16, 16, NO, blkRed, 8);
    id<MTLTexture> tBc3 = fill_2d_bc(MTLPixelFormatBC3_RGBA, 16, 16, NO, blkBc3, 16);
    id<MTLTexture> tBc4 = fill_2d_bc(MTLPixelFormatBC4_RUnorm, 16, 16, NO, blkBc4, 8);
    id<MTLTexture> tBc5 = fill_2d_bc(MTLPixelFormatBC5_RGUnorm, 16, 16, NO, blkBc5, 16);
    id<MTLTexture> tBc7 = fill_2d_bc(MTLPixelFormatBC7_RGBAUnorm, 16, 16, NO, blkBc7, 16);
    id<MTLTexture> tNpot = fill_2d_bc(MTLPixelFormatBC1_RGBA, 68, 52, YES, blkGreen, 8);

    /* BC1 2DArray (slice 0=red, slice 1=blue) */
    MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBC1_RGBA
                                                                                  width:16 height:16 mipmapped:NO];
    ad.textureType = MTLTextureType2DArray;
    ad.arrayLength = 2;
    ad.storageMode = MTLStorageModeShared;
    id<MTLTexture> tArr = [dev newTextureWithDescriptor:ad];
    CHECK(tArr != nil, "failed to create BC1 2DArray");
    {
        std::vector<uint8_t> s0(16 * 8), s1(16 * 8);
        for (int i = 0; i < 16; ++i) {
            memcpy(s0.data() + i * 8, blkRed, 8);
            memcpy(s1.data() + i * 8, blkBlue, 8);
        }
        [tArr replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:0
                  withBytes:s0.data() bytesPerRow:32 bytesPerImage:128];
        [tArr replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:1
                  withBytes:s1.data() bytesPerRow:32 bytesPerImage:128];
    }

    /* BC1 Cube (+Z = face 4 = green, others red) */
    MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatBC1_RGBA
                                                                                     size:16 mipmapped:NO];
    cd.storageMode = MTLStorageModeShared;
    id<MTLTexture> tCube = [dev newTextureWithDescriptor:cd];
    CHECK(tCube != nil, "failed to create BC1 Cube");
    for (NSUInteger f = 0; f < 6; ++f) {
        std::vector<uint8_t> sb(16 * 8);
        for (int i = 0; i < 16; ++i) {
            memcpy(sb.data() + i * 8, (f == 4) ? blkGreen : blkRed, 8);
        }
        [tCube replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:f
                   withBytes:sb.data() bytesPerRow:32 bytesPerImage:128];
    }

    /* Verify getBytes: round-trip on Shared BC1 texture */
    {
        uint8_t rb[128] = {};
        [tBc1 getBytes:rb bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0];
        CHECK(memcmp(rb, blkRed, 8) == 0, "BC1 getBytes: round-trip mismatch");
    }

    id<MTLBuffer> outBuf = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
    memset(outBuf.contents, 0, 256);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:pso];
    [ce setTexture:tBc1 atIndex:0];
    [ce setTexture:tBc3 atIndex:1];
    [ce setTexture:tBc4 atIndex:2];
    [ce setTexture:tBc5 atIndex:3];
    [ce setTexture:tBc7 atIndex:4];
    [ce setTexture:tNpot atIndex:5];
    [ce setTexture:tArr atIndex:6];
    [ce setTexture:tCube atIndex:7];
    [ce setBuffer:outBuf offset:0 atIndex:0];
    [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [ce endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted, "BC sample dispatch failed");

    const float *o = static_cast<const float *>(outBuf.contents);
    auto near = [](float a, float b, float eps = 0.02f) { return fabsf(a - b) <= eps; };
    printf("  BC1=(%.2f,%.2f,%.2f,%.2f) BC3=(%.2f,%.2f,%.2f,%.2f) BC4=%.2f BC5=(%.2f,%.2f)\n",
           o[0], o[1], o[2], o[3], o[4], o[5], o[6], o[7], o[8], o[12], o[13]);
    printf("  BC7=(%.2f,%.2f,%.2f,%.2f) NPOT_m2=(%.2f,%.2f,%.2f) Arr1=(%.2f,%.2f,%.2f) Cube+Z=(%.2f,%.2f,%.2f)\n",
           o[16], o[17], o[18], o[19], o[20], o[21], o[22], o[24], o[25], o[26], o[28], o[29], o[30]);
    CHECK(near(o[0], 1.f) && near(o[1], 0.f) && near(o[2], 0.f) && near(o[3], 1.f), "BC1 sample wrong");
    CHECK(near(o[4], 0.f) && near(o[5], 1.f) && near(o[6], 0.f) && near(o[7], 128.f/255.f), "BC3 sample wrong");
    CHECK(near(o[8], 192.f/255.f), "BC4 sample wrong");
    CHECK(near(o[12], 128.f/255.f) && near(o[13], 1.f), "BC5 sample wrong");
    CHECK(near(o[16], 1.f) && near(o[17], 1.f) && near(o[18], 1.f) && near(o[19], 1.f), "BC7 sample wrong");
    CHECK(near(o[20], 0.f) && near(o[21], 1.f) && near(o[22], 0.f), "BC1 NPOT mip2 sample wrong");
    CHECK(near(o[24], 0.f) && near(o[25], 0.f) && near(o[26], 1.f), "BC1 2DArray slice 1 sample wrong");
    CHECK(near(o[28], 0.f) && near(o[29], 1.f) && near(o[30], 0.f), "BC1 Cube +Z sample wrong");
    printf("[PASS] M8A BC1-BC7 compressed textures verified\n");
    return true;
}

/* ==========================================================================
 * M8B: Depth/Stencil & MSAA Blit, Depth24Unorm_Stencil8, Sampleable Array Depth
 * ========================================================================== */
static bool test_m8b_depth_stencil_blit(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- M8B: Depth/Stencil & MSAA Blit + D24S8 + Sampleable Array Depth ---\n");
    CHECK(dev.isDepth24Stencil8PixelFormatSupported, "isDepth24Stencil8PixelFormatSupported must be YES");

    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct V { float4 pos [[position]]; };\n"
         "vertex V vs_z(uint vid [[vertex_id]], constant float &zval [[buffer(0)]]) {\n"
         "    const float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
         "    V o; o.pos = float4(p[vid], zval, 1.0); return o;\n"
         "}\n"
         "fragment float4 fs_white(V in [[stage_in]]) { return float4(0.25, 0.5, 0.75, 1.0); }\n"
         "kernel void k_read_ds(depth2d<float> d24 [[texture(0)]],\n"
         "                      texture2d<uint> s24 [[texture(1)]],\n"
         "                      depth2d_array<float> dArr [[texture(2)]],\n"
         "                      device float *outF [[buffer(0)]],\n"
         "                      device uint *outU [[buffer(1)]],\n"
         "                      uint gid [[thread_position_in_grid]]) {\n"
         "    if (gid != 0) return;\n"
         "    constexpr sampler s(filter::nearest);\n"
         "    outF[0] = d24.sample(s, float2(0.5, 0.5));\n"
         "    outU[0] = s24.read(uint2(16, 16)).x;\n"
         "    outF[1] = dArr.sample(s, float2(0.5, 0.5), 0);\n"
         "    outF[2] = dArr.sample(s, float2(0.5, 0.5), 1);\n"
         "}\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    CHECK(lib != nil, "M8B shader compile failed: %s", err ? err.localizedDescription.UTF8String : "nil");

    /* 1. Depth24Unorm_Stencil8 render + D24/S8 T2B -> B2T -> T2T -> sample + X24_Stencil8 view */
    MTLTextureDescriptor *d24Desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth24Unorm_Stencil8
                                                                                       width:32 height:32 mipmapped:NO];
    d24Desc.storageMode = MTLStorageModePrivate;
    d24Desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    id<MTLTexture> ds1 = [dev newTextureWithDescriptor:d24Desc];
    id<MTLTexture> ds2 = [dev newTextureWithDescriptor:d24Desc];
    id<MTLTexture> ds3 = [dev newTextureWithDescriptor:d24Desc];
    CHECK(ds1 && ds2 && ds3, "failed to create Depth24Unorm_Stencil8 textures");

    MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_z"];
    rpd.fragmentFunction = nil;
    rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth24Unorm_Stencil8;
    rpd.stencilAttachmentPixelFormat = MTLPixelFormatDepth24Unorm_Stencil8;
    id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    CHECK(rpso != nil, "D24S8 depth-only PSO failed: %s", err ? err.localizedDescription.UTF8String : "nil");

    MTLDepthStencilDescriptor *dsd = [[MTLDepthStencilDescriptor alloc] init];
    dsd.depthCompareFunction = MTLCompareFunctionAlways;
    dsd.depthWriteEnabled = YES;
    MTLStencilDescriptor *sd = [[MTLStencilDescriptor alloc] init];
    sd.stencilCompareFunction = MTLCompareFunctionAlways;
    sd.depthStencilPassOperation = MTLStencilOperationReplace;
    dsd.frontFaceStencil = sd;
    dsd.backFaceStencil = sd;
    id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

    /* 2. Depth32Float 2DArray (2 slices cleared to 0.25 & 0.75) */
    MTLTextureDescriptor *daDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                      width:32 height:32 mipmapped:NO];
    daDesc.textureType = MTLTextureType2DArray;
    daDesc.arrayLength = 2;
    daDesc.storageMode = MTLStorageModePrivate;
    daDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> dArr = [dev newTextureWithDescriptor:daDesc];
    CHECK(dArr != nil, "failed to create Depth32Float 2DArray");

    id<MTLBuffer> d24Buf = [dev newBufferWithLength:32 * 32 * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> s8Buf = [dev newBufferWithLength:32 * 32 options:MTLResourceStorageModeShared];
    memset(d24Buf.contents, 0, 32 * 32 * 4);
    memset(s8Buf.contents, 0, 32 * 32);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.depthAttachment.texture = ds1;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionStore;
        rp.depthAttachment.clearDepth = 1.0;
        rp.stencilAttachment.texture = ds1;
        rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.storeAction = MTLStoreActionStore;
        rp.stencilAttachment.clearStencil = 0;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:rpso];
        [re setDepthStencilState:dss];
        [re setStencilReferenceValue:0x5A];
        float zval = 0.25f;
        [re setVertexBytes:&zval length:sizeof(zval) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
    }
    /* Clear Depth32Float 2DArray slice 0 = 0.25, slice 1 = 0.75 */
    for (NSUInteger sl = 0; sl < 2; ++sl) {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.depthAttachment.texture = dArr;
        rp.depthAttachment.slice = sl;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionStore;
        rp.depthAttachment.clearDepth = (sl == 0) ? 0.25 : 0.75;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re endEncoding];
    }
    /* Blit ds1 -> d24Buf (Depth) + s8Buf (Stencil) -> ds2 -> ds3 */
    {
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:ds1 sourceSlice:0 sourceLevel:0
               sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(32, 32, 1)
                   toBuffer:d24Buf destinationOffset:0
     destinationBytesPerRow:32 * 4 destinationBytesPerImage:32 * 32 * 4
                    options:MTLBlitOptionDepthFromDepthStencil];
        [bl copyFromTexture:ds1 sourceSlice:0 sourceLevel:0
               sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(32, 32, 1)
                   toBuffer:s8Buf destinationOffset:0
     destinationBytesPerRow:32 destinationBytesPerImage:32 * 32
                    options:MTLBlitOptionStencilFromDepthStencil];
        [bl copyFromBuffer:d24Buf sourceOffset:0 sourceBytesPerRow:32 * 4 sourceBytesPerImage:32 * 32 * 4
                sourceSize:MTLSizeMake(32, 32, 1)
                 toTexture:ds2 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)
                   options:MTLBlitOptionDepthFromDepthStencil];
        [bl copyFromBuffer:s8Buf sourceOffset:0 sourceBytesPerRow:32 sourceBytesPerImage:32 * 32
                sourceSize:MTLSizeMake(32, 32, 1)
                 toTexture:ds2 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)
                   options:MTLBlitOptionStencilFromDepthStencil];
        [bl copyFromTexture:ds2 sourceSlice:0 sourceLevel:0
               sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(32, 32, 1)
                  toTexture:ds3 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [bl endEncoding];
    }

    id<MTLTexture> s24View = [ds3 newTextureViewWithPixelFormat:MTLPixelFormatX24_Stencil8];
    CHECK(s24View != nil, "X24_Stencil8 texture view creation failed");

    id<MTLComputePipelineState> readPso =
        [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k_read_ds"] error:&err];
    CHECK(readPso != nil, "k_read_ds PSO failed: %s", err ? err.localizedDescription.UTF8String : "nil");
    id<MTLBuffer> outF = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
    id<MTLBuffer> outU = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
    {
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:readPso];
        [ce setTexture:ds3 atIndex:0];
        [ce setTexture:s24View atIndex:1];
        [ce setTexture:dArr atIndex:2];
        [ce setBuffer:outF offset:0 atIndex:0];
        [ce setBuffer:outU offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce endEncoding];
    }
    [cb commit];
    [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted, "M8B DS CB failed: %s",
          cb.error ? cb.error.localizedDescription.UTF8String : "none");

    uint32_t packedD24 = static_cast<const uint32_t *>(d24Buf.contents)[16 * 32 + 16] & 0xFFFFFFu;
    uint8_t readS8 = static_cast<const uint8_t *>(s8Buf.contents)[16 * 32 + 16];
    const float *fOut = static_cast<const float *>(outF.contents);
    const uint32_t *uOut = static_cast<const uint32_t *>(outU.contents);
    printf("  D24 T2B=0x%06x (~%.4f) S8 T2B=0x%02x | sampled D24=%.4f X24_S8=0x%02x | dArr=(%.3f, %.3f)\n",
           packedD24, packedD24 / 16777215.0, readS8, fOut[0], uOut[0], fOut[1], fOut[2]);
    CHECK(fabs(packedD24 / 16777215.0 - 0.25) < 0.002, "D24 T2B depth wrong");
    CHECK(readS8 == 0x5A, "S8 T2B stencil wrong (0x%02x)", readS8);
    CHECK(fabsf(fOut[0] - 0.25f) < 0.002f, "sampled D24 after B2T+T2T wrong");
    CHECK(uOut[0] == 0x5A, "X24_Stencil8 view sample wrong (0x%x)", uOut[0]);
    CHECK(fabsf(fOut[1] - 0.25f) < 0.002f && fabsf(fOut[2] - 0.75f) < 0.002f, "Depth32Float 2DArray wrong");

    /* 3. MSAA 4x T2T Blit copy */
    MTLTextureDescriptor *msDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:32 height:32 mipmapped:NO];
    msDesc.textureType = MTLTextureType2DMultisample;
    msDesc.sampleCount = 4;
    msDesc.storageMode = MTLStorageModePrivate;
    msDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> ms1 = [dev newTextureWithDescriptor:msDesc];
    id<MTLTexture> ms2 = [dev newTextureWithDescriptor:msDesc];
    MTLTextureDescriptor *resDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                       width:32 height:32 mipmapped:NO];
    resDesc.storageMode = MTLStorageModeShared;
    resDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> resTex = [dev newTextureWithDescriptor:resDesc];

    MTLRenderPipelineDescriptor *mrpd = [[MTLRenderPipelineDescriptor alloc] init];
    mrpd.vertexFunction = [lib newFunctionWithName:@"vs_z"];
    mrpd.fragmentFunction = [lib newFunctionWithName:@"fs_white"];
    mrpd.rasterSampleCount = 4;
    mrpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> mpso = [dev newRenderPipelineStateWithDescriptor:mrpd error:&err];
    CHECK(mpso != nil, "MSAA 4x PSO failed");

    cb = [q commandBuffer];
    {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = ms1;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:mpso];
        float z0 = 0.0f;
        [re setVertexBytes:&z0 length:sizeof(z0) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
    }
    {
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:ms1 sourceSlice:0 sourceLevel:0
               sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(32, 32, 1)
                  toTexture:ms2 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [bl endEncoding];
    }
    {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = ms2;
        rp.colorAttachments[0].resolveTexture = resTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
        rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re endEncoding];
    }
    [cb commit];
    [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted, "MSAA 4x T2T CB failed");
    uint8_t px[4] = {};
    [resTex getBytes:px bytesPerRow:32 * 4 fromRegion:MTLRegionMake2D(16, 16, 1, 1) mipmapLevel:0];
    printf("  MSAA 4x T2T -> resolve px=(%u,%u,%u,%u)\n", px[0], px[1], px[2], px[3]);
    CHECK(abs((int)px[0] - 64) <= 2 && abs((int)px[1] - 128) <= 2 && abs((int)px[2] - 191) <= 2,
          "MSAA 4x T2T copy pixel mismatch");
    printf("[PASS] M8B Depth/Stencil & MSAA Blit + D24S8 + Sampleable Array Depth verified\n");
    return true;
}

/* ==========================================================================
 * M8C: Real MTLArgumentEncoder & Tier 1/2 Argument Buffers (Compute & Render)
 * ========================================================================== */
static bool test_m8c_argument_buffers(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- M8C: Real MTLArgumentEncoder & Tier 1/2 Argument Buffers ---\n");
    CHECK(dev.argumentBuffersSupport == MTLArgumentBuffersTier2, "argumentBuffersSupport must be Tier 2");

    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct ComputeArgs {\n"
         "    texture2d<float> tex0 [[id(0)]];\n"
         "    sampler smp [[id(1)]];\n"
         "    device float *outBuf [[id(2)]];\n"
         "    constant float *inBuf [[id(3)]];\n"
         "    array<texture2d<float>, 2> texArr [[id(4)]];\n"
         "    float scale [[id(6)]];\n"
         "    texture2d<float> maybeNull [[id(7)]];\n"
         "    texture2d<uint, access::read_write> rwTex [[id(8)]];\n"
         "};\n"
         "kernel void k_argbuf(constant ComputeArgs &a [[buffer(0)]],\n"
         "                     uint gid [[thread_position_in_grid]]) {\n"
         "    if (gid != 0) return;\n"
         "    float4 c0 = a.tex0.sample(a.smp, float2(0.5, 0.5));\n"
         "    float4 c1 = a.texArr[0].sample(a.smp, float2(0.5, 0.5));\n"
         "    float4 c2 = a.texArr[1].sample(a.smp, float2(0.5, 0.5));\n"
         "    float nullFlag = is_null_texture(a.maybeNull) ? 1.0f : 0.0f;\n"
         "    a.outBuf[0] = (c0.r + c1.g + c2.b + a.inBuf[0]) * a.scale;\n"
         "    a.outBuf[1] = nullFlag;\n"
         "    a.rwTex.write(uint4(0x12345678u, 0, 0, 0), uint2(2, 2));\n"
         "}\n"
         "struct DirectM3Args {\n"
         "    texture2d<float> tex;\n"
         "    sampler smp;\n"
         "    device float *outBuf;\n"
         "    float bias;\n"
         "};\n"
         "kernel void k_direct_m3(constant DirectM3Args &a [[buffer(0)]],\n"
         "                        uint gid [[thread_position_in_grid]]) {\n"
         "    if (gid != 0) return;\n"
         "    float4 c = a.tex.sample(a.smp, float2(0.5, 0.5));\n"
         "    a.outBuf[0] = c.r * 10.0f + a.bias;\n"
         "}\n"
         "struct V { float4 pos [[position]]; float2 uv; };\n"
         "vertex V vs_arg(uint vid [[vertex_id]]) {\n"
         "    const float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
         "    V o; o.pos = float4(p[vid], 0, 1); o.uv = float2(0.5, 0.5); return o;\n"
         "}\n"
         "struct FragArgs {\n"
         "    texture2d<float> tex [[id(0)]];\n"
         "    sampler smp [[id(1)]];\n"
         "    float4 tint [[id(2)]];\n"
         "};\n"
         "fragment float4 fs_arg(V in [[stage_in]], constant FragArgs &a [[buffer(0)]]) {\n"
         "    return a.tex.sample(a.smp, in.uv) * a.tint;\n"
         "}\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    CHECK(lib != nil, "M8C shader compile failed: %s", err ? err.localizedDescription.UTF8String : "nil");

    /* Helper: solid 8x8 RGBA8Unorm texture */
    auto make_solid_tex = [&](uint8_t r, uint8_t g, uint8_t b, uint8_t a) -> id<MTLTexture> {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:8 height:8 mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[8 * 8 * 4];
        for (int i = 0; i < 64; ++i) { px[i*4]=r; px[i*4+1]=g; px[i*4+2]=b; px[i*4+3]=a; }
        [t replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:px bytesPerRow:32];
        return t;
    };

    /* Also create an IOSurface-backed texture to test useResource: shadow sync */
    NSDictionary *ioProps = @{
        (id)kIOSurfaceWidth: @8, (id)kIOSurfaceHeight: @8,
        (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @32,
        (id)kIOSurfacePixelFormat: @(0x42475241u), /* 'BGRA' */
    };
    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)ioProps);
    CHECK(surf != nullptr, "IOSurfaceCreate failed");
    IOSurfaceLock(surf, 0, nullptr);
    uint8_t *sp = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(surf));
    for (int i = 0; i < 64; ++i) { sp[i*4]=0; sp[i*4+1]=0; sp[i*4+2]=255; sp[i*4+3]=255; } /* R=1 in BGRA */
    IOSurfaceUnlock(surf, 0, nullptr);
    MTLTextureDescriptor *ioTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                    width:8 height:8 mipmapped:NO];
    ioTd.storageMode = MTLStorageModeShared;
    ioTd.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> t0 = [dev newTextureWithDescriptor:ioTd iosurface:surf plane:0];
    CFRelease(surf);

    id<MTLTexture> t1 = make_solid_tex(0, 255, 0, 255); /* G=1 */
    id<MTLTexture> t2 = make_solid_tex(0, 0, 255, 255); /* B=1 */

    MTLTextureDescriptor *rwTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint
                                                                                    width:8 height:8 mipmapped:NO];
    rwTd.storageMode = MTLStorageModeShared;
    rwTd.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> rwTex = [dev newTextureWithDescriptor:rwTd];

    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
    sd.minFilter = MTLSamplerMinMagFilterNearest;
    sd.magFilter = MTLSamplerMinMagFilterNearest;
    sd.supportArgumentBuffers = YES;
    id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];

    id<MTLBuffer> inBuf = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
    id<MTLBuffer> outBuf = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
    static_cast<float *>(inBuf.contents)[0] = 2.0f;
    memset(outBuf.contents, 0, 64);

    /* 1. Compute via newArgumentEncoderWithBufferIndex: */
    id<MTLFunction> kfn = [lib newFunctionWithName:@"k_argbuf"];
    id<MTLComputePipelineState> kpso = [dev newComputePipelineStateWithFunction:kfn error:&err];
    CHECK(kpso != nil, "k_argbuf PSO failed: %s", err ? err.localizedDescription.UTF8String : "nil");
    id<MTLArgumentEncoder> enc = [kfn newArgumentEncoderWithBufferIndex:0];
    CHECK(enc != nil && enc.encodedLength >= 56, "newArgumentEncoderWithBufferIndex:0 failed (enc=%p len=%lu)",
          (__bridge void *)enc, (unsigned long)enc.encodedLength);
    id<MTLBuffer> argBuf = [dev newBufferWithLength:enc.encodedLength options:MTLResourceStorageModeShared];
    [enc setArgumentBuffer:argBuf offset:0];
    [enc setTexture:t0 atIndex:0];
    [enc setSamplerState:smp atIndex:1];
    [enc setBuffer:outBuf offset:0 atIndex:2];
    [enc setBuffer:inBuf offset:0 atIndex:3];
    id<MTLTexture> arrTex[2] = { t1, t2 };
    [enc setTextures:arrTex withRange:NSMakeRange(4, 2)];
    float *scalePtr = static_cast<float *>([enc constantDataAtIndex:6]);
    CHECK(scalePtr != nullptr, "constantDataAtIndex:6 returned null");
    *scalePtr = 4.0f;
    [enc setTexture:nil atIndex:7];
    [enc setTexture:rwTex atIndex:8];

    id<MTLCommandBuffer> cb = [q commandBuffer];
    {
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:kpso];
        [ce useResource:t0 usage:MTLResourceUsageRead];
        [ce useResource:t1 usage:MTLResourceUsageRead];
        [ce useResource:t2 usage:MTLResourceUsageRead];
        [ce useResource:inBuf usage:MTLResourceUsageRead];
        [ce useResource:outBuf usage:MTLResourceUsageWrite];
        [ce useResource:rwTex usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        [ce setBuffer:argBuf offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce endEncoding];
    }
    [cb commit];
    [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted, "k_argbuf CB failed");
    float r0 = static_cast<const float *>(outBuf.contents)[0];
    float r1 = static_cast<const float *>(outBuf.contents)[1];
    uint32_t rwVal = 0;
    [rwTex getBytes:&rwVal bytesPerRow:32 fromRegion:MTLRegionMake2D(2, 2, 1, 1) mipmapLevel:0];
    printf("  Compute ArgBuf: val=%.2f (expect 20.00), nullFlag=%.1f (expect 1.0), rwTex=0x%08x\n",
           r0, r1, rwVal);
    CHECK(fabsf(r0 - 20.0f) < 0.05f, "Compute ArgBuf result wrong (%.3f)", r0);
    CHECK(fabsf(r1 - 1.0f) < 0.01f, "Compute ArgBuf is_null_texture wrong (%.3f)", r1);
    CHECK(rwVal == 0x12345678u, "Compute ArgBuf rwTex write wrong (0x%08x)", rwVal);

    /* 2. Compute via newArgumentEncoderWithArguments: AND direct Metal 3 gpuResourceID */
    id<MTLFunction> dm3fn = [lib newFunctionWithName:@"k_direct_m3"];
    id<MTLComputePipelineState> dm3pso = [dev newComputePipelineStateWithFunction:dm3fn error:&err];
    CHECK(dm3pso != nil, "k_direct_m3 PSO failed: %s", err ? err.localizedDescription.UTF8String : "nil");

    MTLArgumentDescriptor *d0 = [MTLArgumentDescriptor argumentDescriptor];
    d0.dataType = MTLDataTypeTexture; d0.index = 0;
    MTLArgumentDescriptor *d1 = [MTLArgumentDescriptor argumentDescriptor];
    d1.dataType = MTLDataTypeSampler; d1.index = 1;
    MTLArgumentDescriptor *d2 = [MTLArgumentDescriptor argumentDescriptor];
    d2.dataType = MTLDataTypePointer; d2.index = 2;
    MTLArgumentDescriptor *d3 = [MTLArgumentDescriptor argumentDescriptor];
    d3.dataType = MTLDataTypeFloat; d3.index = 3;
    id<MTLArgumentEncoder> descEnc = [dev newArgumentEncoderWithArguments:@[d0, d1, d2, d3]];
    CHECK(descEnc != nil && descEnc.encodedLength >= 28, "newArgumentEncoderWithArguments failed");
    id<MTLBuffer> m3Out = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
    id<MTLBuffer> descArgBuf = [dev newBufferWithLength:descEnc.encodedLength options:MTLResourceStorageModeShared];
    [descEnc setArgumentBuffer:descArgBuf offset:0];
    [descEnc setTexture:t0 atIndex:0];
    [descEnc setSamplerState:smp atIndex:1];
    [descEnc setBuffer:m3Out offset:0 atIndex:2];
    *static_cast<float *>([descEnc constantDataAtIndex:3]) = 7.5f;

    /* Also test direct raw Metal 3 struct without MTLArgumentEncoder! */
    struct RawM3 { uint64_t texId; uint64_t smpId; uint64_t outVa; float bias; uint32_t pad; };
    id<MTLBuffer> rawOut = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
    id<MTLBuffer> rawArgBuf = [dev newBufferWithLength:sizeof(RawM3) options:MTLResourceStorageModeShared];
    auto *rm = static_cast<RawM3 *>(rawArgBuf.contents);
    rm->texId = t0.gpuResourceID._impl;
    rm->smpId = smp.gpuResourceID._impl;
    rm->outVa = rawOut.gpuAddress;
    rm->bias = 3.25f;

    cb = [q commandBuffer];
    {
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:dm3pso];
        [ce setBuffer:descArgBuf offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce setBuffer:rawArgBuf offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce endEncoding];
    }
    [cb commit];
    [cb waitUntilCompleted];
    float vDesc = static_cast<const float *>(m3Out.contents)[0];
    float vRaw = static_cast<const float *>(rawOut.contents)[0];
    printf("  Descriptor ArgEnc=%.2f (expect 17.50) | Direct M3 gpuResourceID=%.2f (expect 13.25)\n",
           vDesc, vRaw);
    CHECK(fabsf(vDesc - 17.5f) < 0.05f, "newArgumentEncoderWithArguments result wrong");
    CHECK(fabsf(vRaw - 13.25f) < 0.05f, "Direct Metal 3 gpuResourceID result wrong");

    /* 3. Render Fragment shader via newArgumentEncoderWithBufferIndex: */
    id<MTLFunction> fsFn = [lib newFunctionWithName:@"fs_arg"];
    MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_arg"];
    rpd.fragmentFunction = fsFn;
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    CHECK(rpso != nil, "fs_arg render PSO failed: %s", err ? err.localizedDescription.UTF8String : "nil");
    id<MTLArgumentEncoder> fsEnc = [fsFn newArgumentEncoderWithBufferIndex:0];
    CHECK(fsEnc != nil, "fs_arg newArgumentEncoderWithBufferIndex:0 failed");
    id<MTLBuffer> fsArgBuf = [dev newBufferWithLength:fsEnc.encodedLength options:MTLResourceStorageModeShared];
    [fsEnc setArgumentBuffer:fsArgBuf offset:0];
    [fsEnc setTexture:t1 atIndex:0]; /* G=1 */
    [fsEnc setSamplerState:smp atIndex:1];
    float *tint = static_cast<float *>([fsEnc constantDataAtIndex:2]);
    CHECK(tint != nullptr, "fs_arg constantDataAtIndex:2 null");
    tint[0] = 1.0f; tint[1] = 0.5f; tint[2] = 1.0f; tint[3] = 1.0f;

    MTLTextureDescriptor *rtTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                    width:16 height:16 mipmapped:NO];
    rtTd.storageMode = MTLStorageModeShared;
    rtTd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:rtTd];
    cb = [q commandBuffer];
    {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:rpso];
        [re useResource:t1 usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [re setFragmentBuffer:fsArgBuf offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
    }
    [cb commit];
    [cb waitUntilCompleted];
    uint8_t rpx[4] = {};
    [rt getBytes:rpx bytesPerRow:64 fromRegion:MTLRegionMake2D(8, 8, 1, 1) mipmapLevel:0];
    printf("  Render FS ArgBuf px=(%u,%u,%u,%u) (expect 0,128,0,255)\n", rpx[0], rpx[1], rpx[2], rpx[3]);
    CHECK(rpx[0] == 0 && abs((int)rpx[1] - 128) <= 2 && rpx[2] == 0 && rpx[3] == 255,
          "Render FS ArgBuf pixel mismatch");
    printf("[PASS] M8C MTLArgumentEncoder & Tier 1/2 Argument Buffers verified\n");
    return true;
}

/* ==========================================================================
 * M8D + Blender EEVEE Next: 8x MSAA, image_atomic (CS/PS), argbuf atomic RMW,
 * texture_buffer txs+read, pull-model interpolation, >16 texture slots (slot 42)
 * ========================================================================== */
static bool test_m8d_and_blender_features(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- M8D + Blender EEVEE Next Features ---\n");
    CHECK([dev supportsTextureSampleCount:8], "supportsTextureSampleCount:8 must be YES");
    CHECK(dev.supportsPullModelInterpolation, "supportsPullModelInterpolation must be YES");

    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct AtomicArg { device atomic_uint *ctr [[id(0)]]; };\n"
         "kernel void k_atomics_and_tbuf(texture2d<uint, access::read_write> img [[texture(0)]],\n"
         "                               texture_buffer<float, access::read> tbuf [[texture(42)]],\n"
         "                               constant AtomicArg &ab [[buffer(0)]],\n"
         "                               device uint *outInfo [[buffer(1)]],\n"
         "                               uint gid [[thread_position_in_grid]]) {\n"
         "    img.atomic_fetch_add(uint2(1, 1), 3u);\n"
         "    atomic_fetch_add_explicit(ab.ctr, 5u, memory_order_relaxed);\n"
         "    if (gid == 0) {\n"
         "        outInfo[0] = tbuf.get_width();\n"
         "        outInfo[1] = uint(tbuf.read(7u).x + 0.5f);\n"
         "    }\n"
         "}\n"
         "struct V { float4 pos [[position]]; float2 uv; };\n"
         "vertex V vs_full(uint vid [[vertex_id]]) {\n"
         "    const float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
         "    const float2 u[3] = { float2(0,0), float2(2,0), float2(0,2) };\n"
         "    V o; o.pos = float4(p[vid], 0, 1); o.uv = u[vid]; return o;\n"
         "}\n"
         "struct PullIn { interpolant<float2, interpolation::perspective> uv; };\n"
         "fragment float4 fs_pull_and_atomic(PullIn in [[stage_in]],\n"
         "                                   texture2d<uint, access::read_write> img [[texture(40)]],\n"
         "                                   texture_buffer<float, access::read> tbuf [[texture(42)]]) {\n"
         "    float2 uvOff = in.uv.interpolate_at_offset(float2(0.0, 0.0));\n"
         "    float2 uvSmp = in.uv.interpolate_at_sample(0);\n"
         "    img.atomic_fetch_add(uint2(0, 0), 1u);\n"
         "    float w = float(tbuf.get_width()) / 256.0f;\n"
         "    return float4(uvOff.x, uvSmp.y, w, 1.0f);\n"
         "}\n"
         "fragment float4 fs_msaa8(V in [[stage_in]]) { return float4(0.0, 0.75, 0.25, 1.0); }\n";
    NSError *err = nil;
    MTLCompileOptions *opts = [[MTLCompileOptions alloc] init];
    opts.languageVersion = MTLLanguageVersion3_1;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:opts error:&err];
    CHECK(lib != nil, "M8D shader compile failed: %s", err ? err.localizedDescription.UTF8String : "nil");

    /* 1. Compute image_atomic + ArgBuf atomic RMW + texture_buffer at slot 42 */
    MTLTextureDescriptor *imgTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint
                                                                                     width:4 height:4 mipmapped:NO];
    imgTd.storageMode = MTLStorageModeShared;
    imgTd.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageShaderAtomic;
    id<MTLTexture> atomTex = [dev newTextureWithDescriptor:imgTd];
    uint32_t zeros[16] = {};
    [atomTex replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:zeros bytesPerRow:16];

    id<MTLBuffer> backingBuf = [dev newBufferWithLength:256 * 4 options:MTLResourceStorageModeShared];
    float *bf = static_cast<float *>(backingBuf.contents);
    for (int i = 0; i < 64; ++i) bf[i] = float(i * 10);
    MTLTextureDescriptor *tbDesc = [[MTLTextureDescriptor alloc] init];
    tbDesc.textureType = MTLTextureTypeTextureBuffer;
    tbDesc.pixelFormat = MTLPixelFormatR32Float;
    tbDesc.width = 64;
    tbDesc.storageMode = MTLStorageModeShared;
    tbDesc.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> tbuf = [backingBuf newTextureWithDescriptor:tbDesc offset:0 bytesPerRow:256];
    CHECK(tbuf != nil, "MTLTextureTypeTextureBuffer creation failed");

    id<MTLBuffer> ctrBuf = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
    memset(ctrBuf.contents, 0, 64);
    id<MTLBuffer> infoBuf = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
    memset(infoBuf.contents, 0, 64);

    id<MTLFunction> kfn = [lib newFunctionWithName:@"k_atomics_and_tbuf"];
    id<MTLComputePipelineState> kpso = [dev newComputePipelineStateWithFunction:kfn error:&err];
    CHECK(kpso != nil, "k_atomics_and_tbuf PSO failed: %s", err ? err.localizedDescription.UTF8String : "nil");
    id<MTLArgumentEncoder> abEnc = [kfn newArgumentEncoderWithBufferIndex:0];
    CHECK(abEnc != nil, "k_atomics_and_tbuf argEnc failed");
    id<MTLBuffer> abBuf = [dev newBufferWithLength:abEnc.encodedLength options:MTLResourceStorageModeShared];
    [abEnc setArgumentBuffer:abBuf offset:0];
    [abEnc setBuffer:ctrBuf offset:0 atIndex:0];

    id<MTLCommandBuffer> cb = [q commandBuffer];
    {
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:kpso];
        [ce setTexture:atomTex atIndex:0];
        [ce setTexture:tbuf atIndex:42];
        [ce setBuffer:abBuf offset:0 atIndex:0];
        [ce setBuffer:infoBuf offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding];
    }
    [cb commit];
    [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted, "M8D compute CB failed");

    uint32_t csImgAtom = 0;
    [atomTex getBytes:&csImgAtom bytesPerRow:16 fromRegion:MTLRegionMake2D(1, 1, 1, 1) mipmapLevel:0];
    uint32_t ctrVal = static_cast<const uint32_t *>(ctrBuf.contents)[0];
    uint32_t tbW = static_cast<const uint32_t *>(infoBuf.contents)[0];
    uint32_t tbV = static_cast<const uint32_t *>(infoBuf.contents)[1];
    printf("  CS image_atomic=%u (expect 192), ArgBuf atomic=%u (expect 320), tbuf[42] width=%u val7=%u\n",
           csImgAtom, ctrVal, tbW, tbV);
    CHECK(csImgAtom == 192u, "CS image_atomic wrong (%u)", csImgAtom);
    CHECK(ctrVal == 320u, "ArgBuf atomic RMW wrong (%u)", ctrVal);
    CHECK(tbW == 64u && tbV == 70u, "texture_buffer slot 42 wrong (w=%u v=%u)", tbW, tbV);

    /* 2. Fragment pull-model interpolation + PS image_atomic at slot 40 + texture_buffer at slot 42 */
    MTLRenderPipelineDescriptor *prpd = [[MTLRenderPipelineDescriptor alloc] init];
    prpd.vertexFunction = [lib newFunctionWithName:@"vs_full"];
    prpd.fragmentFunction = [lib newFunctionWithName:@"fs_pull_and_atomic"];
    prpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> ppso = [dev newRenderPipelineStateWithDescriptor:prpd error:&err];
    CHECK(ppso != nil, "fs_pull_and_atomic PSO failed: %s", err ? err.localizedDescription.UTF8String : "nil");

    MTLTextureDescriptor *rtTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                    width:16 height:16 mipmapped:NO];
    rtTd.storageMode = MTLStorageModeShared;
    rtTd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> rtPull = [dev newTextureWithDescriptor:rtTd];
    cb = [q commandBuffer];
    {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rtPull;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:ppso];
        [re setFragmentTexture:atomTex atIndex:40];
        [re setFragmentTexture:tbuf atIndex:42];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
    }
    [cb commit];
    [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted, "M8D pull-model CB failed");
    uint32_t psImgAtom = 0;
    [atomTex getBytes:&psImgAtom bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
    uint8_t pullPx[4] = {};
    [rtPull getBytes:pullPx bytesPerRow:64 fromRegion:MTLRegionMake2D(8, 8, 1, 1) mipmapLevel:0];
    printf("  PS image_atomic[slot40]=%u (expect 256), pull-model center px=(%u,%u,%u,%u)\n",
           psImgAtom, pullPx[0], pullPx[1], pullPx[2], pullPx[3]);
    CHECK(psImgAtom == 256u, "PS image_atomic wrong (%u)", psImgAtom);
    CHECK(abs((int)pullPx[0] - 136) <= 16 && abs((int)pullPx[1] - 120) <= 16 && abs((int)pullPx[2] - 64) <= 2,
          "pull-model interpolation pixel mismatch");

    /* 3. 8x MSAA Render + Resolve */
    MTLTextureDescriptor *ms8Desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                       width:32 height:32 mipmapped:NO];
    ms8Desc.textureType = MTLTextureType2DMultisample;
    ms8Desc.sampleCount = 8;
    ms8Desc.storageMode = MTLStorageModePrivate;
    ms8Desc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> ms8 = [dev newTextureWithDescriptor:ms8Desc];
    CHECK(ms8 != nil, "8x MSAA texture creation failed");
    MTLTextureDescriptor *res8Td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:32 height:32 mipmapped:NO];
    res8Td.storageMode = MTLStorageModeShared;
    res8Td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> res8 = [dev newTextureWithDescriptor:res8Td];

    MTLRenderPipelineDescriptor *m8rpd = [[MTLRenderPipelineDescriptor alloc] init];
    m8rpd.vertexFunction = [lib newFunctionWithName:@"vs_full"];
    m8rpd.fragmentFunction = [lib newFunctionWithName:@"fs_msaa8"];
    m8rpd.rasterSampleCount = 8;
    m8rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> m8pso = [dev newRenderPipelineStateWithDescriptor:m8rpd error:&err];
    CHECK(m8pso != nil, "8x MSAA PSO failed: %s", err ? err.localizedDescription.UTF8String : "nil");

    cb = [q commandBuffer];
    {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = ms8;
        rp.colorAttachments[0].resolveTexture = res8;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:m8pso];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
    }
    [cb commit];
    [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted, "8x MSAA CB failed");
    uint8_t m8px[4] = {};
    [res8 getBytes:m8px bytesPerRow:32 * 4 fromRegion:MTLRegionMake2D(16, 16, 1, 1) mipmapLevel:0];
    printf("  8x MSAA resolve px=(%u,%u,%u,%u) (expect 0,191,64,255)\n",
           m8px[0], m8px[1], m8px[2], m8px[3]);
    CHECK(m8px[0] == 0 && abs((int)m8px[1] - 191) <= 2 && abs((int)m8px[2] - 64) <= 2 && m8px[3] == 255,
          "8x MSAA resolve pixel mismatch");

    printf("[PASS] M8D + Blender EEVEE Next features verified\n");
    return true;
}

/* ==========================================================================
 * OpenGL-over-Metal SPIs (waitUntilComplete, isComplete, commitAndHold, etc.)
 * ========================================================================== */
static bool test_opengl_spis(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- OpenGL-over-Metal SPI Verification ---\n");
    id<MTLBuffer> buf = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:8 height:8 mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
    CHECK([buf respondsToSelector:@selector(isComplete)] &&
          [buf respondsToSelector:@selector(waitUntilComplete)],
          "NinpiaMTLBuffer missing OpenGL sync SPIs");
    CHECK([tex respondsToSelector:@selector(isComplete)] &&
          [tex respondsToSelector:@selector(waitUntilComplete)],
          "NinpiaMTLTexture missing OpenGL sync SPIs");

    id<MTLCommandBuffer> cb = [q commandBuffer];
    CHECK([cb respondsToSelector:@selector(commitAndHold)], "NinpiaMTLCommandBuffer missing commitAndHold");
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    [bl fillBuffer:buf range:NSMakeRange(0, 256) value:0x42];
    [bl endEncoding];
    [(id)cb commitAndHold];
    [(id)buf waitUntilComplete];
    CHECK([(id)buf isComplete] && [(id)tex isComplete], "isComplete must be YES after waitUntilComplete");
    CHECK(static_cast<const uint8_t *>(buf.contents)[0] == 0x42, "commitAndHold blit did not execute");
    printf("[PASS] OpenGL SPIs (waitUntilComplete / isComplete / commitAndHold) verified\n");
    return true;
}

/* ==========================================================================
 * Stencil-then-Cover (Skia SVG / vector icons: ref=0 IncrementWrap/DecrementWrap,
 * null FS, D24S8 & Stencil8) + Fragment [[stencil]] export (SPI_SHADER_Z_FORMAT)
 * ========================================================================== */
static bool test_stencil_then_cover_and_ps_stencil(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- Stencil-then-Cover (ref=0) & PS [[stencil]] Export ---\n");
    NSError *err = nil;
    NSString *msl = @
        "#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "struct V { float4 pos [[position]]; };\n"
        "vertex V vs_tri(uint vid [[vertex_id]]) {\n"
        "  float2 p[3] = { {-1,-1}, {3,-1}, {-1,3} };\n"
        "  V o; o.pos = float4(p[vid], 0, 1); return o;\n"
        "}\n"
        "struct PsStOut { uint st [[stencil]]; };\n"
        "fragment PsStOut fs_write_st(V in [[stage_in]]) { PsStOut o; o.st = 2u; return o; }\n"
        "fragment half4 fs_cover(V in [[stage_in]]) { return half4(0.8h, 0.4h, 0.2h, 1.0h); }\n";
    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
    CHECK(lib != nil, "stencil test library compile failed");

    for (int dsMode = 0; dsMode < 2; ++dsMode) {
        MTLPixelFormat dsFmt = (dsMode == 0) ? MTLPixelFormatDepth24Unorm_Stencil8 : MTLPixelFormatStencil8;
        const char *dname = (dsMode == 0) ? "D24S8" : "Stencil8";

        MTLTextureDescriptor *cD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:64 height:64 mipmapped:NO];
        cD.storageMode = MTLStorageModeManaged;
        cD.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> cTex = [dev newTextureWithDescriptor:cD];

        MTLTextureDescriptor *dsD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:dsFmt
                                                                                       width:64 height:64 mipmapped:NO];
        dsD.storageMode = MTLStorageModePrivate;
        dsD.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> dsTex = [dev newTextureWithDescriptor:dsD];

        MTLRenderPipelineDescriptor *rpdSt = [MTLRenderPipelineDescriptor new];
        rpdSt.vertexFunction = [lib newFunctionWithName:@"vs_tri"];
        rpdSt.fragmentFunction = nil;
        rpdSt.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        rpdSt.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
        if (dsMode == 0) rpdSt.depthAttachmentPixelFormat = dsFmt;
        rpdSt.stencilAttachmentPixelFormat = dsFmt;
        id<MTLRenderPipelineState> psoSt = [dev newRenderPipelineStateWithDescriptor:rpdSt error:&err];
        CHECK(psoSt != nil, "null-FS stencil PSO failed");

        MTLRenderPipelineDescriptor *rpdPsSt = [MTLRenderPipelineDescriptor new];
        rpdPsSt.vertexFunction = [lib newFunctionWithName:@"vs_tri"];
        rpdPsSt.fragmentFunction = [lib newFunctionWithName:@"fs_write_st"];
        rpdPsSt.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        rpdPsSt.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
        if (dsMode == 0) rpdPsSt.depthAttachmentPixelFormat = dsFmt;
        rpdPsSt.stencilAttachmentPixelFormat = dsFmt;
        id<MTLRenderPipelineState> psoPsSt = [dev newRenderPipelineStateWithDescriptor:rpdPsSt error:&err];
        CHECK(psoPsSt != nil, "PS [[stencil]] PSO failed");

        MTLRenderPipelineDescriptor *rpdCv = [MTLRenderPipelineDescriptor new];
        rpdCv.vertexFunction = [lib newFunctionWithName:@"vs_tri"];
        rpdCv.fragmentFunction = [lib newFunctionWithName:@"fs_cover"];
        rpdCv.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        if (dsMode == 0) rpdCv.depthAttachmentPixelFormat = dsFmt;
        rpdCv.stencilAttachmentPixelFormat = dsFmt;
        id<MTLRenderPipelineState> psoCv = [dev newRenderPipelineStateWithDescriptor:rpdCv error:&err];
        CHECK(psoCv != nil, "cover PSO failed");

        /* Pass A: Skia Stencil-then-Cover with stencilRef=0, IncrementWrap/DecrementWrap */
        MTLDepthStencilDescriptor *dsdInc = [MTLDepthStencilDescriptor new];
        dsdInc.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dsdInc.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
        dsdInc.backFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dsdInc.backFaceStencil.depthStencilPassOperation = MTLStencilOperationDecrementWrap;
        id<MTLDepthStencilState> dssInc = [dev newDepthStencilStateWithDescriptor:dsdInc];

        MTLDepthStencilDescriptor *dsdCv = [MTLDepthStencilDescriptor new];
        dsdCv.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionNotEqual;
        dsdCv.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationZero;
        dsdCv.backFaceStencil = dsdCv.frontFaceStencil;
        id<MTLDepthStencilState> dssCv = [dev newDepthStencilStateWithDescriptor:dsdCv];

        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = cTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        if (dsMode == 0) {
            rp.depthAttachment.texture = dsTex;
            rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.clearDepth = 1.0;
            rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        }
        rp.stencilAttachment.texture = dsTex;
        rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.clearStencil = 0;
        rp.stencilAttachment.storeAction = MTLStoreActionDontCare;

        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setStencilReferenceValue:0];
        [enc setRenderPipelineState:psoSt];
        [enc setDepthStencilState:dssInc];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setRenderPipelineState:psoCv];
        [enc setDepthStencilState:dssCv];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl synchronizeResource:cTex];
        [bl endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "stencil-then-cover CB failed");
        uint8_t px[4] = {};
        [cTex getBytes:px bytesPerRow:256 fromRegion:MTLRegionMake2D(32, 32, 1, 1) mipmapLevel:0];
        printf("  %s Stencil-then-Cover (ref=0, IncWrap) BGRA=(%u,%u,%u,%u) (expect ~51,102,204,255)\n",
               dname, px[0], px[1], px[2], px[3]);
        CHECK(abs((int)px[0] - 51) <= 2 && abs((int)px[1] - 102) <= 2 && abs((int)px[2] - 204) <= 2 && px[3] == 255,
              "Stencil-then-Cover ref=0 pixel mismatch");

        /* Pass B: PS [[stencil]] MRTZ export (SPI_SHADER_Z_FORMAT) -> Replace -> Equal(2) */
        MTLDepthStencilDescriptor *dsdRep = [MTLDepthStencilDescriptor new];
        dsdRep.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dsdRep.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dsdRep.backFaceStencil = dsdRep.frontFaceStencil;
        id<MTLDepthStencilState> dssRep = [dev newDepthStencilStateWithDescriptor:dsdRep];

        MTLDepthStencilDescriptor *dsdEq = [MTLDepthStencilDescriptor new];
        dsdEq.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        dsdEq.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        dsdEq.backFaceStencil = dsdEq.frontFaceStencil;
        id<MTLDepthStencilState> dssEq = [dev newDepthStencilStateWithDescriptor:dsdEq];

        cb = [q commandBuffer];
        enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setStencilReferenceValue:0];
        [enc setRenderPipelineState:psoPsSt];
        [enc setDepthStencilState:dssRep];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setStencilReferenceValue:2];
        [enc setRenderPipelineState:psoCv];
        [enc setDepthStencilState:dssEq];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        bl = [cb blitCommandEncoder];
        [bl synchronizeResource:cTex];
        [bl endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "PS [[stencil]] CB failed");
        memset(px, 0, sizeof(px));
        [cTex getBytes:px bytesPerRow:256 fromRegion:MTLRegionMake2D(32, 32, 1, 1) mipmapLevel:0];
        printf("  %s PS [[stencil]]=2 export -> Eq(2) BGRA=(%u,%u,%u,%u) (expect ~51,102,204,255)\n",
               dname, px[0], px[1], px[2], px[3]);
        CHECK(abs((int)px[0] - 51) <= 2 && abs((int)px[1] - 102) <= 2 && abs((int)px[2] - 204) <= 2 && px[3] == 255,
              "PS [[stencil]] MRTZ export pixel mismatch");
    }

    printf("[PASS] Stencil-then-Cover (ref=0) & PS [[stencil]] verified\n");
    return true;
}

/* Regression test for ToDesk & BaiduNetdisk invisible text (Metal Spec Table 5.4):
 * Integer MTLVertexFormats (Short2, UShort2, Char2) bound to float2/float4/half2
 * [[attribute(n)]] shader inputs must undergo automatic i2f32/u2f32 conversion
 * and set missing .w to 1.0f. Replicates AppleMetalOpenGLRenderer's R8Unorm
 * swizzled glyph atlas + SHORT2 pixel-coordinate text draw. */
bool test_int_vertex_attr_to_float_and_glyph_atlas(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n--- Int Vertex Attr -> Float/Half & R8Unorm Glyph Atlas (ToDesk/BaiduNetdisk Text) ---\n");
    NSString *src = @R"(
#include <metal_stdlib>
using namespace metal;

struct GlyphVIn {
    float2 uvPx  [[attribute(0)]]; /* MTLVertexFormatShort2 -> float2 */
    float4 col   [[attribute(1)]]; /* MTLVertexFormatUChar4Normalized */
    float2 pos   [[attribute(2)]]; /* MTLVertexFormatFloat2 */
    float4 u4    [[attribute(3)]]; /* MTLVertexFormatUShort2 -> float4 (.w must be 1.0) */
    half2  h2    [[attribute(4)]]; /* MTLVertexFormatShort2 -> half2 */
};

struct GlyphVOut {
    float4 pos [[position]];
    float2 uv;
    float4 col;
    float  ok;
};

vertex GlyphVOut vs_glyph(GlyphVIn in [[stage_in]]) {
    GlyphVOut o;
    o.pos = float4(in.pos, 0.0, 1.0);
    o.uv  = in.uvPx * (1.0 / 256.0);
    o.col = in.col;
    bool u4Ok = (fabs(in.u4.x - 100.0f) < 0.01f) &&
                (fabs(in.u4.y - 200.0f) < 0.01f) &&
                (fabs(in.u4.z -   0.0f) < 0.01f) &&
                (fabs(in.u4.w -   1.0f) < 0.01f);
    bool h2Ok = (fabs(float(in.h2.x) + 12.0f) < 0.01f) &&
                (fabs(float(in.h2.y) - 34.0f) < 0.01f);
    o.ok = (u4Ok && h2Ok) ? 1.0f : 0.0f;
    return o;
}

fragment float4 fs_glyph(GlyphVOut in [[stage_in]],
                         texture2d<float> atlas [[texture(0)]]) {
    constexpr sampler s(mag_filter::nearest, min_filter::nearest);
    float cov = atlas.sample(s, in.uv).a;
    return float4(in.col.rgb * cov * in.ok, 1.0);
}
)";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    CHECK(lib != nil, "glyph lib compile failed: %s", err ? err.localizedDescription.UTF8String : "nil");

    /* Tiled 256x256 R8Unorm glyph atlas; (0,0) is 0x00, glyph block [32..64, 64..96) is 0xFF. */
    MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                                  width:256
                                                                                 height:256
                                                                              mipmapped:NO];
    ad.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    ad.storageMode = MTLStorageModeManaged;
    id<MTLTexture> atlas = [dev newTextureWithDescriptor:ad];
    CHECK(atlas != nil, "atlas alloc failed");
    std::vector<uint8_t> zeros(256u * 256u, 0u);
    [atlas replaceRegion:MTLRegionMake2D(0, 0, 256, 256) mipmapLevel:0 withBytes:zeros.data() bytesPerRow:256];
    std::vector<uint8_t> glyph(32u * 32u, 255u);
    [atlas replaceRegion:MTLRegionMake2D(32, 64, 32, 32) mipmapLevel:0 withBytes:glyph.data() bytesPerRow:32];

    MTLTextureSwizzleChannels swz = MTLTextureSwizzleChannelsMake(
        MTLTextureSwizzleZero, MTLTextureSwizzleZero, MTLTextureSwizzleZero, MTLTextureSwizzleRed);
    id<MTLTexture> atlasView = [atlas newTextureViewWithPixelFormat:MTLPixelFormatR8Unorm
                                                        textureType:MTLTextureType2D
                                                             levels:NSMakeRange(0, 1)
                                                             slices:NSMakeRange(0, 1)
                                                            swizzle:swz];
    CHECK(atlasView != nil, "atlas swizzle view failed");

    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    /* Stride = 24 B: [0: short2 uvPx, 4: uchar4 col, 8: float2 pos, 16: ushort2 u4, 20: short2 h2] */
    vd.attributes[0].format = MTLVertexFormatShort2;
    vd.attributes[0].offset = 0;
    vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatUChar4Normalized;
    vd.attributes[1].offset = 4;
    vd.attributes[1].bufferIndex = 0;
    vd.attributes[2].format = MTLVertexFormatFloat2;
    vd.attributes[2].offset = 8;
    vd.attributes[2].bufferIndex = 0;
    vd.attributes[3].format = MTLVertexFormatUShort2;
    vd.attributes[3].offset = 16;
    vd.attributes[3].bufferIndex = 0;
    vd.attributes[4].format = MTLVertexFormatShort2;
    vd.attributes[4].offset = 20;
    vd.attributes[4].bufferIndex = 0;
    vd.layouts[0].stride = 24;
    vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;

    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_glyph"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"fs_glyph"];
    rpd.vertexDescriptor = vd;
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    CHECK(pso != nil, "glyph PSO failed: %s", err ? err.localizedDescription.UTF8String : "nil");

    struct GlyphVert {
        int16_t  uv[2];
        uint8_t  col[4];
        float    pos[2];
        uint16_t u4[2];
        int16_t  h2[2];
    };
    static_assert(sizeof(GlyphVert) == 24, "GlyphVert size");
    const GlyphVert verts[6] = {
        { {32, 64}, {51, 102, 204, 255}, {-1.0f, -1.0f}, {100, 200}, {-12, 34} },
        { {64, 64}, {51, 102, 204, 255}, { 1.0f, -1.0f}, {100, 200}, {-12, 34} },
        { {32, 96}, {51, 102, 204, 255}, {-1.0f,  1.0f}, {100, 200}, {-12, 34} },
        { {64, 64}, {51, 102, 204, 255}, { 1.0f, -1.0f}, {100, 200}, {-12, 34} },
        { {64, 96}, {51, 102, 204, 255}, { 1.0f,  1.0f}, {100, 200}, {-12, 34} },
        { {32, 96}, {51, 102, 204, 255}, {-1.0f,  1.0f}, {100, 200}, {-12, 34} },
    };
    id<MTLBuffer> vbuf = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
    CHECK(vbuf != nil, "vbuf alloc failed");

    MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:64
                                                                                 height:64
                                                                              mipmapped:NO];
    cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    cd.storageMode = MTLStorageModeManaged;
    id<MTLTexture> cTex = [dev newTextureWithDescriptor:cd];
    CHECK(cTex != nil, "cTex alloc failed");

    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = cTex;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc setRenderPipelineState:pso];
    [enc setVertexBuffer:vbuf offset:0 atIndex:0];
    [enc setFragmentTexture:atlasView atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    [bl synchronizeResource:cTex];
    [bl endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted, "glyph CB failed");

    uint8_t px[4] = {};
    [cTex getBytes:px bytesPerRow:256 fromRegion:MTLRegionMake2D(32, 32, 1, 1) mipmapLevel:0];
    printf("  Short2->float2 + UShort2->float4(.w=1) + Short2->half2 + R8Unorm swizzle BGRA=(%u,%u,%u,%u) (expect 204,102,51,255)\n",
           px[0], px[1], px[2], px[3]);
    CHECK(abs((int)px[0] - 204) <= 2 && abs((int)px[1] - 102) <= 2 && abs((int)px[2] - 51) <= 2 && px[3] == 255,
          "int->float vertex attribute glyph pixel mismatch");

    printf("[PASS] Int vertex attr -> float/half & R8Unorm glyph atlas verified\n");
    return true;
}

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = (argc > 1)
            ? argv[1]
            : "native-metal/build/NinpiaNativeMTLDriver.bundle";

        std::string preHang = read_sysctl_str("debug.ninpia_hang_stat");
        std::string preFault = read_sysctl_str("debug.ninpia_gcfault_stat");
        long preKills = parse_hang_kills(preHang);
        printf("[pre]  hang: %s\n", preHang.c_str());

        id<MTLDevice> dev = load_staged_device(bundlePath);
        if (!dev) return 1;
        printf("Loaded device: %s\n", dev.name.UTF8String);
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) {
            fprintf(stderr, "[FAIL] newCommandQueue returned nil\n");
            return 1;
        }

        test_m8a_bc_textures(dev, q);
        test_m8b_depth_stencil_blit(dev, q);
        test_m8c_argument_buffers(dev, q);
        test_m8d_and_blender_features(dev, q);
        test_opengl_spis(dev, q);
        test_stencil_then_cover_and_ps_stencil(dev, q);
        test_int_vertex_attr_to_float_and_glyph_atlas(dev, q);
        check_no_vulkan_images();

        std::string postHang = read_sysctl_str("debug.ninpia_hang_stat");
        std::string postFault = read_sysctl_str("debug.ninpia_gcfault_stat");
        long postKills = parse_hang_kills(postHang);
        uint32_t faultSt = parse_gcfault_status(postFault);
        printf("\n[post] hang: %s\n[post] gcfault: %s\n", postHang.c_str(), postFault.c_str());
        if (postKills != preKills) {
            fprintf(stderr, "[FAIL] hang_kills increased (%ld -> %ld)\n", preKills, postKills);
            gFails++;
        }
        if (faultSt != 0u) {
            fprintf(stderr, "[FAIL] GC VM fault detected (STATUS=0x%08x)\n", faultSt);
            gFails++;
        }

        if (gFails == 0) {
            printf("\nSTATUS: ALL M8 HARDWARE TESTS PASSED (ZERO HANGS / ZERO FAULTS / ZERO VULKAN)\n");
            return 0;
        } else {
            fprintf(stderr, "\nSTATUS: %d FAILURE(S)\n", gFails);
            return 1;
        }
    }
}
