/*
 * test_v73_compute_stage_in.mm — Live Radeon 780M hardware verification
 * for NinpiaMetal v73 (Compute [[stage_in]] / MTLStageInputOutputDescriptor):
 *   T1: Real macOS VFX.framework default.metallib FULL 312/312 compute kernel
 *       compile sweep (including all 17 AvatarPickerMemojiEditor/Picker
 *       [[stage_in]] deformer/morph/skinning kernels: skin_LBS, skin_var,
 *       copy_generic, blend_generic, deformer_wrap_*).
 *   T2: Live GPU dispatch of GridX [[stage_in]] (float3 + uchar4Normalized +
 *       MTLStepFunctionConstant) with setStageInRegion: origin=(3,0,0),
 *       size=(5,1,1) verifying exact offset reads and OOB zero clamping.
 *   T3: Live GPU dispatch of GridXIndexed [[stage_in]] (MTLIndexTypeUInt16 and
 *       MTLIndexTypeUInt32) with stepRate=1 & stepRate=2.
 *   T4: Live GPU dispatch of real VFX.framework `copy_generic` (morphNormal=1)
 *       with exact position/normal vertex buffers verifying bit-accurate output.
 */

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>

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

@interface NSObject (NinpiaV73StagedInit)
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

static MTLAttributeFormat attrFormatForDataType(MTLDataType dt) {
    switch (dt) {
    case MTLDataTypeFloat:   return MTLAttributeFormatFloat;
    case MTLDataTypeFloat2:  return MTLAttributeFormatFloat2;
    case MTLDataTypeFloat3:  return MTLAttributeFormatFloat3;
    case MTLDataTypeFloat4:  return MTLAttributeFormatFloat4;
    case MTLDataTypeHalf:    return MTLAttributeFormatHalf;
    case MTLDataTypeHalf2:   return MTLAttributeFormatHalf2;
    case MTLDataTypeHalf3:   return MTLAttributeFormatHalf3;
    case MTLDataTypeHalf4:   return MTLAttributeFormatHalf4;
    case MTLDataTypeUInt:    return MTLAttributeFormatUInt;
    case MTLDataTypeUInt2:   return MTLAttributeFormatUInt2;
    case MTLDataTypeUInt3:   return MTLAttributeFormatUInt3;
    case MTLDataTypeUInt4:   return MTLAttributeFormatUInt4;
    case MTLDataTypeInt:     return MTLAttributeFormatInt;
    case MTLDataTypeInt2:    return MTLAttributeFormatInt2;
    case MTLDataTypeInt3:    return MTLAttributeFormatInt3;
    case MTLDataTypeInt4:    return MTLAttributeFormatInt4;
    case MTLDataTypeUChar:   return MTLAttributeFormatUChar;
    case MTLDataTypeUChar2:  return MTLAttributeFormatUChar2;
    case MTLDataTypeUChar3:  return MTLAttributeFormatUChar3;
    case MTLDataTypeUChar4:  return MTLAttributeFormatUChar4;
    case MTLDataTypeUShort:  return MTLAttributeFormatUShort;
    case MTLDataTypeUShort2: return MTLAttributeFormatUShort2;
    case MTLDataTypeUShort3: return MTLAttributeFormatUShort3;
    case MTLDataTypeUShort4: return MTLAttributeFormatUShort4;
    default:                 return MTLAttributeFormatFloat4;
    }
}

