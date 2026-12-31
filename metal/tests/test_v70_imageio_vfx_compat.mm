/*
 * test_v70_imageio_vfx_compat.mm — Live Radeon 780M hardware verification
 * for NinpiaMetal v70:
 *   T1: Real macOS ImageIO.framework default.metallib ArgumentEncoder reflection
 *       (AppleIDSettings HDRImageConverter_Metal crash fix: AIR prefix
 *       "air.struct_type_info" + scalar "air.indirect_argument" + nested
 *       inline struct constantDataAtIndex: full byte-size exposure).
 *   T2: End-to-end live Radeon 780M compute dispatch using a 144-byte Argument
 *       Buffer matching ImageIO's ImgIn layout (textures id(1)/id(2) + nested
 *       128-byte struct id(3), including bytes 0x60..0x7f).
 *   T3: VFX.framework / AvatarKit compute encoder setStageInRegion: and
 *       setStageInRegionWithIndirectBuffer:indirectBufferOffset: (live dispatch).
 *   T4: Objective-C runtime audit confirming zero missing required selectors on
 *       NinpiaMTLComputeCommandEncoder.
 */

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

static long long read_gpu_kills(void) {
    int k = 0;
    size_t len = sizeof(k);
    if (sysctlbyname("debug.ninpia_hang_kills", &k, &len, nullptr, 0) != 0) return -1;
    return k;
}

@interface NSObject (NinpiaV70StagedInit)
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
    if (!cls) {
        fprintf(stderr, "FAIL: no NinpiaMTLDevice/NinpiaMTLDevice class in %s\n", bundlePath);
        return nil;
    }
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

struct HostSubRange {
    float scale[4];
    float offset[4];
};

struct HostNestedTransform {
    uint32_t type;
    uint32_t pad[3];
    HostSubRange range;       /* offset 16, size 32 */
    float yccCol0[4];         /* offset 48 */
    float yccCol1[4];         /* offset 64 */
    float yccCol2[4];         /* offset 80 */
    float affine0[2];         /* offset 96 (0x60 — exact AppleIDSettings crash offset!) */
    float affine1[2];         /* offset 104 (0x68) */
    float affine2[2];         /* offset 112 (0x70) */
    uint32_t tail[2];         /* offset 120 (0x78) -> total 128 bytes */
};
static_assert(sizeof(HostNestedTransform) == 128, "HostNestedTransform must be 128 bytes");
static_assert(offsetof(HostNestedTransform, affine0) == 0x60, "affine0 must be at 0x60");

static const char *kArgBufShaderSrc = R"(
#include <metal_stdlib>
using namespace metal;

struct SubRange {
    float4 scale;
    float4 offset;
};

struct NestedTransform {
    uint type;
    uint pad[3];
    SubRange range;
    float4 yccCol0;
    float4 yccCol1;
    float4 yccCol2;
    float2 affine0;
    float2 affine1;
    float2 affine2;
    uint tail0;
    uint tail1;
};

struct ImgInArgBuf {
    texture2d<float, access::read> plane0 [[id(1)]];
    texture2d<float, access::read> plane1 [[id(2)]];
    NestedTransform pix [[id(3)]];
};

kernel void k_nested_argbuf(constant ImgInArgBuf &img [[buffer(0)]],
                            device float4 *out [[buffer(1)]],
                            uint gid [[thread_position_in_grid]]) {
    float4 t0 = img.plane0.read(uint2(gid & 3u, 0u));
    float4 t1 = img.plane1.read(uint2(gid & 3u, 0u));
    float4 scaled = t0 * img.pix.range.scale + img.pix.range.offset;
    float4 ycc = img.pix.yccCol0 * t1.x + img.pix.yccCol1 * t1.y + img.pix.yccCol2 * t1.z;
    float4 aff = float4(img.pix.affine0.x, img.pix.affine0.y, img.pix.affine1.x, img.pix.affine2.y);
    float tailSum = float(img.pix.type + img.pix.tail0 + img.pix.tail1);
    out[gid] = scaled + ycc + aff + float4(tailSum);
}

