/*
 * test_coreimage_kernels.mm — CoreImage CIKernel / CIWarpKernel reflection,
 *                             air.stitching_info parsing, and MTLTextureUsageUnknown
 *                             CIRenderDestination regression test (GitHub Issue #1).
 *
 * Tests both:
 *   1. Direct NinpiaMTLDevice reflection of [[stitchable]] visible functions
 *      (returnType, arguments, dataTypeDescription, typeName, members,
 *       bitCodeHash ABI, importedLibraries, importedSymbols).
 *   2. MTLTextureUsageUnknown (0) normalization for plain 2D and IOSurface
 *      textures + CIRenderDestination rendering & pixel verification.
 *   3. Photo Booth's fisheye.cikernel, stretch.cikernel, mirroredge.cikernel
 *      end-to-end via CIKernel / CIWarpKernel + CIContext + CGImage output
 *      (when running against the active system Metal device with --live).
 */

#define CI_SILENCE_GL_DEPRECATION 1

#import <CoreGraphics/CoreGraphics.h>
#import <CoreImage/CoreImage.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <cstdio>
#include <cstring>

static int gFails = 0;

#define CHECK(cond, fmt, ...)                                                   \
    do {                                                                        \
        if (!(cond)) {                                                          \
            fprintf(stderr, "  [FAIL] " fmt "\n", ##__VA_ARGS__);              \
            gFails++;                                                           \
        } else {                                                                \
            printf("  [PASS] " fmt "\n", ##__VA_ARGS__);                        \
        }                                                                       \
    } while (0)

static id<MTLDevice> load_device(const char *bundlePath)
{
    if (!bundlePath || strcmp(bundlePath, "--live") == 0) {
        return MTLCreateSystemDefaultDevice();
    }
    NSBundle *b = [NSBundle bundleWithPath:[NSString stringWithUTF8String:bundlePath]];
    if (!b || ![b load]) {
        fprintf(stderr, "FAIL: cannot load bundle %s\n", bundlePath);
        return nil;
    }
    Class devCls = NSClassFromString(@"NinpiaMTLDevice") ?: [b principalClass];
    if (!devCls) {
        fprintf(stderr, "FAIL: NinpiaMTLDevice class not found\n");
        return nil;
    }
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching("IOAccelerator"));
    if (svc == IO_OBJECT_NULL) {
        fprintf(stderr, "FAIL: IOAccelerator not found\n");
        return nil;
    }
    typedef id (*InitFn)(id, SEL, mach_port_t);
    id dev = ((InitFn)objc_msgSend)([devCls alloc], sel_registerName("initWithAcceleratorPort:"), svc);
    IOObjectRelease(svc);
    return dev;
}

static void test_stitchable_reflection(id<MTLDevice> dev)
{
    printf("\n--- Test 1: [[stitchable]] AIR stitching_info & MTLFunction SPIs ---\n");
    NSString *src = @R"(
#include <metal_stdlib>
using namespace metal;
namespace coreimage {
    struct Sampler { float4 s; float4 t; float4 m; float2 dc; };
    struct Destination { float2 c; };
}
[[stitchable]] float4 ci_color_kernel(coreimage::Sampler image, float2 center, float factor, coreimage::Destination _dst) {
    return image.s + float4(center, factor, _dst.c.x);
}
[[stitchable]] float2 ci_warp_kernel(float2 sZ, coreimage::Destination _dst) {
    return sZ + _dst.c;
}
[[stitchable]] half4 ci_half_kernel(half4 inCol, int2 iv, bool flag) {
    return inCol + half4(half(iv.x), half(iv.y), half(flag ? 1 : 0), half(1));
}
)";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:[MTLCompileOptions new] error:&err];
    CHECK(lib != nil, "compile stitchable MSL library (err=%s)",
          err ? err.localizedDescription.UTF8String : "none");
    if (!lib) return;

    // 1a. Color kernel (float4 return, 4 args incl. coreimage::Sampler + coreimage::Destination)
    id<MTLFunction> fnColor = [lib newFunctionWithName:@"ci_color_kernel"];
    CHECK(fnColor != nil && fnColor.functionType == MTLFunctionTypeVisible,
          "ci_color_kernel found with MTLFunctionTypeVisible (%ld)",
          fnColor ? (long)fnColor.functionType : -1L);
    if (fnColor) {
        // Verify bitCodeHash method encoding matches Apple _MTLFunctionInternal
        Method hMeth = class_getInstanceMethod(object_getClass(fnColor), sel_registerName("bitCodeHash"));
        const char *hEnc = hMeth ? method_getTypeEncoding(hMeth) : "";
        CHECK(hEnc && strstr(hEnc, "[32C]") != nullptr,
              "bitCodeHash encoding matches 32-byte pointer ABI (%s)", hEnc ? hEnc : "null");
        const uint8_t *h1 = ((const uint8_t *(*)(id, SEL))objc_msgSend)(fnColor, sel_registerName("bitCodeHash"));
        const uint8_t *h2 = ((const uint8_t *(*)(id, SEL))objc_msgSend)(fnColor, sel_registerName("bitCodeHash"));
        bool nonZero = false;
        if (h1) {
            for (int i = 0; i < 32; ++i) {
                if (h1[i] != 0) nonZero = true;
            }
        }
        CHECK(h1 != nullptr && h1 == h2 && nonZero, "bitCodeHash returns stable non-zero 32-byte digest");

        NSArray *imps = ((id(*)(id, SEL))objc_msgSend)(fnColor, sel_registerName("importedLibraries"));
        CHECK([imps isKindOfClass:[NSArray class]], "importedLibraries responds and returns NSArray");

        id rt = ((id(*)(id, SEL))objc_msgSend)(fnColor, sel_registerName("returnType"));
        NSUInteger retDt = rt ? ((NSUInteger(*)(id, SEL))objc_msgSend)(rt, @selector(dataType)) : 0;
        CHECK(retDt == MTLDataTypeFloat4, "ci_color_kernel returnType.dataType == Float4 (%lu)",
              (unsigned long)retDt);

        NSArray *args = ((id(*)(id, SEL))objc_msgSend)(fnColor, sel_registerName("arguments"));
        CHECK(args.count == 4, "ci_color_kernel arguments.count == 4 (%lu)", (unsigned long)args.count);
        if (args.count == 4) {
            id a0 = args[0];
            id dtd0 = ((id(*)(id, SEL))objc_msgSend)(a0, sel_registerName("dataTypeDescription"));
            NSUInteger a0Type = ((NSUInteger(*)(id, SEL))objc_msgSend)(a0, sel_registerName("type"));
            NSUInteger dtd0Dt = ((NSUInteger(*)(id, SEL))objc_msgSend)(dtd0, @selector(dataType));
            NSString *dtd0Tn = ((id(*)(id, SEL))objc_msgSend)(dtd0, sel_registerName("typeName"));
            NSArray *mems0 = [dtd0 respondsToSelector:@selector(members)]
                                 ? ((id(*)(id, SEL))objc_msgSend)(dtd0, @selector(members))
                                 : nil;
            CHECK(a0Type == 29 && dtd0Dt == MTLDataTypeStruct &&
                      [dtd0Tn isEqualToString:@"coreimage::Sampler"] && mems0.count == 4,
                  "arg[0] image: type=29 struct 'coreimage::Sampler' with 4 members (got ty=%lu dt=%lu tn='%s' m=%lu)",
                  (unsigned long)a0Type, (unsigned long)dtd0Dt,
                  dtd0Tn ? dtd0Tn.UTF8String : "nil", (unsigned long)mems0.count);

            id a1 = args[1];
            id dtd1 = ((id(*)(id, SEL))objc_msgSend)(a1, sel_registerName("dataTypeDescription"));
            NSUInteger a1Type = ((NSUInteger(*)(id, SEL))objc_msgSend)(a1, sel_registerName("type"));
            NSUInteger dtd1Dt = ((NSUInteger(*)(id, SEL))objc_msgSend)(dtd1, @selector(dataType));
            CHECK(a1Type == 18 && dtd1Dt == MTLDataTypeFloat2,
                  "arg[1] center: type=18 Float2 (got ty=%lu dt=%lu)",
                  (unsigned long)a1Type, (unsigned long)dtd1Dt);

            id a2 = args[2];
            id dtd2 = ((id(*)(id, SEL))objc_msgSend)(a2, sel_registerName("dataTypeDescription"));
            NSUInteger dtd2Dt = ((NSUInteger(*)(id, SEL))objc_msgSend)(dtd2, @selector(dataType));
            CHECK(dtd2Dt == MTLDataTypeFloat, "arg[2] factor: Float (got dt=%lu)",
                  (unsigned long)dtd2Dt);

            id a3 = args[3];
            id dtd3 = ((id(*)(id, SEL))objc_msgSend)(a3, sel_registerName("dataTypeDescription"));
            NSString *dtd3Tn = ((id(*)(id, SEL))objc_msgSend)(dtd3, sel_registerName("typeName"));
            CHECK([dtd3Tn isEqualToString:@"coreimage::Destination"],
                  "arg[3] _dst: struct 'coreimage::Destination' (got '%s')",
                  dtd3Tn ? dtd3Tn.UTF8String : "nil");
        }
    }

    // 1b. Warp kernel (float2 return, 2 args)
    id<MTLFunction> fnWarp = [lib newFunctionWithName:@"ci_warp_kernel"];
    if (fnWarp) {
        id rt = ((id(*)(id, SEL))objc_msgSend)(fnWarp, sel_registerName("returnType"));
        NSUInteger retDt = rt ? ((NSUInteger(*)(id, SEL))objc_msgSend)(rt, @selector(dataType)) : 0;
        NSArray *args = ((id(*)(id, SEL))objc_msgSend)(fnWarp, sel_registerName("arguments"));
        CHECK(retDt == MTLDataTypeFloat2 && args.count == 2,
              "ci_warp_kernel returnType==Float2 (%lu) & args==2 (%lu)",
              (unsigned long)retDt, (unsigned long)args.count);
    } else {
        CHECK(false, "ci_warp_kernel found");
    }

    // 1c. Half4 kernel (half4 return, int2 + bool args)
    id<MTLFunction> fnHalf = [lib newFunctionWithName:@"ci_half_kernel"];
    if (fnHalf) {
        id rt = ((id(*)(id, SEL))objc_msgSend)(fnHalf, sel_registerName("returnType"));
        NSUInteger retDt = rt ? ((NSUInteger(*)(id, SEL))objc_msgSend)(rt, @selector(dataType)) : 0;
        NSArray *args = ((id(*)(id, SEL))objc_msgSend)(fnHalf, sel_registerName("arguments"));
        NSUInteger dt0 = 0, dt1 = 0, dt2 = 0;
        if (args.count == 3) {
            dt0 = ((NSUInteger(*)(id, SEL))objc_msgSend)(args[0], @selector(dataType));
            dt1 = ((NSUInteger(*)(id, SEL))objc_msgSend)(args[1], @selector(dataType));
            dt2 = ((NSUInteger(*)(id, SEL))objc_msgSend)(args[2], @selector(dataType));
        }
        CHECK(retDt == MTLDataTypeHalf4 && dt0 == MTLDataTypeHalf4 &&
                  dt1 == MTLDataTypeInt2 && dt2 == MTLDataTypeBool,
              "ci_half_kernel returnType==Half4 (%lu), args=(Half4=%lu, Int2=%lu, Bool=%lu)",
              (unsigned long)retDt, (unsigned long)dt0, (unsigned long)dt1, (unsigned long)dt2);
    } else {
        CHECK(false, "ci_half_kernel found");
    }
}