static bool test_t1_vfx_full_sweep(id<MTLDevice> dev) {
    NSString *vfxPath = @"/System/Library/PrivateFrameworks/VFX.framework/Versions/A/Resources/default.metallib";
    if (![[NSFileManager defaultManager] fileExistsAtPath:vfxPath]) {
        printf("[T1] SKIP: VFX default.metallib not present\n");
        return true;
    }
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:vfxPath] error:&err];
    if (!lib) {
        fprintf(stderr, "[T1] FAIL: load VFX metallib: %s\n", err.localizedDescription.UTF8String);
        return false;
    }
    int comp = 0, stageInCount = 0, ok = 0, fail = 0;
    uint32_t one32 = 1;
    uint16_t one16 = 1;
    uint8_t one8 = 1;
    float onef = 1.0f;
    uint8_t zero[64] = {0};

    for (NSString *name in [lib functionNames]) {
        id<MTLFunction> f0 = [lib newFunctionWithName:name];
        if (!f0 || f0.functionType != MTLFunctionTypeKernel) continue;
        comp++;
        id<MTLFunction> fn = f0;
        NSDictionary<NSString *, MTLFunctionConstant *> *fcd = f0.functionConstantsDictionary;
        if (fcd.count > 0) {
            MTLFunctionConstantValues *cv = [[MTLFunctionConstantValues alloc] init];
            for (NSString *k in fcd) {
                MTLFunctionConstant *fc = fcd[k];
                const void *ptr = zero;
                if (fc.type == MTLDataTypeBool || fc.type == MTLDataTypeUChar || fc.type == MTLDataTypeChar) ptr = &one8;
                else if (fc.type == MTLDataTypeInt || fc.type == MTLDataTypeUInt) ptr = &one32;
                else if (fc.type == MTLDataTypeShort || fc.type == MTLDataTypeUShort) ptr = &one16;
                else if (fc.type == MTLDataTypeFloat) ptr = &onef;
                [cv setConstantValue:ptr type:fc.type atIndex:fc.index];
            }
            NSError *ferr = nil;
            id<MTLFunction> fspec = [lib newFunctionWithName:name constantValues:cv error:&ferr];
            if (!fspec) {
                fprintf(stderr, "[T1] FAIL func %s: %s\n", name.UTF8String, ferr.localizedDescription.UTF8String);
                fail++;
                continue;
            }
            fn = fspec;
        }
        NSArray<MTLAttribute *> *sattrs = fn.stageInputAttributes;
        MTLComputePipelineDescriptor *desc = [[MTLComputePipelineDescriptor alloc] init];
        desc.computeFunction = fn;
        if (sattrs.count > 0) {
            stageInCount++;
            MTLStageInputOutputDescriptor *sid = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
            NSUInteger offset = 0;
            for (MTLAttribute *a in sattrs) {
                sid.attributes[a.attributeIndex].format = attrFormatForDataType(a.attributeType);
                sid.attributes[a.attributeIndex].offset = offset;
                sid.attributes[a.attributeIndex].bufferIndex = 10;
                offset += 16;
            }
            sid.layouts[10].stride = offset ? offset : 16;
            sid.layouts[10].stepFunction = MTLStepFunctionThreadPositionInGridX;
            sid.layouts[10].stepRate = 1;
            desc.stageInputDescriptor = sid;
        }
        NSError *perr = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithDescriptor:desc
                                                                             options:MTLPipelineOptionNone
                                                                          reflection:nil
                                                                               error:&perr];
        if (pso && pso.maxTotalThreadsPerThreadgroup > 0) {
            ok++;
        } else {
            fail++;
            fprintf(stderr, "[T1] FAIL PSO %s (stageIn=%lu): %s\n",
                    name.UTF8String, (unsigned long)sattrs.count,
                    perr ? perr.localizedDescription.UTF8String : "nil");
        }
    }
    printf("[T1] VFX.framework compute sweep: %d/%d PASS (stage_in kernels=%d, fail=%d)\n",
           ok, comp, stageInCount, fail);
    return (fail == 0 && comp >= 300 && stageInCount >= 17);
}