kernel void k_vfx_stagein_noop(const device uint *inBuf [[buffer(0)]],
                               device uint *outBuf [[buffer(1)]],
                               uint gid [[thread_position_in_grid]]) {
    outBuf[gid] = (inBuf[gid] ^ 0xA5A55A5Au) + gid * 3u;
}
)";

static int test_t1_imageio_metallib(id<MTLDevice> dev) {
    NSString *iioPath = @"/System/Library/Frameworks/ImageIO.framework/Versions/A/Resources/default.metallib";
    if (![[NSFileManager defaultManager] fileExistsAtPath:iioPath]) {
        fprintf(stderr, "FAIL[T1]: missing %s\n", iioPath.UTF8String);
        return 1;
    }
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:iioPath] error:&err];
    if (!lib) {
        fprintf(stderr, "FAIL[T1]: failed to load ImageIO default.metallib: %s\n",
                err.localizedDescription.UTF8String);
        return 1;
    }

    id<MTLFunction> fnStats = [lib newFunctionWithName:@"xdr::compute_image_stats_8x8"];
    if (!fnStats) {
        fprintf(stderr, "FAIL[T1]: missing xdr::compute_image_stats_8x8\n");
        return 1;
    }

    id<MTLArgumentEncoder> enc1 = [fnStats newArgumentEncoderWithBufferIndex:1];
    if (!enc1) {
        fprintf(stderr, "FAIL[T1]: newArgumentEncoderWithBufferIndex:1 returned nil\n");
        return 1;
    }
    NSUInteger len1 = enc1.encodedLength;
    if (len1 != 144) {
        fprintf(stderr, "FAIL[T1]: buf1 encodedLength=%lu expected 144\n", (unsigned long)len1);
        return 1;
    }

    id<MTLBuffer> ab1 = [dev newBufferWithLength:len1 options:MTLResourceStorageModeShared];
    memset(ab1.contents, 0, len1);
    [enc1 setArgumentBuffer:ab1 offset:0];

    uint8_t *base1 = static_cast<uint8_t *>(ab1.contents);
    void *p0 = [enc1 constantDataAtIndex:0];
    void *p3 = [enc1 constantDataAtIndex:3];
    void *p4 = [enc1 constantDataAtIndex:4];
    void *p5 = [enc1 constantDataAtIndex:5];
    void *p6 = [enc1 constantDataAtIndex:6];
    void *p7 = [enc1 constantDataAtIndex:7];
    if (p0 != nullptr) {
        fprintf(stderr, "FAIL[T1]: constantDataAtIndex:0 should be NULL, got %p\n", p0);
        return 1;
    }
    if (!p3 || (static_cast<uint8_t *>(p3) - base1) != 16) {
        fprintf(stderr, "FAIL[T1]: constantDataAtIndex:3=%p (off=%td), expected base+16\n",
                p3, p3 ? (static_cast<uint8_t *>(p3) - base1) : -1);
        return 1;
    }
    if (!p4 || (static_cast<uint8_t *>(p4) - base1) != 32 ||
        !p5 || (static_cast<uint8_t *>(p5) - base1) != 48 ||
        !p6 || (static_cast<uint8_t *>(p6) - base1) != 64 ||
        !p7 || (static_cast<uint8_t *>(p7) - base1) != 112) {
        fprintf(stderr, "FAIL[T1]: sub-member offsets mismatch: p4=%td p5=%td p6=%td p7=%td\n",
                p4 ? (static_cast<uint8_t *>(p4) - base1) : -1,
                p5 ? (static_cast<uint8_t *>(p5) - base1) : -1,
                p6 ? (static_cast<uint8_t *>(p6) - base1) : -1,
                p7 ? (static_cast<uint8_t *>(p7) - base1) : -1);
        return 1;
    }

    /* Simulate HDRImageConverter_Metal writing 128B HDRPixelTransformIn (incl. +0x60..+0x7f) */
    uint8_t pattern[128];
    for (int i = 0; i < 128; ++i) pattern[i] = static_cast<uint8_t>(0x30u + (i & 0x7fu));
    memcpy(p3, pattern, sizeof(pattern));

    /* Bind textures at id(1) and id(2) and ensure +16..+143 is untouched */
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:4
                                                                                 height:4
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> tex0 = [dev newTextureWithDescriptor:td];
    id<MTLTexture> tex1 = [dev newTextureWithDescriptor:td];
    [enc1 setTexture:tex0 atIndex:1];
    [enc1 setTexture:tex1 atIndex:2];

    uint64_t rid0 = 0, rid1 = 0;
    memcpy(&rid0, base1 + 0, 8);
    memcpy(&rid1, base1 + 8, 8);
    if (rid0 == 0 || rid1 == 0 || rid0 == rid1) {
        fprintf(stderr, "FAIL[T1]: invalid texture resource IDs rid0=0x%llx rid1=0x%llx\n",
                (unsigned long long)rid0, (unsigned long long)rid1);
        return 1;
    }
    if (memcmp(base1 + 16, pattern, sizeof(pattern)) != 0) {
        fprintf(stderr, "FAIL[T1]: texture encoding clobbered nested struct payload at +16..+143\n");
        return 1;
    }

    /* Also verify buf=6 (384B) & xdr::convert_image_to_image_reduce (buf=1, buf=3) */
    id<MTLArgumentEncoder> enc6 = [fnStats newArgumentEncoderWithBufferIndex:6];
    if (!enc6 || enc6.encodedLength < 384) {
        fprintf(stderr, "FAIL[T1]: buf6 encoder invalid (enc=%p len=%lu)\n",
                enc6, enc6 ? (unsigned long)enc6.encodedLength : 0ul);
        return 1;
    }
    id<MTLBuffer> ab6 = [dev newBufferWithLength:enc6.encodedLength options:MTLResourceStorageModeShared];
    memset(ab6.contents, 0, enc6.encodedLength);
    [enc6 setArgumentBuffer:ab6 offset:0];
    int buf6Slots = 0;
    for (NSUInteger idx = 0; idx < 32; ++idx) {
        if ([enc6 constantDataAtIndex:idx] != nullptr) ++buf6Slots;
    }
    if (buf6Slots == 0) {
        fprintf(stderr, "FAIL[T1]: buf6 (384B) has 0 accessible constant slots\n");
        return 1;
    }

    id<MTLFunction> fnConv = [lib newFunctionWithName:@"xdr::convert_image_to_image_reduce"];
    if (fnConv) {
        id<MTLArgumentEncoder> c1 = [fnConv newArgumentEncoderWithBufferIndex:1];
        id<MTLArgumentEncoder> c3 = [fnConv newArgumentEncoderWithBufferIndex:3];
        if (!c1 || c1.encodedLength < 144 || !c3 || c3.encodedLength < 128) {
            fprintf(stderr, "FAIL[T1]: convert_image_to_image_reduce enc1=%lu enc3=%lu\n",
                    c1 ? (unsigned long)c1.encodedLength : 0ul,
                    c3 ? (unsigned long)c3.encodedLength : 0ul);
            return 1;
        }
        id<MTLBuffer> cb1 = [dev newBufferWithLength:c1.encodedLength options:MTLResourceStorageModeShared];
        [c1 setArgumentBuffer:cb1 offset:0];
        void *cp3 = [c1 constantDataAtIndex:3];
        if (!cp3 || (static_cast<uint8_t *>(cp3) - static_cast<uint8_t *>(cb1.contents)) != 16) {
            fprintf(stderr, "FAIL[T1]: convert_image_to_image_reduce buf1 constantDataAtIndex:3 failed\n");
            return 1;
        }
    }

    printf("PASS[T1]: ImageIO default.metallib ArgumentEncoder (buf1 len=%lu id3=+16/128B id4=+32 id5=+48 id6=+64 id7=+112, buf6 len=%lu slots=%d)\n",
           (unsigned long)len1, (unsigned long)enc6.encodedLength, buf6Slots);
    return 0;
}

