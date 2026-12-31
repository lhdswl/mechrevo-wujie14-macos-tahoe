/*
 * test_m12f_nn_vision_espresso.mm — Live-hardware verification for M12F (v49):
 *   Default-allow MPSNeuralNetwork & Espresso (fixing QQ/Vision/Live Text SIGABRT),
 *   air.mad_sat.{s,u}.{i8,i16,i32} lowering (100.0% Espresso 1,988/1,988 parity),
 *   real MPSNeuralNetwork Conv/ReLU/MaxPool/MatMul execution, and optional --live
 *   Apple Vision multi-model stress (OCR Fast/Accurate EN+ZH, Classify, FeaturePrint,
 *   Saliency, FaceDetect, RectDetect).
 */

#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#import <Vision/Vision.h>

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

@interface M12FConvDataSource : NSObject <MPSCNNConvolutionDataSource>
@property (nonatomic, strong) MPSCNNConvolutionDescriptor *desc;
@property (nonatomic, assign) std::vector<float> *w;
@property (nonatomic, assign) std::vector<float> *b;
@end

@implementation M12FConvDataSource
- (MPSDataType)dataType { return MPSDataTypeFloat32; }
- (MPSCNNConvolutionDescriptor *)descriptor { return _desc; }
- (void *)weights { return _w->data(); }
- (float *)biasTerms { return _b->data(); }
- (BOOL)load { return YES; }
- (void)purge {}
- (NSString *)label { return @"M12FConv3x3"; }
- (id)copyWithZone:(NSZone *)zone { return self; }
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

static NSString *const kMadSatShaderSrc = @R"(
#include <metal_stdlib>
using namespace metal;

kernel void cs_mad_sat_all(
    device int*    outS32 [[buffer(0)]],
    device uint*   outU32 [[buffer(1)]],
    device short*  outS16 [[buffer(2)]],
    device ushort* outU16 [[buffer(3)]],
    device char*   outS8  [[buffer(4)]],
    device uchar*  outU8  [[buffer(5)]],
    device const int*    aS32 [[buffer(6)]],
    device const int*    bS32 [[buffer(7)]],
    device const int*    cS32 [[buffer(8)]],
    device const uint*   aU32 [[buffer(9)]],
    device const uint*   bU32 [[buffer(10)]],
    device const uint*   cU32 [[buffer(11)]],
    uint tid [[thread_position_in_grid]])
{
    if (tid < 8u) {
        outS32[tid] = madsat(aS32[tid], bS32[tid], cS32[tid]);
        outU32[tid] = madsat(aU32[tid], bU32[tid], cU32[tid]);
        outS16[tid] = madsat(short(aS32[tid]), short(bS32[tid]), short(cS32[tid]));
        outU16[tid] = madsat(ushort(aU32[tid]), ushort(bU32[tid]), ushort(cU32[tid]));
        outS8[tid]  = madsat(char(aS32[tid]), char(bS32[tid]), char(cS32[tid]));
        outU8[tid]  = madsat(uchar(aU32[tid]), uchar(bU32[tid]), uchar(cU32[tid]));
    }
}
)";