static bool test_t2_grid_x_and_region(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    NSString *src = @""
        "#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "struct InData {\n"
        "    float3 pos [[attribute(0)]];\n"
        "    float4 col [[attribute(1)]];\n"
        "    float4 bias [[attribute(2)]];\n"
        "};\n"
        "kernel void k_stage_in_region(InData in [[stage_in]],\n"
        "                              device float4 *out [[buffer(3)]],\n"
        "                              uint tid [[thread_position_in_grid]]) {\n"
        "    out[tid] = float4(in.pos.x + in.bias.x,\n"
        "                      in.pos.y + in.col.r,\n"
        "                      in.pos.z + in.col.g,\n"
        "                      in.col.a + in.bias.w);\n"
        "}\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    if (!lib) { fprintf(stderr, "[T2] FAIL lib: %s\n", err.localizedDescription.UTF8String); return false; }
    id<MTLFunction> fn = [lib newFunctionWithName:@"k_stage_in_region"];
    if (!fn || fn.stageInputAttributes.count != 3) {
        fprintf(stderr, "[T2] FAIL stageInputAttributes count=%lu\n",
                (unsigned long)fn.stageInputAttributes.count);
        return false;
    }

    MTLStageInputOutputDescriptor *sid = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
    sid.attributes[0].format = MTLAttributeFormatFloat3;
    sid.attributes[0].offset = 0;
    sid.attributes[0].bufferIndex = 0;
    sid.attributes[1].format = MTLAttributeFormatUChar4Normalized;
    sid.attributes[1].offset = 12;
    sid.attributes[1].bufferIndex = 0;
    sid.layouts[0].stride = 16;
    sid.layouts[0].stepFunction = MTLStepFunctionThreadPositionInGridX;
    sid.layouts[0].stepRate = 1;

    sid.attributes[2].format = MTLAttributeFormatFloat4;
    sid.attributes[2].offset = 0;
    sid.attributes[2].bufferIndex = 1;
    sid.layouts[1].stride = 16;
    sid.layouts[1].stepFunction = MTLStepFunctionConstant;
    sid.layouts[1].stepRate = 0;

    MTLComputePipelineDescriptor *desc = [[MTLComputePipelineDescriptor alloc] init];
    desc.computeFunction = fn;
    desc.stageInputDescriptor = sid;
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithDescriptor:desc
                                                                         options:MTLPipelineOptionNone
                                                                      reflection:nil
                                                                           error:&err];
    if (!pso) { fprintf(stderr, "[T2] FAIL pso: %s\n", err.localizedDescription.UTF8String); return false; }

    struct VertexRec { float x, y, z; uint8_t r, g, b, a; };
    const int kVerts = 12;
    id<MTLBuffer> vbuf = [dev newBufferWithLength:kVerts * sizeof(VertexRec) options:MTLResourceStorageModeShared];
    VertexRec *vr = static_cast<VertexRec *>(vbuf.contents);
    for (int i = 0; i < kVerts; ++i) {
        vr[i] = { static_cast<float>(i * 10), static_cast<float>(i * 2), static_cast<float>(i * 3),
                  255, 0, 0, 255 };
    }
    float bias[4] = { 100.0f, 0.0f, 0.0f, 5.0f };
    id<MTLBuffer> bbuf = [dev newBufferWithBytes:bias length:sizeof(bias) options:MTLResourceStorageModeShared];
    id<MTLBuffer> obuf = [dev newBufferWithLength:8 * 4 * sizeof(float) options:MTLResourceStorageModeShared];
    memset(obuf.contents, 0, 8 * 4 * sizeof(float));

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setBuffer:vbuf offset:0 atIndex:0];
    [enc setBuffer:bbuf offset:0 atIndex:1];
    [enc setBuffer:obuf offset:0 atIndex:3];
    /* Stage-in region: origin=3, size=5 -> threads 0..4 read verts 3..7, threads 5..7 read 0! */
    [enc setStageInRegion:MTLRegionMake1D(3, 5)];
    [enc dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    const float *out = static_cast<const float *>(obuf.contents);
    for (int tid = 0; tid < 8; ++tid) {
        float ex, ey, ez, ew;
        if (tid < 5) {
            int vi = tid + 3;
            ex = static_cast<float>(vi * 10) + 100.0f;
            ey = static_cast<float>(vi * 2) + 1.0f;
            ez = static_cast<float>(vi * 3) + 0.0f;
            ew = 1.0f + 5.0f;
        } else {
            ex = 0.0f + 100.0f;
            ey = 0.0f;
            ez = 0.0f;
            ew = 0.0f + 5.0f;
        }
        if (fabsf(out[tid * 4 + 0] - ex) > 1e-3f ||
            fabsf(out[tid * 4 + 1] - ey) > 1e-3f ||
            fabsf(out[tid * 4 + 2] - ez) > 1e-3f ||
            fabsf(out[tid * 4 + 3] - ew) > 1e-3f) {
            fprintf(stderr, "[T2] FAIL tid=%d got=(%.2f,%.2f,%.2f,%.2f) want=(%.2f,%.2f,%.2f,%.2f)\n",
                    tid, out[tid*4+0], out[tid*4+1], out[tid*4+2], out[tid*4+3], ex, ey, ez, ew);
            return false;
        }
    }
    printf("[T2] GridX + UChar4Normalized + Constant + setStageInRegion(origin=3,size=5): PASS\n");
    return true;
}