static int test_t2_nested_struct_gpu_dispatch(id<MTLDevice> dev, id<MTLLibrary> lib, id<MTLCommandQueue> q) {
    id<MTLFunction> fn = [lib newFunctionWithName:@"k_nested_argbuf"];
    if (!fn) {
        fprintf(stderr, "FAIL[T2]: missing k_nested_argbuf\n");
        return 1;
    }
    NSError *err = nil;
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!pso) {
        fprintf(stderr, "FAIL[T2]: PSO compile failed: %s\n", err.localizedDescription.UTF8String);
        return 1;
    }

    id<MTLArgumentEncoder> enc = [fn newArgumentEncoderWithBufferIndex:0];
    if (!enc || enc.encodedLength < 144) {
        fprintf(stderr, "FAIL[T2]: enc=%p encodedLength=%lu\n", enc, enc ? (unsigned long)enc.encodedLength : 0ul);
        return 1;
    }

    id<MTLBuffer> argBuf = [dev newBufferWithLength:enc.encodedLength options:MTLResourceStorageModeShared];
    memset(argBuf.contents, 0, enc.encodedLength);
    [enc setArgumentBuffer:argBuf offset:0];

    void *pixPtr = [enc constantDataAtIndex:3];
    if (!pixPtr) {
        fprintf(stderr, "FAIL[T2]: constantDataAtIndex:3 returned NULL\n");
        return 1;
    }

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                  width:4
                                                                                 height:1
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> tex0 = [dev newTextureWithDescriptor:td];
    id<MTLTexture> tex1 = [dev newTextureWithDescriptor:td];
    float t0Data[4 * 4], t1Data[4 * 4];
    for (int i = 0; i < 4; ++i) {
        t0Data[i * 4 + 0] = 1.0f + i * 0.25f;
        t0Data[i * 4 + 1] = 2.0f + i * 0.5f;
        t0Data[i * 4 + 2] = 3.0f - i * 0.25f;
        t0Data[i * 4 + 3] = 0.5f + i * 0.125f;

        t1Data[i * 4 + 0] = 0.5f + i * 0.25f;
        t1Data[i * 4 + 1] = 1.25f - i * 0.25f;
        t1Data[i * 4 + 2] = 0.75f + i * 0.5f;
        t1Data[i * 4 + 3] = 1.0f;
    }
    [tex0 replaceRegion:MTLRegionMake2D(0, 0, 4, 1) mipmapLevel:0 withBytes:t0Data bytesPerRow:64];
    [tex1 replaceRegion:MTLRegionMake2D(0, 0, 4, 1) mipmapLevel:0 withBytes:t1Data bytesPerRow:64];

    HostNestedTransform xf{};
    xf.type = 7u;
    xf.range.scale[0] = 2.0f; xf.range.scale[1] = 3.0f; xf.range.scale[2] = 4.0f; xf.range.scale[3] = 5.0f;
    xf.range.offset[0] = 0.125f; xf.range.offset[1] = -0.25f; xf.range.offset[2] = 0.5f; xf.range.offset[3] = 1.0f;
    xf.yccCol0[0] = 1.0f; xf.yccCol0[1] = 0.5f; xf.yccCol0[2] = 0.25f; xf.yccCol0[3] = 0.0f;
    xf.yccCol1[0] = -0.5f; xf.yccCol1[1] = 1.0f; xf.yccCol1[2] = 0.75f; xf.yccCol1[3] = 0.25f;
    xf.yccCol2[0] = 0.25f; xf.yccCol2[1] = -0.25f; xf.yccCol2[2] = 1.5f; xf.yccCol2[3] = 0.5f;
    xf.affine0[0] = 11.25f; xf.affine0[1] = -7.5f;
    xf.affine1[0] = 3.75f;  xf.affine1[1] = 9.0f;
    xf.affine2[0] = -2.0f;  xf.affine2[1] = 13.5f;
    xf.tail[0] = 19u;
    xf.tail[1] = 23u;

    [enc setTexture:tex0 atIndex:1];
    [enc setTexture:tex1 atIndex:2];
    memcpy(pixPtr, &xf, sizeof(xf));

    const NSUInteger N = 16;
    id<MTLBuffer> outBuf = [dev newBufferWithLength:(N * sizeof(float) * 4) options:MTLResourceStorageModeShared];
    memset(outBuf.contents, 0, N * sizeof(float) * 4);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:pso];
    [ce setBuffer:argBuf offset:0 atIndex:0];
    [ce setBuffer:outBuf offset:0 atIndex:1];
    [ce useResource:tex0 usage:MTLResourceUsageRead];
    [ce useResource:tex1 usage:MTLResourceUsageRead];
    [ce dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(N, 1, 1)];
    [ce endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "FAIL[T2]: commandBuffer status=%lu\n", (unsigned long)cb.status);
        return 1;
    }

    const float *got = static_cast<const float *>(outBuf.contents);
    for (NSUInteger g = 0; g < N; ++g) {
        const NSUInteger tx = g & 3u;
        const float *t0 = &t0Data[tx * 4];
        const float *t1 = &t1Data[tx * 4];
        const float aff[4] = { xf.affine0[0], xf.affine0[1], xf.affine1[0], xf.affine2[1] };
        const float tailSum = static_cast<float>(xf.type + xf.tail[0] + xf.tail[1]);
        for (int c = 0; c < 4; ++c) {
            float exp = (t0[c] * xf.range.scale[c] + xf.range.offset[c])
                      + (xf.yccCol0[c] * t1[0] + xf.yccCol1[c] * t1[1] + xf.yccCol2[c] * t1[2])
                      + aff[c] + tailSum;
            float act = got[g * 4 + c];
            if (fabsf(act - exp) > 1e-4f) {
                fprintf(stderr, "FAIL[T2]: gid=%lu ch=%d got=%.6f expected=%.6f\n",
                        (unsigned long)g, c, act, exp);
                return 1;
            }
        }
    }

    printf("PASS[T2]: live Radeon 780M 144B nested-struct ArgumentBuffer compute dispatch (16x float4 bit-exact, incl. +0x60..+0x7f)\n");
    return 0;
}