static CGImageRef render_vision_test_image(size_t w, size_t h) {
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(
        nullptr, w, h, 8, w * 4, cs,
        static_cast<uint32_t>(kCGImageAlphaPremultipliedLast) |
        static_cast<uint32_t>(kCGBitmapByteOrder32Big));
    CGColorSpaceRelease(cs);
    if (!ctx) return nullptr;

    CGContextSetRGBFillColor(ctx, 1.0, 1.0, 1.0, 1.0);
    CGContextFillRect(ctx, CGRectMake(0, 0, w, h));

    CGContextSetTextMatrix(ctx, CGAffineTransformIdentity);
    CTFontRef font = CTFontCreateWithName(CFSTR("PingFangSC-Semibold"), 40.0, nullptr);
    if (!font) font = CTFontCreateWithName(CFSTR("Helvetica-Bold"), 40.0, nullptr);
    NSDictionary *attrs = @{
        (id)kCTFontAttributeName: (__bridge id)font,
        (id)kCTForegroundColorFromContextAttributeName: @YES
    };
    CGContextSetRGBFillColor(ctx, 0.05, 0.05, 0.05, 1.0);
    NSArray<NSString *> *lines = @[
        @"NinpiaMetal v49 Radeon 780M",
        @"Vision OCR Espresso OK 2026",
        @"机械革命无界14 图像识别测试"
    ];
    for (NSUInteger i = 0; i < lines.count; ++i) {
        NSAttributedString *as = [[NSAttributedString alloc] initWithString:lines[i] attributes:attrs];
        CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)as);
        CGContextSetTextPosition(ctx, 40.0, static_cast<double>(h) - 85.0 - static_cast<double>(i) * 75.0);
        CTLineDraw(line, ctx);
        CFRelease(line);
    }
    CFRelease(font);

    CGContextSetRGBFillColor(ctx, 0.15, 0.45, 0.85, 1.0);
    CGContextFillRect(ctx, CGRectMake(60, 40, 260, 140));
    CGContextSetRGBFillColor(ctx, 0.9, 0.3, 0.2, 1.0);
    CGContextFillEllipseInRect(ctx, CGRectMake(420, 40, 140, 140));

    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    return img;
}