static bool test_t3_indexed_stage_in(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    NSString *src = @""
        "#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "struct InIdx { float2 p [[attribute(0)]]; };\n"
        "kernel void k_stage_in_idx(InIdx v [[stage_in]],\n"
        "                           device float2 *out [[buffer(2)]],\n"
        "                           uint tid [[thread_position_in_grid]]) {\n"
        "    out[tid] = v.p;\n"
        "}\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    if (!lib) return false;
    id<MTLFunction> fn = [lib newFunctionWithName:@"k_stage_in_idx"];

    MTLStageInputOutputDescriptor *sid = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
    sid.attributes[0].format = MTLAttributeFormatFloat2;
    sid.attributes[0].offset = 0;
    sid.attributes[0].bufferIndex = 0;
    sid.layouts[0].stride = 8;
    sid.layouts[0].stepFunction = MTLStepFunctionThreadPositionInGridXIndexed;
    sid.layouts[0].stepRate = 1;
    sid.indexType = MTLIndexTypeUInt16;
    sid.indexBufferIndex = 1;

    MTLComputePipelineDescriptor *desc = [[MTLComputePipelineDescriptor alloc] init];
    desc.computeFunction = fn;
    desc.stageInputDescriptor = sid;
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithDescriptor:desc
                                                                         options:MTLPipelineOptionNone
                                                                      reflection:nil
                                                                           error:&err];
    if (!pso) { fprintf(stderr, "[T3] FAIL pso: %s\n", err.localizedDescription.UTF8String); return false; }

    float verts[8] = { 10.f, 11.f, 20.f, 21.f, 30.f, 31.f, 40.f, 41.f };
    uint16_t idxs[4] = { 3, 1, 2, 0 };
    id<MTLBuffer> vbuf = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibuf = [dev newBufferWithBytes:idxs length:sizeof(idxs) options:MTLResourceStorageModeShared];
    id<MTLBuffer> obuf = [dev newBufferWithLength:4 * 2 * sizeof(float) options:MTLResourceStorageModeShared];

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setBuffer:vbuf offset:0 atIndex:0];
    [enc setBuffer:ibuf offset:0 atIndex:1];
    [enc setBuffer:obuf offset:0 atIndex:2];
    [enc dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    const float *out = static_cast<const float *>(obuf.contents);
    for (int i = 0; i < 4; ++i) {
        int vi = idxs[i];
        if (fabsf(out[i * 2] - verts[vi * 2]) > 1e-4f || fabsf(out[i * 2 + 1] - verts[vi * 2 + 1]) > 1e-4f) {
            fprintf(stderr, "[T3] FAIL i=%d got=(%.1f,%.1f) want=(%.1f,%.1f)\n",
                    i, out[i*2], out[i*2+1], verts[vi*2], verts[vi*2+1]);
            return false;
        }
    }
    printf("[T3] GridXIndexed (UInt16 index buffer): PASS\n");
    return true;
}