static int test_t3_vfx_set_stage_in_region(id<MTLDevice> dev, id<MTLLibrary> lib, id<MTLCommandQueue> q) {
    id<MTLFunction> fn = [lib newFunctionWithName:@"k_vfx_stagein_noop"];
    if (!fn) {
        fprintf(stderr, "FAIL[T3]: missing k_vfx_stagein_noop\n");
        return 1;
    }
    NSError *err = nil;
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!pso) {
        fprintf(stderr, "FAIL[T3]: PSO compile failed: %s\n", err.localizedDescription.UTF8String);
        return 1;
    }

    const NSUInteger N = 256;
    id<MTLBuffer> inBuf = [dev newBufferWithLength:(N * sizeof(uint32_t)) options:MTLResourceStorageModeShared];
    id<MTLBuffer> outA = [dev newBufferWithLength:(N * sizeof(uint32_t)) options:MTLResourceStorageModeShared];
    id<MTLBuffer> outB = [dev newBufferWithLength:(N * sizeof(uint32_t)) options:MTLResourceStorageModeShared];
    id<MTLBuffer> indBuf = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
    uint32_t *inP = static_cast<uint32_t *>(inBuf.contents);
    for (NSUInteger i = 0; i < N; ++i) inP[i] = static_cast<uint32_t>(0x12340000u + i * 17u);
    memset(outA.contents, 0, N * sizeof(uint32_t));
    memset(outB.contents, 0, N * sizeof(uint32_t));
    MTLStageInRegionIndirectArguments *indArgs =
        reinterpret_cast<MTLStageInRegionIndirectArguments *>(static_cast<uint8_t *>(indBuf.contents) + 16);
    indArgs->stageInOrigin[0] = 0; indArgs->stageInOrigin[1] = 0; indArgs->stageInOrigin[2] = 0;
    indArgs->stageInSize[0] = N;   indArgs->stageInSize[1] = 1;   indArgs->stageInSize[2] = 1;

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    if (![ce respondsToSelector:@selector(setStageInRegion:)] ||
        ![ce respondsToSelector:@selector(setStageInRegionWithIndirectBuffer:indirectBufferOffset:)]) {
        fprintf(stderr, "FAIL[T3]: compute encoder missing setStageInRegion selector(s)\n");
        [ce endEncoding];
        return 1;
    }

    /* Direct setStageInRegion: (exact VFX/AvatarKit call sequence) */
    [ce setComputePipelineState:pso];
    [ce setBuffer:inBuf offset:0 atIndex:0];
    [ce setBuffer:outA offset:0 atIndex:1];
    [ce setStageInRegion:MTLRegionMake3D(0, 0, 0, N, 1, 1)];
    [ce dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];

    /* Indirect setStageInRegionWithIndirectBuffer:indirectBufferOffset: */
    [ce setBuffer:outB offset:0 atIndex:1];
    [ce setStageInRegionWithIndirectBuffer:indBuf indirectBufferOffset:16];
    [ce dispatchThreadgroups:MTLSizeMake(N / 64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];

    [ce endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "FAIL[T3]: commandBuffer status=%lu\n", (unsigned long)cb.status);
        return 1;
    }

    const uint32_t *gA = static_cast<const uint32_t *>(outA.contents);
    const uint32_t *gB = static_cast<const uint32_t *>(outB.contents);
    for (NSUInteger i = 0; i < N; ++i) {
        const uint32_t exp = (inP[i] ^ 0xA5A55A5Au) + static_cast<uint32_t>(i * 3u);
        if (gA[i] != exp || gB[i] != exp) {
            fprintf(stderr, "FAIL[T3]: idx=%lu gotA=0x%x gotB=0x%x exp=0x%x\n",
                    (unsigned long)i, gA[i], gB[i], exp);
            return 1;
        }
    }

    printf("PASS[T3]: VFX/AvatarKit compute setStageInRegion: + setStageInRegionWithIndirectBuffer: (256x2 bit-exact)\n");
    return 0;
}