static void test_usage_unknown_and_ci_render(id<MTLDevice> dev)
{
    printf("\n--- Test 2: MTLTextureUsageUnknown (0) & CIRenderDestination ---\n");
    const NSUInteger W = 64, H = 64;

    // 2a. Plain 2D BGRA8Unorm with usage=MTLTextureUsageUnknown (0)
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:W
                                                                                 height:H
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageUnknown;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
    CHECK(tex != nil && (tex.usage & MTLTextureUsageShaderWrite) != 0 &&
              (tex.usage & MTLTextureUsageShaderRead) != 0 &&
              (tex.usage & MTLTextureUsageRenderTarget) != 0,
          "plain 2D usage=0 normalizes to Read|Write|RT (0x%lx)", (unsigned long)tex.usage);

    // 2b. Depth texture with usage=0 must NOT get ShaderWrite
    MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                  width:32
                                                                                 height:32
                                                                              mipmapped:NO];
    dd.storageMode = MTLStorageModePrivate;
    dd.usage = MTLTextureUsageUnknown;
    id<MTLTexture> dtex = [dev newTextureWithDescriptor:dd];
    CHECK(dtex != nil && (dtex.usage & MTLTextureUsageShaderWrite) == 0 &&
              (dtex.usage & MTLTextureUsageRenderTarget) != 0,
          "depth usage=0 omits ShaderWrite (0x%lx)", (unsigned long)dtex.usage);

    // 2c. IOSurface-backed BGRA8Unorm drawable texture with usage=0
    NSDictionary *surfProps = @{
        (id)kIOSurfaceWidth: @(W),
        (id)kIOSurfaceHeight: @(H),
        (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfaceBytesPerRow: @(W * 4),
        (id)kIOSurfaceAllocSize: @(W * H * 4),
        (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA'),
    };
    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)surfProps);
    MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:W
                                                                                 height:H
                                                                              mipmapped:NO];
    sd.usage = MTLTextureUsageUnknown;
    id<MTLTexture> ioTex = [dev newTextureWithDescriptor:sd iosurface:surf plane:0];
    CHECK(ioTex != nil && (ioTex.usage & MTLTextureUsageShaderWrite) != 0,
          "IOSurface drawable usage=0 includes ShaderWrite (0x%lx)", (unsigned long)ioTex.usage);

    // 2d. CoreImage CIRenderDestination on usage=0 texture + pixel verify!
    CIContext *ctx = [CIContext contextWithMTLDevice:dev];
    id<MTLCommandQueue> q = [dev newCommandQueue];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    CIRenderDestination *dest = [[CIRenderDestination alloc] initWithMTLTexture:tex commandBuffer:cb];
    CHECK(dest != nil, "CIRenderDestination accepts usage=0 MTLTexture");
    if (dest && ctx) {
        CIImage *img = [[CIImage imageWithColor:[CIColor colorWithRed:0.25 green:0.5 blue:0.75 alpha:1.0]]
            imageByCroppingToRect:CGRectMake(0, 0, W, H)];
        NSError *rerr = nil;
        CIRenderTask *task = [ctx startTaskToRender:img toDestination:dest error:&rerr];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(task != nil && !rerr && cb.status == MTLCommandBufferStatusCompleted,
              "CIContext render to usage=0 CIRenderDestination completed (err=%s status=%lu)",
              rerr ? rerr.localizedDescription.UTF8String : "none", (unsigned long)cb.status);
        uint8_t px[4] = {0, 0, 0, 0};
        [tex getBytes:px bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(W / 2, H / 2, 1, 1) mipmapLevel:0];
        // BGRA8Unorm expected roughly B~191, G~128, R~64, A=255 (color space conversion may shift slightly)
        CHECK(px[3] == 255 && px[0] > 100 && px[1] > 60 && px[2] > 20,
              "CIRenderDestination output pixel valid BGRA=(%u,%u,%u,%u)",
              px[0], px[1], px[2], px[3]);
    }
    if (surf) CFRelease(surf);
}