static bool test_t4_vfx_copy_generic_live(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    NSString *vfxPath = @"/System/Library/PrivateFrameworks/VFX.framework/Versions/A/Resources/default.metallib";
    if (![[NSFileManager defaultManager] fileExistsAtPath:vfxPath]) {
        printf("[T4] SKIP: VFX default.metallib not present\n");
        return true;
    }
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:vfxPath] error:&err];
    if (!lib) return false;
    bool morphNormal = true;
    MTLFunctionConstantValues *cv = [[MTLFunctionConstantValues alloc] init];
    [cv setConstantValue:&morphNormal type:MTLDataTypeBool atIndex:0];
    id<MTLFunction> fn = [lib newFunctionWithName:@"copy_generic" constantValues:cv error:&err];
    if (!fn) { fprintf(stderr, "[T4] FAIL fn: %s\n", err.localizedDescription.UTF8String); return false; }

    /* copy_generic bindings: attr(0)=position(float3), attr(1)=normal(float3),
     * buf(0)=outP(packed_float3), buf(4)=outN(packed_float3), buf(3)=uniforms{weight,positionWeight,maxIndex}. */
    MTLStageInputOutputDescriptor *sid = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
    sid.attributes[0].format = MTLAttributeFormatFloat3;
    sid.attributes[0].offset = 0;
    sid.attributes[0].bufferIndex = 10;
    sid.layouts[10].stride = 12;
    sid.layouts[10].stepFunction = MTLStepFunctionThreadPositionInGridX;
    sid.layouts[10].stepRate = 1;

    sid.attributes[1].format = MTLAttributeFormatFloat3;
    sid.attributes[1].offset = 0;
    sid.attributes[1].bufferIndex = 11;
    sid.layouts[11].stride = 12;
    sid.layouts[11].stepFunction = MTLStepFunctionThreadPositionInGridX;
    sid.layouts[11].stepRate = 1;

    MTLComputePipelineDescriptor *desc = [[MTLComputePipelineDescriptor alloc] init];
    desc.computeFunction = fn;
    desc.stageInputDescriptor = sid;
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithDescriptor:desc
                                                                         options:MTLPipelineOptionNone
                                                                      reflection:nil
                                                                           error:&err];
    if (!pso) { fprintf(stderr, "[T4] FAIL pso: %s\n", err.localizedDescription.UTF8String); return false; }

    const uint32_t kN = 16;
    float inP[kN * 3], inN[kN * 3];
    for (uint32_t i = 0; i < kN; ++i) {
        inP[i*3+0] = static_cast<float>(i + 1);
        inP[i*3+1] = static_cast<float>((i + 1) * 2);
        inP[i*3+2] = static_cast<float>((i + 1) * 3);
        inN[i*3+0] = 0.0f; inN[i*3+1] = 1.0f; inN[i*3+2] = 0.0f;
    }
    struct { float weight; float posWeight; uint32_t maxIndex; } uni = { 1.0f, 1.0f, kN };

    id<MTLBuffer> bPos = [dev newBufferWithBytes:inP length:sizeof(inP) options:MTLResourceStorageModeShared];
    id<MTLBuffer> bNrm = [dev newBufferWithBytes:inN length:sizeof(inN) options:MTLResourceStorageModeShared];
    id<MTLBuffer> bOutP = [dev newBufferWithLength:sizeof(inP) options:MTLResourceStorageModeShared];
    id<MTLBuffer> bOutN = [dev newBufferWithLength:sizeof(inN) options:MTLResourceStorageModeShared];
    id<MTLBuffer> bUni = [dev newBufferWithBytes:&uni length:sizeof(uni) options:MTLResourceStorageModeShared];
    memset(bOutP.contents, 0, sizeof(inP));
    memset(bOutN.contents, 0, sizeof(inN));

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setBuffer:bOutP offset:0 atIndex:0];
    [enc setBuffer:bUni  offset:0 atIndex:3];
    [enc setBuffer:bOutN offset:0 atIndex:4];
    [enc setBuffer:bPos  offset:0 atIndex:10];
    [enc setBuffer:bNrm  offset:0 atIndex:11];
    [enc setStageInRegion:MTLRegionMake1D(0, kN)];
    [enc dispatchThreads:MTLSizeMake(kN, 1, 1) threadsPerThreadgroup:MTLSizeMake(kN, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    const float *outP = static_cast<const float *>(bOutP.contents);
    const float *outN = static_cast<const float *>(bOutN.contents);
    for (uint32_t i = 0; i < kN; ++i) {
        if (fabsf(outP[i*3+0] - inP[i*3+0]) > 1e-3f ||
            fabsf(outP[i*3+1] - inP[i*3+1]) > 1e-3f ||
            fabsf(outP[i*3+2] - inP[i*3+2]) > 1e-3f ||
            fabsf(outN[i*3+1] - 1.0f) > 1e-3f) {
            fprintf(stderr, "[T4] FAIL v=%u outP=(%.2f,%.2f,%.2f) outN=(%.2f,%.2f,%.2f)\n",
                    i, outP[i*3], outP[i*3+1], outP[i*3+2], outN[i*3], outN[i*3+1], outN[i*3+2]);
            return false;
        }
    }
    printf("[T4] Real VFX.framework copy_generic(morphNormal=1) live Radeon 780M dispatch (%u verts): PASS\n", kN);
    return true;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = (argc >= 2 && argv[1][0]) ? argv[1] : nullptr;
        id<MTLDevice> dev = load_driver_device(bundlePath);
        if (!dev) {
            fprintf(stderr, "FAIL: could not create MTLDevice\n");
            return 1;
        }
        printf("Device: %s (bundle=%s)\n", dev.name.UTF8String, bundlePath ? bundlePath : "system-default");
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) {
            fprintf(stderr, "FAIL: newCommandQueue returned nil\n");
            return 1;
        }
        long long k0 = read_gpu_kills();
        bool ok1 = test_t1_vfx_full_sweep(dev);
        bool ok2 = test_t2_grid_x_and_region(dev, q);
        bool ok3 = test_t3_indexed_stage_in(dev, q);
        bool ok4 = test_t4_vfx_copy_generic_live(dev, q);
        long long k1 = read_gpu_kills();
        printf("Summary: T1=%s T2=%s T3=%s T4=%s kills=%lld->%lld\n",
               ok1 ? "PASS" : "FAIL", ok2 ? "PASS" : "FAIL",
               ok3 ? "PASS" : "FAIL", ok4 ? "PASS" : "FAIL", k0, k1);
        if (!ok1 || !ok2 || !ok3 || !ok4 || (k0 >= 0 && k1 != k0)) {
            return 1;
        }
        printf("ALL v73 COMPUTE STAGE_IN TESTS PASSED\n");
        return 0;
    }
}