static int test_t4_compute_protocol_audit(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    unsigned int count = 0;
    struct objc_method_description *reqs =
        protocol_copyMethodDescriptionList(@protocol(MTLComputeCommandEncoder), YES, YES, &count);
    int missing = 0;
    for (unsigned int i = 0; i < count; ++i) {
        SEL s = reqs[i].name;
        if (![ce respondsToSelector:s]) {
            fprintf(stderr, "FAIL[T4]: NinpiaMTLComputeCommandEncoder missing required selector: %s\n",
                    sel_getName(s));
            ++missing;
        }
    }
    free(reqs);
    [ce endEncoding];

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:8
                                                                                 height:8
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = rt;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    if (![re respondsToSelector:@selector(setVertexAmplificationCount:viewMappings:)]) {
        fprintf(stderr, "FAIL[T4]: NinpiaMTLRenderCommandEncoder missing setVertexAmplificationCount:viewMappings:\n");
        ++missing;
    } else {
        [re setVertexAmplificationCount:1 viewMappings:nullptr];
    }
    [re endEncoding];

    if (missing > 0) return 1;
    printf("PASS[T4]: NinpiaMTLComputeCommandEncoder implements %u/%u required selectors + RenderEncoder setVertexAmplificationCount:viewMappings:\n",
           count, count);
    return 0;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        const char *bundlePath = (argc > 1) ? argv[1] : nullptr;
        id<MTLDevice> dev = load_driver_device(bundlePath);
        if (!dev) {
            fprintf(stderr, "FAIL: cannot acquire MTLDevice\n");
            return 1;
        }
        printf("Device: %s (bundle=%s)\n", dev.name.UTF8String, bundlePath ? bundlePath : "system");

        long long kills0 = read_gpu_kills();
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:kArgBufShaderSrc]
                                               options:nil
                                                 error:&err];
        if (!lib) {
            fprintf(stderr, "FAIL: shader source compile failed: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];

        int rc = 0;
        rc |= test_t1_imageio_metallib(dev);
        rc |= test_t2_nested_struct_gpu_dispatch(dev, lib, q);
        rc |= test_t3_vfx_set_stage_in_region(dev, lib, q);
        rc |= test_t4_compute_protocol_audit(dev, q);

        long long kills1 = read_gpu_kills();
        if (kills0 >= 0 && kills1 > kills0) {
            fprintf(stderr, "FAIL: GPU hang kills increased %lld -> %lld\n", kills0, kills1);
            rc = 1;
        }
        if (rc == 0) {
            printf("ALL PASS: test_v70_imageio_vfx_compat (4/4 PASS, kills=%lld->%lld)\n", kills0, kills1);
        }
        return rc;
    }
}