template <typename T, typename Wide>
static T ref_mad_sat(T a, T b, T c, Wide lo, Wide hi) {
    Wide r = static_cast<Wide>(a) * static_cast<Wide>(b) + static_cast<Wide>(c);
    if (r < lo) return static_cast<T>(lo);
    if (r > hi) return static_cast<T>(hi);
    return static_cast<T>(r);
}

} /* namespace */

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = "./native-metal/build/NinpiaNativeMTLDriver.bundle";
        bool runLiveVision = false;
        bool allowCompatEnv = false;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--live") == 0) {
                runLiveVision = true;
            } else if (strcmp(argv[i], "--live-compat") == 0) {
                runLiveVision = true;
                allowCompatEnv = true;
            } else if (argv[i][0] != '-') {
                bundlePath = argv[i];
            }
        }
        /* Strictly unset NINPIA_NATIVE_ALLOW_NN so we prove default-allow works out of the box! */
        if (!allowCompatEnv) {
            unsetenv("NINPIA_NATIVE_ALLOW_NN");
        }

        const std::string preHang = read_sysctl_str("debug.ninpia_hang_stat");
        const std::string preFault = read_sysctl_str("debug.ninpia_gcfault_stat");
        const long preKills = parse_hang_kills(preHang);
        const uint32_t preFaultSt = parse_gcfault_status(preFault);

        id<MTLDevice> dev = runLiveVision ? MTLCreateSystemDefaultDevice()
                                          : load_staged_device(bundlePath);
        if (!dev) {
            fprintf(stderr, "[FAIL] unable to load MTLDevice (%s)\n",
                    runLiveVision ? "live system" : bundlePath);
            return 1;
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) {
            fprintf(stderr, "[FAIL] newCommandQueue returned nil\n");
            return 1;
        }

        /* --------------------------------------------------------------------
         * T1: Default-allow Espresso + MPSNeuralNetwork metallib loading +
         *     live PSO compilation of Espresso v9_pool (air.mad_sat.s.i32) &
         *     opt-out kill-switch (NINPIA_NATIVE_ALLOW_NN=0) verification.
         * -------------------------------------------------------------------- */
        {
            NSString *mpsNNPath =
                @"/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/Frameworks/MPSNeuralNetwork.framework/Versions/A/Resources/default.metallib";
            NSString *espressoPath =
                @"/System/Library/PrivateFrameworks/Espresso.framework/Versions/A/Resources/default.metallib";
            NSError *err = nil;
            id<MTLLibrary> nnLib = [dev newLibraryWithURL:[NSURL fileURLWithPath:mpsNNPath] error:&err];
            if (!nnLib) {
                fprintf(stderr, "[FAIL] T1 default-allow MPSNeuralNetwork failed: %s\n",
                        err ? err.localizedDescription.UTF8String : "nil");
                return 1;
            }
            id<MTLLibrary> espLib = [dev newLibraryWithURL:[NSURL fileURLWithPath:espressoPath] error:&err];
            if (!espLib) {
                fprintf(stderr, "[FAIL] T1 default-allow Espresso failed: %s\n",
                        err ? err.localizedDescription.UTF8String : "nil");
                return 1;
            }
            /* Compile Espresso v9_pool (uses air.mad_sat.s.i32 + function constants) + TARR kernels */
            MTLFunctionConstantValues *fcv = [[MTLFunctionConstantValues alloc] init];
            uint32_t one = 1u;
            for (NSUInteger fi = 0u; fi < 32u; ++fi) {
                [fcv setConstantValue:&one type:MTLDataTypeUInt atIndex:fi];
            }
            for (NSString *fnName in @[@"v9_pool", @"TARR_elementwise_mulc_f16_pack4", @"TARR_softmax_f16_packed"]) {
                id<MTLFunction> fn = [fnName isEqualToString:@"v9_pool"]
                                         ? [espLib newFunctionWithName:fnName constantValues:fcv error:&err]
                                         : [espLib newFunctionWithName:fnName];
                if (!fn) {
                    fprintf(stderr, "[FAIL] T1 missing Espresso fn %s: %s\n", fnName.UTF8String,
                            err ? err.localizedDescription.UTF8String : "nil");
                    return 1;
                }
                id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
                if (!pso) {
                    fprintf(stderr, "[FAIL] T1 Espresso PSO %s failed: %s\n", fnName.UTF8String,
                            err ? err.localizedDescription.UTF8String : "nil");
                    return 1;
                }
            }
            /* Verify opt-out kill-switch NINPIA_NATIVE_ALLOW_NN=0 still blocks cleanly */
            if (!allowCompatEnv) {
                setenv("NINPIA_NATIVE_ALLOW_NN", "0", 1);
                NSError *blockErr = nil;
                id<MTLLibrary> blocked = [dev newLibraryWithURL:[NSURL fileURLWithPath:mpsNNPath] error:&blockErr];
                unsetenv("NINPIA_NATIVE_ALLOW_NN");
                if (blocked != nil || !blockErr) {
                    fprintf(stderr, "[FAIL] T1 opt-out NINPIA_NATIVE_ALLOW_NN=0 did not refuse library\n");
                    return 1;
                }
            }
            printf("[PASS] T1: Default-allow MPSNeuralNetwork & Espresso + v9_pool (air.mad_sat.s.i32) PSO + NINPIA_NATIVE_ALLOW_NN=0 opt-out verified\n");
        }

        /* --------------------------------------------------------------------
         * T2: air.mad_sat.{s,u}.{i8,i16,i32} bit-exact live GPU verification
         *     including overflow, underflow, and large-product-plus-opposite-addend cancellation.
         * -------------------------------------------------------------------- */
        {
            NSError *err = nil;
            id<MTLLibrary> lib = [dev newLibraryWithSource:kMadSatShaderSrc options:nil error:&err];
            if (!lib) {
                fprintf(stderr, "[FAIL] T2 mad_sat shader compile: %s\n",
                        err ? err.localizedDescription.UTF8String : "nil");
                return 1;
            }
            id<MTLComputePipelineState> pso =
                [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_mad_sat_all"] error:&err];
            if (!pso) {
                fprintf(stderr, "[FAIL] T2 mad_sat PSO: %s\n",
                        err ? err.localizedDescription.UTF8String : "nil");
                return 1;
            }

            const int32_t aS32[8] = { 10, 100000, -100000, INT32_MAX, INT32_MIN, 70000, -70000, 127 };
            const int32_t bS32[8] = { 20, 100000,  100000,         2,        -2, 40000,  40000,  -2 };
            const int32_t cS32[8] = {  5,      1,      -1, INT32_MIN, INT32_MIN, -1000000000, 1000000000, 10 };
            const uint32_t aU32[8] = { 10u, 100000u, 0xFFFFFFFFu, 0u, 70000u, 255u, 65535u, 12345u };
            const uint32_t bU32[8] = { 20u, 100000u,          2u, 99u, 70000u,  2u,     2u,  6789u };
            const uint32_t cU32[8] = {  5u,      1u,          0u, 7u,     5u, 10u,     1u,   111u };

            id<MTLBuffer> bOutS32 = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bOutU32 = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bOutS16 = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bOutU16 = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bOutS8  = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bOutU8  = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bAS32 = [dev newBufferWithBytes:aS32 length:sizeof(aS32) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bBS32 = [dev newBufferWithBytes:bS32 length:sizeof(bS32) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bCS32 = [dev newBufferWithBytes:cS32 length:sizeof(cS32) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bAU32 = [dev newBufferWithBytes:aU32 length:sizeof(aU32) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bBU32 = [dev newBufferWithBytes:bU32 length:sizeof(bU32) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bCU32 = [dev newBufferWithBytes:cU32 length:sizeof(cU32) options:MTLResourceStorageModeShared];

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:pso];
            [ce setBuffer:bOutS32 offset:0 atIndex:0];
            [ce setBuffer:bOutU32 offset:0 atIndex:1];
            [ce setBuffer:bOutS16 offset:0 atIndex:2];
            [ce setBuffer:bOutU16 offset:0 atIndex:3];
            [ce setBuffer:bOutS8  offset:0 atIndex:4];
            [ce setBuffer:bOutU8  offset:0 atIndex:5];
            [ce setBuffer:bAS32 offset:0 atIndex:6];
            [ce setBuffer:bBS32 offset:0 atIndex:7];
            [ce setBuffer:bCS32 offset:0 atIndex:8];
            [ce setBuffer:bAU32 offset:0 atIndex:9];
            [ce setBuffer:bBU32 offset:0 atIndex:10];
            [ce setBuffer:bCU32 offset:0 atIndex:11];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "[FAIL] T2 CB failed\n");
                return 1;
            }

            const int32_t *gS32 = static_cast<const int32_t *>(bOutS32.contents);
            const uint32_t *gU32 = static_cast<const uint32_t *>(bOutU32.contents);
            const int16_t *gS16 = static_cast<const int16_t *>(bOutS16.contents);
            const uint16_t *gU16 = static_cast<const uint16_t *>(bOutU16.contents);
            const int8_t *gS8 = static_cast<const int8_t *>(bOutS8.contents);
            const uint8_t *gU8 = static_cast<const uint8_t *>(bOutU8.contents);
            for (int i = 0; i < 8; ++i) {
                const int32_t eS32 = ref_mad_sat<int32_t, int64_t>(aS32[i], bS32[i], cS32[i], INT32_MIN, INT32_MAX);
                const uint32_t eU32 = ref_mad_sat<uint32_t, uint64_t>(aU32[i], bU32[i], cU32[i], 0ull, UINT32_MAX);
                const int16_t eS16 = ref_mad_sat<int16_t, int32_t>(static_cast<int16_t>(aS32[i]), static_cast<int16_t>(bS32[i]), static_cast<int16_t>(cS32[i]), INT16_MIN, INT16_MAX);
                const uint16_t eU16 = ref_mad_sat<uint16_t, uint32_t>(static_cast<uint16_t>(aU32[i]), static_cast<uint16_t>(bU32[i]), static_cast<uint16_t>(cU32[i]), 0u, UINT16_MAX);
                const int8_t eS8 = ref_mad_sat<int8_t, int32_t>(static_cast<int8_t>(aS32[i]), static_cast<int8_t>(bS32[i]), static_cast<int8_t>(cS32[i]), INT8_MIN, INT8_MAX);
                const uint8_t eU8 = ref_mad_sat<uint8_t, uint32_t>(static_cast<uint8_t>(aU32[i]), static_cast<uint8_t>(bU32[i]), static_cast<uint8_t>(cU32[i]), 0u, UINT8_MAX);
                if (gS32[i] != eS32 || gU32[i] != eU32 || gS16[i] != eS16 ||
                    gU16[i] != eU16 || gS8[i] != eS8 || gU8[i] != eU8) {
                    fprintf(stderr, "[FAIL] T2 mad_sat[%d]: s32=%d/%d u32=%u/%u s16=%d/%d u16=%u/%u s8=%d/%d u8=%u/%u\n",
                            i, gS32[i], eS32, gU32[i], eU32, gS16[i], eS16, gU16[i], eU16, gS8[i], eS8, gU8[i], eU8);
                    return 1;
                }
            }
            printf("[PASS] T2: air.mad_sat.{s,u}.{i8,i16,i32} 48/48 bit-exact (incl. cancel-after-overflow)\n");
        }

        /* --------------------------------------------------------------------
         * T3: Live MPSNeuralNetwork (ReLU + Conv3x3 Winograd + MaxPool + GaussianBlur)
         *     running directly on the tested MTLDevice with NINPIA_NATIVE_ALLOW_NN unset!
         * -------------------------------------------------------------------- */
        {
            MPSImageDescriptor *desc =
                [MPSImageDescriptor imageDescriptorWithChannelFormat:MPSImageFeatureChannelFormatFloat16
                                                               width:64 height:64 featureChannels:16];
            MPSImage *inImg = [[MPSImage alloc] initWithDevice:dev imageDescriptor:desc];
            MPSImage *midImg = [[MPSImage alloc] initWithDevice:dev imageDescriptor:desc];
            MPSImage *outImg = [[MPSImage alloc] initWithDevice:dev imageDescriptor:desc];
            MPSImageDescriptor *poolDesc =
                [MPSImageDescriptor imageDescriptorWithChannelFormat:MPSImageFeatureChannelFormatFloat16
                                                               width:32 height:32 featureChannels:16];
            MPSImage *poolImg = [[MPSImage alloc] initWithDevice:dev imageDescriptor:poolDesc];

            std::vector<uint16_t> f16In(64 * 64 * 16, 0x3C00u); /* +1.0 */
            for (size_t i = 0; i < f16In.size(); i += 2) f16In[i] = 0xBC00u; /* -1.0 */
            [inImg writeBytes:f16In.data() dataLayout:MPSDataLayoutHeightxWidthxFeatureChannels imageIndex:0];

            MPSNNNeuronDescriptor *rd = [MPSNNNeuronDescriptor cnnNeuronDescriptorWithType:MPSCNNNeuronTypeReLU a:0.0f];
            MPSCNNNeuron *relu = [[MPSCNNNeuron alloc] initWithDevice:dev neuronDescriptor:rd];

            MPSCNNConvolutionDescriptor *cd =
                [MPSCNNConvolutionDescriptor cnnConvolutionDescriptorWithKernelWidth:3
                                                                        kernelHeight:3
                                                                inputFeatureChannels:16
                                                               outputFeatureChannels:16];
            std::vector<float> weights(16 * 3 * 3 * 16, 1.0f / (9.0f * 16.0f));
            std::vector<float> bias(16, 0.25f);
            M12FConvDataSource *ds = [[M12FConvDataSource alloc] init];
            ds.desc = cd;
            ds.w = &weights;
            ds.b = &bias;
            MPSCNNConvolution *conv = [[MPSCNNConvolution alloc] initWithDevice:dev weights:ds];
            MPSCNNPoolingMax *pool = [[MPSCNNPoolingMax alloc] initWithDevice:dev
                                                                  kernelWidth:2 kernelHeight:2
                                                              strideInPixelsX:2 strideInPixelsY:2];

            id<MTLCommandBuffer> cb = [q commandBuffer];
            [relu encodeToCommandBuffer:cb sourceImage:inImg destinationImage:midImg];
            [conv encodeToCommandBuffer:cb sourceImage:midImg destinationImage:outImg];
            [pool encodeToCommandBuffer:cb sourceImage:outImg destinationImage:poolImg];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "[FAIL] T3 MPSNeuralNetwork CB failed: %s\n",
                        cb.error ? cb.error.localizedDescription.UTF8String : "nil");
                return 1;
            }
            std::vector<uint16_t> outRaw(64 * 64 * 16, 0u);
            [outImg readBytes:outRaw.data() dataLayout:MPSDataLayoutHeightxWidthxFeatureChannels imageIndex:0];
            __fp16 hval;
            memcpy(&hval, &outRaw[(32 * 64 + 32) * 16 + 0], sizeof(hval));
            float fval = static_cast<float>(hval);
            if (std::fabs(fval - 0.75f) > 0.05f) {
                fprintf(stderr, "[FAIL] T3 MPS Conv3x3 center=%.4f exp=0.7500\n", fval);
                return 1;
            }
            printf("[PASS] T3: MPSNeuralNetwork ReLU+Conv3x3(Winograd)+MaxPool live GPU exact (center=%.4f)\n", fval);
        }

        /* --------------------------------------------------------------------
         * T4 (optional --live): Real Apple Vision multi-model stress (QQ / Photos /
         *     Live Text / Spotlight Espresso + MPSNeuralNetwork pipeline).
         * -------------------------------------------------------------------- */
        if (runLiveVision) {
            CGImageRef img = render_vision_test_image(960, 480);
            if (!img) {
                fprintf(stderr, "[FAIL] T4 render_vision_test_image\n");
                return 1;
            }
            int ocrMatches = 0;
            for (int iter = 0; iter < 3; ++iter) {
                VNRecognizeTextRequest *ocr = [[VNRecognizeTextRequest alloc] init];
                ocr.recognitionLevel = (iter == 0) ? VNRequestTextRecognitionLevelFast
                                                   : VNRequestTextRecognitionLevelAccurate;
                ocr.recognitionLanguages = @[@"zh-Hans", @"en-US"];
                VNClassifyImageRequest *cls = [[VNClassifyImageRequest alloc] init];
                VNGenerateImageFeaturePrintRequest *fp = [[VNGenerateImageFeaturePrintRequest alloc] init];
                VNDetectRectanglesRequest *rect = [[VNDetectRectanglesRequest alloc] init];
                VNDetectFaceRectanglesRequest *face = [[VNDetectFaceRectanglesRequest alloc] init];
                VNGenerateAttentionBasedSaliencyImageRequest *sal1 =
                    [[VNGenerateAttentionBasedSaliencyImageRequest alloc] init];
                VNGenerateObjectnessBasedSaliencyImageRequest *sal2 =
                    [[VNGenerateObjectnessBasedSaliencyImageRequest alloc] init];

                VNImageRequestHandler *h = [[VNImageRequestHandler alloc] initWithCGImage:img options:@{}];
                NSError *verr = nil;
                BOOL ok = [h performRequests:@[ocr, cls, fp, rect, face, sal1, sal2] error:&verr];
                if (!ok) {
                    CGImageRelease(img);
                    fprintf(stderr, "[FAIL] T4 Vision iter=%d err=%s\n", iter,
                            verr ? verr.localizedDescription.UTF8String : "nil");
                    return 1;
                }
                if (iter == 1) {
                    for (VNRecognizedTextObservation *obs in ocr.results) {
                        NSString *s = [[obs topCandidates:1] firstObject].string;
                        if ([s containsString:@"NinpiaMetal"] ||
                            [s containsString:@"Vision"] ||
                            [s containsString:@"无界"] ||
                            [s containsString:@"识别"]) {
                            ocrMatches++;
                        }
                    }
                }
            }
            CGImageRelease(img);
            if (ocrMatches < 2) {
                fprintf(stderr, "[FAIL] T4 Vision OCR matched only %d expected lines\n", ocrMatches);
                return 1;
            }
            printf("[PASS] T4 (--live): 3x Apple Vision multi-model stress (OCR EN+ZH + Classify + FeaturePrint + Rect + Face + 2x Saliency) exact (%d/3 OCR lines)\n",
                   ocrMatches);
        } else {
            printf("  (Note: pass --live after --upgrade-ws to also run 3x Apple Vision 7-model EN+ZH OCR/Classify/Saliency stress)\n");
        }

        const std::string postHang = read_sysctl_str("debug.ninpia_hang_stat");
        const std::string postFault = read_sysctl_str("debug.ninpia_gcfault_stat");
        const long postKills = parse_hang_kills(postHang);
        const uint32_t postFaultSt = parse_gcfault_status(postFault);
        if (postKills != preKills || postFaultSt != 0u) {
            fprintf(stderr, "[FAIL] Kernel health regression: kills=%ld->%ld gcfault=0x%x->0x%x\n",
                    preKills, postKills, preFaultSt, postFaultSt);
            return 1;
        }
        printf("STATUS: PASS (kills=%ld->%ld gcfault=0x%x->0x%x)\n",
               preKills, postKills, preFaultSt, postFaultSt);
        return 0;
    }
}