static void test_photobooth_cikernels(id<MTLDevice> dev)
{
    printf("\n--- Test 3: Photo Booth fisheye / stretch / mirroredge .cikernel end-to-end ---\n");
    const char *paths[3] = {
        "/System/Applications/Photo Booth.app/Contents/Resources/fisheye.cikernel",
        "/System/Applications/Photo Booth.app/Contents/Resources/stretch.cikernel",
        "/System/Applications/Photo Booth.app/Contents/Resources/mirroredge.cikernel",
    };
    bool isWarp[3] = { false, false, true };
    CIContext *ctx = [CIContext contextWithMTLDevice:dev];
    CIImage *input = [[CIImage imageWithColor:[CIColor colorWithRed:0.8 green:0.3 blue:0.2 alpha:1.0]]
        imageByCroppingToRect:CGRectMake(0, 0, 64, 64)];

    for (int i = 0; i < 3; ++i) {
        NSString *p = [NSString stringWithUTF8String:paths[i]];
        NSError *ferr = nil;
        NSString *src = [NSString stringWithContentsOfFile:p encoding:NSUTF8StringEncoding error:&ferr];
        if (!src) {
            printf("  [SKIP] missing %s\n", paths[i]);
            continue;
        }
        @try {
            CIImage *outImg = nil;
            if (isWarp[i]) {
                CIWarpKernel *wk = [CIWarpKernel kernelWithString:src];
                CHECK(wk != nil, "CIWarpKernel loaded: %s", p.lastPathComponent.UTF8String);
                if (wk) {
                    outImg = [wk applyWithExtent:CGRectMake(0, 0, 64, 64)
                                     roiCallback:^CGRect(int idx, CGRect destRect) { (void)idx; return destRect; }
                                      inputImage:input
                                       arguments:@[[CIVector vectorWithX:64 Y:64]]];
                }
            } else {
                CIKernel *ck = [CIKernel kernelWithString:src];
                CHECK(ck != nil, "CIKernel loaded: %s", p.lastPathComponent.UTF8String);
                if (ck) {
                    CISampler *smp = [CISampler samplerWithImage:input];
                    NSArray *args = (i == 0)
                        ? @[smp, [CIVector vectorWithX:32 Y:32], @32.0]
                        : @[smp, [CIVector vectorWithX:32 Y:32], @20.0, @5.0, @10.0];
                    outImg = [ck applyWithExtent:CGRectMake(0, 0, 64, 64)
                                     roiCallback:^CGRect(int idx, CGRect destRect) { (void)idx; return destRect; }
                                       arguments:args];
                }
            }
            if (outImg && ctx) {
                CGImageRef cg = [ctx createCGImage:outImg fromRect:CGRectMake(0, 0, 64, 64)];
                CHECK(cg != nullptr && CGImageGetWidth(cg) == 64 && CGImageGetHeight(cg) == 64,
                      "CIContext rendered CGImage for %s (%zux%zu)",
                      p.lastPathComponent.UTF8String,
                      cg ? CGImageGetWidth(cg) : 0ul, cg ? CGImageGetHeight(cg) : 0ul);
                if (cg) CGImageRelease(cg);
            }
        } @catch (NSException *ex) {
            CHECK(false, "%s threw exception %s: %s",
                  p.lastPathComponent.UTF8String, ex.name.UTF8String, ex.reason.UTF8String);
        }
    }
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        const char *arg = (argc > 1) ? argv[1] : "--live";
        bool runLiveCiKernels = (strcmp(arg, "--live") == 0);
        id<MTLDevice> dev = load_device(arg);
        if (!dev) return 1;
        printf("=== CoreImage Regression Test (%s) on %s ===\n",
               arg, dev.name.UTF8String);

        test_stitchable_reflection(dev);
        test_usage_unknown_and_ci_render(dev);
        if (runLiveCiKernels) {
            test_photobooth_cikernels(dev);
        } else {
            printf("\n(Note: pass --live after --upgrade-ws to also exercise +[CIKernel kernelWithString:] on Photo Booth .cikernel files)\n");
        }

        printf("\n=== COREIMAGE SUITE: %s (failures=%d) ===\n",
               gFails == 0 ? "PASS" : "FAIL", gFails);
        return (gFails == 0) ? 0 : 1;
    }
}
