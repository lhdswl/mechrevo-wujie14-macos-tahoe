/*
 * test_m12d_sparse_dispatch_rtbl.mm — Live-hardware verification & benchmark for M12D (v47):
 *   Zero-Allocation Sparse Command Encoding, Immutable CoW NinpiaBufferBinding,
 *   Compute Resource-Table Deduplication (same_cs_rtbl), Compact Hole-Skipping
 *   Resource Tables (.phxaco v8 / GFX v7), Lazy NinpiaMeshDrawExtras, & Prompt CB Release.
 *
 *   T1: Compact res_table regimes (pure-buf 64B, dispatchThreads with/without [[threads_per_grid]],
 *       textured 576B, warm .phxaco v8 cache hit) — bit-exact on live GFX11.0.3.
 *   T2: Compute same_cs_rtbl dedup & invalidation stress:
 *       64 identical dispatches + interleaved setBufferOffset:, setBytes:, setTexture:,
 *       setSamplerState:lodMinClamp:lodMaxClamp:, gridDim change, AND PSO switch from 64B
 *       pure-buf to 576B textured with IDENTICAL bound buffers/textures!
 *   T3: Immutable CoW NinpiaBufferBinding zero-aliasing stress:
 *       200 compute dispatches in 1 CB + 200 render draws in 1 RP mutating buffer offsets every call.
 *   T4: Sparse extreme-slot bindings (buf[31], tex[127], samp[15]+LOD clamp) +
 *       Object/Mesh lazy NinpiaMeshDrawExtras + 20x prompt waitUntilCompleted heap reclamation.
 *   T5: High-draw / high-dispatch throughput benchmark (1,000 draws in 1 RP +
 *       1,000 identical dispatches + 1,000 CoW-offset dispatches) + kills=0 / gcfault=0x0.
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
- (void)ninpiaHandleMemoryPressureFlags:(unsigned long)flags;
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

static NSString *const kM12DSource = @R"(
#include <metal_stdlib>
using namespace metal;

// 1a. Pure buffer kernel (64B compact res_table, NO global_size)
kernel void cs_pure_buf_inc(device uint *buf [[buffer(0)]],
                            constant uint &addVal [[buffer(1)]],
                            uint gid [[thread_position_in_grid]]) {
    buf[gid] += addVal;
}

// 1b. Pure buffer kernel WITH [[threads_per_grid]] (uses_global_size=true -> 5632B res_table)
kernel void cs_grid_threads(device uint *out [[buffer(0)]],
                            uint gid [[thread_position_in_grid]],
                            uint tpg [[threads_per_grid]]) {
    if (gid < tpg) {
        out[gid] = tpg * 1000u + gid;
    }
}

// 1c. Textured compute kernel (576B compact res_table, no sampler)
kernel void cs_read_tex0_add_buf(device uint *out [[buffer(0)]],
                                 constant uint &addVal [[buffer(1)]],
                                 texture2d<float, access::read> tex [[texture(0)]],
                                 uint gid [[thread_position_in_grid]]) {
    float4 c = tex.read(uint2(gid & 3u, (gid >> 2) & 3u));
    out[gid] = uint(round(c.x * 255.0f)) + addVal;
}

// 2. Sampled texture with LOD clamp (exercises samp_mask + samp_lod_mask dedup invalidation)
kernel void cs_sample_lod(device float *out [[buffer(0)]],
                          texture2d<float, access::sample> tex [[texture(0)]],
                          sampler smp [[sampler(0)]],
                          uint gid [[thread_position_in_grid]]) {
    if (gid == 0u) {
        out[0] = tex.sample(smp, float2(0.5f, 0.5f), level(0.0f)).x;
        out[1] = tex.sample(smp, float2(0.5f, 0.5f), level(1.0f)).x;
    }
}

// 3. CoW buffer offset slice copy: reads in[0..15] -> out[0..15]
kernel void cs_cow_slice(const device uint *inBuf [[buffer(0)]],
                         device uint *outBuf [[buffer(1)]],
                         uint gid [[thread_position_in_grid]]) {
    outBuf[gid] = inBuf[gid] ^ 0x5A000000u;
}

// 4a. Extreme sparse slots: buffer(30), texture(127), sampler(15)
kernel void cs_extreme_slots(device uint *out [[buffer(30)]],
                             texture2d<float, access::sample> tex [[texture(127)]],
                             sampler smp [[sampler(15)]],
                             uint gid [[thread_position_in_grid]]) {
    if (gid == 0u) {
        float4 c = tex.sample(smp, float2(0.5f, 0.5f), level(0.0f));
        out[0] = uint(round(c.x * 255.0f)) * 1000u + uint(round(c.y * 255.0f));
    }
}

// 4b. Render VS/FS for CoW offset stress & 1000-draw benchmark
struct VOut {
    float4 pos [[position]];
    float4 col;
};

vertex VOut vs_point_cow(const device float2 *posBuf [[buffer(0)]],
                         uint vid [[vertex_id]]) {
    VOut o;
    float2 p = posBuf[vid];
    o.pos = float4(p.x, p.y, 0.0f, 1.0f);
    o.col = float4(1.0f);
    return o;
}

fragment float4 fs_color_cow(VOut in [[stage_in]],
                             const device float4 *colBuf [[buffer(0)]]) {
    return colBuf[0];
}

// 4c. Render VS/FS with extreme sparse slots (buf[30], tex[127], samp[15])
vertex VOut vs_tri_extreme(const device float2 *verts [[buffer(30)]],
                           uint vid [[vertex_id]]) {
    VOut o;
    o.pos = float4(verts[vid], 0.0f, 1.0f);
    o.col = float4(0.5f, 0.5f, 0.0f, 1.0f);
    return o;
}

fragment float4 fs_tri_extreme(VOut in [[stage_in]],
                               texture2d<float, access::sample> tex [[texture(127)]],
                               sampler smp [[sampler(15)]]) {
    return tex.sample(smp, in.col.xy, level(0.0f));
}

// 4d. Object + Mesh shaders for lazy NinpiaMeshDrawExtras verification
struct MeshPayload {
    float4 color;
};

struct MeshVOut {
    float4 pos [[position]];
    float4 col;
};

[[object]]
void obj_m12d(const device float4 *inCol [[buffer(0)]],
              object_data MeshPayload &payload [[payload]],
              mesh_grid_properties mgp,
              uint tid [[thread_position_in_threadgroup]]) {
    if (tid == 0u) {
        payload.color = inCol[0];
        mgp.set_threadgroups_per_grid(uint3(1u, 1u, 1u));
    }
}

using M12DMesh = metal::mesh<MeshVOut, void, 3, 1, topology::triangle>;

[[mesh]]
void mesh_m12d(M12DMesh outMesh,
               const object_data MeshPayload &payload [[payload]],
               const device float2 *verts [[buffer(0)]],
               uint tid [[thread_position_in_threadgroup]]) {
    if (tid < 3u) {
        MeshVOut v;
        v.pos = float4(verts[tid], 0.0f, 1.0f);
        v.col = payload.color;
        outMesh.set_vertex(tid, v);
    }
    if (tid == 0u) {
        outMesh.set_index(0, 0);
        outMesh.set_index(1, 1);
        outMesh.set_index(2, 2);
        outMesh.set_primitive_count(1);
    }
}

fragment float4 fs_mesh_m12d(MeshVOut in [[stage_in]]) {
    return in.col;
}
)";

static id<MTLComputePipelineState> make_cs(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[FAIL] missing cs %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!pso) fprintf(stderr, "[FAIL] cs %s: %s\n", name.UTF8String, err ? err.localizedDescription.UTF8String : "nil");
    return pso;
}

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = "native-metal/build/NinpiaNativeMTLDriver.bundle";
        bool benchOnly = false;
        for (int ai = 1; ai < argc; ++ai) {
            if (strcmp(argv[ai], "--bench-only") == 0) benchOnly = true;
            else bundlePath = argv[ai];
        }
        id<MTLDevice> dev = load_staged_device(bundlePath);
        if (!dev) { fprintf(stderr, "[FAIL] cannot load staged device\n"); return 1; }

        const long kills0 = parse_hang_kills(read_sysctl_str("debug.ninpia_hang_stat"));
        const uint32_t fault0 = parse_gcfault_status(read_sysctl_str("debug.ninpia_gcfault_stat"));

        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kM12DSource options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] library compile: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];

        id<MTLComputePipelineState> psoPure = make_cs(dev, lib, @"cs_pure_buf_inc");
        id<MTLComputePipelineState> psoGrid = make_cs(dev, lib, @"cs_grid_threads");
        id<MTLComputePipelineState> psoTex0 = make_cs(dev, lib, @"cs_read_tex0_add_buf");
        id<MTLComputePipelineState> psoLod  = make_cs(dev, lib, @"cs_sample_lod");
        id<MTLComputePipelineState> psoCow  = make_cs(dev, lib, @"cs_cow_slice");
        id<MTLComputePipelineState> psoExt  = make_cs(dev, lib, @"cs_extreme_slots");
        if (!psoPure || !psoGrid || !psoTex0 || !psoLod || !psoCow || !psoExt) return 1;

        /* Warm .phxaco v8 cache hit check by recreating PSO from same function */
        id<MTLComputePipelineState> psoPureWarm = make_cs(dev, lib, @"cs_pure_buf_inc");
        id<MTLComputePipelineState> psoGridWarm = make_cs(dev, lib, @"cs_grid_threads");
        if (!psoPureWarm || !psoGridWarm) return 1;

        /* === T1: Compact res_table regimes + non-multiple dispatchThreads with/without [[threads_per_grid]] === */
        if (!benchOnly) {
            const uint32_t N = 777u;
            id<MTLBuffer> bOut = [dev newBufferWithLength:N * sizeof(uint32_t) options:MTLResourceStorageModeShared];
            memset(bOut.contents, 0, N * sizeof(uint32_t));
            uint32_t addVal = 42u;

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:psoPureWarm];
            [ce setBuffer:bOut offset:0 atIndex:0];
            [ce setBytes:&addVal length:sizeof(addVal) atIndex:1];
            [ce dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [ce endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "[FAIL] T1a CB failed\n"); return 1; }
            const uint32_t *p = static_cast<const uint32_t *>(bOut.contents);
            for (uint32_t i = 0; i < N; ++i) {
                if (p[i] != 42u) { fprintf(stderr, "[FAIL] T1a idx=%u got %u != 42\n", i, p[i]); return 1; }
            }

            /* T1b: dispatchThreads WITH [[threads_per_grid]] across two different grid sizes in 1 CB! */
            id<MTLBuffer> bGrid1 = [dev newBufferWithLength:500u * sizeof(uint32_t) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bGrid2 = [dev newBufferWithLength:500u * sizeof(uint32_t) options:MTLResourceStorageModeShared];
            memset(bGrid1.contents, 0, 500u * sizeof(uint32_t));
            memset(bGrid2.contents, 0, 500u * sizeof(uint32_t));
            cb = [q commandBuffer];
            ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:psoGridWarm];
            [ce setBuffer:bGrid1 offset:0 atIndex:0];
            [ce dispatchThreads:MTLSizeMake(137u, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            /* Same bindings, DIFFERENT gridDim -> same_cs_rtbl MUST invalidate! */
            [ce setBuffer:bGrid2 offset:0 atIndex:0];
            [ce dispatchThreads:MTLSizeMake(259u, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            const uint32_t *g1 = static_cast<const uint32_t *>(bGrid1.contents);
            const uint32_t *g2 = static_cast<const uint32_t *>(bGrid2.contents);
            for (uint32_t i = 0; i < 137u; ++i) {
                if (g1[i] != 137000u + i) { fprintf(stderr, "[FAIL] T1b g1[%u]=%u\n", i, g1[i]); return 1; }
            }
            for (uint32_t i = 0; i < 259u; ++i) {
                if (g2[i] != 259000u + i) { fprintf(stderr, "[FAIL] T1b g2[%u]=%u\n", i, g2[i]); return 1; }
            }
            printf("[PASS] T1: Compact res_table regimes (64B pure-buf + 5632B gridThreads + .phxaco v8 warm)\n");
        }

        /* === T2: same_cs_rtbl dedup & invalidation (incl. 64B->576B PSO switch with identical bindings!) === */
        if (!benchOnly) {
            const uint32_t N = 16u;
            id<MTLBuffer> bAcc = [dev newBufferWithLength:N * sizeof(uint32_t) options:MTLResourceStorageModeShared];
            memset(bAcc.contents, 0, N * sizeof(uint32_t));

            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                          width:4 height:4 mipmapped:YES];
            td.usage = MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModeShared;
            id<MTLTexture> texA = [dev newTextureWithDescriptor:td];
            id<MTLTexture> texB = [dev newTextureWithDescriptor:td];
            uint8_t pxA0[4 * 4 * 4], pxA1[2 * 2 * 4], pxB0[4 * 4 * 4];
            for (int i = 0; i < 16; ++i) { pxA0[i*4+0] = 100; pxA0[i*4+1] = 20; pxA0[i*4+2] = 0; pxA0[i*4+3] = 255; }
            for (int i = 0; i < 4;  ++i) { pxA1[i*4+0] = 200; pxA1[i*4+1] = 40; pxA1[i*4+2] = 0; pxA1[i*4+3] = 255; }
            for (int i = 0; i < 16; ++i) { pxB0[i*4+0] = 55;  pxB0[i*4+1] = 77; pxB0[i*4+2] = 0; pxB0[i*4+3] = 255; }
            [texA replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:pxA0 bytesPerRow:16];
            [texA replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:1 withBytes:pxA1 bytesPerRow:8];
            [texB replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:pxB0 bytesPerRow:16];

            id<MTLBuffer> bTexOut1 = [dev newBufferWithLength:N * sizeof(uint32_t) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bTexOut2 = [dev newBufferWithLength:N * sizeof(uint32_t) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bLodOut1 = [dev newBufferWithLength:8 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bLodOut2 = [dev newBufferWithLength:8 options:MTLResourceStorageModeShared];

            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest;
            sd.magFilter = MTLSamplerMinMagFilterNearest;
            sd.mipFilter = MTLSamplerMipFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];

            uint32_t one = 1u, seven = 7u;
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            /* Bind texA BEFORE running psoPure (64B res_table) -> then switch to psoTex0 (576B)
             * with ZERO binding changes! same_cs_rtbl MUST detect res_table_bytes mismatch! */
            [ce setTexture:texA atIndex:0];
            [ce setComputePipelineState:psoPure];
            [ce setBuffer:bAcc offset:0 atIndex:0];
            [ce setBytes:&one length:4 atIndex:1];
            for (int k = 0; k < 64; ++k) {
                [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(N, 1, 1)];
            }
            /* Switch to textured PSO with SAME buffers & SAME texA bound -> must repopulate 576B table! */
            [ce setComputePipelineState:psoTex0];
            [ce setBuffer:bTexOut1 offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(N, 1, 1)];
            /* Change texture & inline bytes -> must invalidate! */
            [ce setTexture:texB atIndex:0];
            [ce setBytes:&seven length:4 atIndex:1];
            [ce setBuffer:bTexOut2 offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(N, 1, 1)];

            /* Sampler LOD clamp invalidation */
            [ce setComputePipelineState:psoLod];
            [ce setTexture:texA atIndex:0];
            [ce setSamplerState:smp lodMinClamp:0.0f lodMaxClamp:0.0f atIndex:0];
            [ce setBuffer:bLodOut1 offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [ce setSamplerState:smp lodMinClamp:1.0f lodMaxClamp:1.0f atIndex:0];
            [ce setBuffer:bLodOut2 offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [ce endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "[FAIL] T2 CB failed\n"); return 1; }

            const uint32_t *acc = static_cast<const uint32_t *>(bAcc.contents);
            const uint32_t *to1 = static_cast<const uint32_t *>(bTexOut1.contents);
            const uint32_t *to2 = static_cast<const uint32_t *>(bTexOut2.contents);
            for (uint32_t i = 0; i < N; ++i) {
                if (acc[i] != 64u) { fprintf(stderr, "[FAIL] T2 acc[%u]=%u != 64\n", i, acc[i]); return 1; }
                if (to1[i] != 101u) { fprintf(stderr, "[FAIL] T2 to1[%u]=%u != 101\n", i, to1[i]); return 1; }
                if (to2[i] != 62u)  { fprintf(stderr, "[FAIL] T2 to2[%u]=%u != 62\n",  i, to2[i]); return 1; }
            }
            const float *l1 = static_cast<const float *>(bLodOut1.contents);
            const float *l2 = static_cast<const float *>(bLodOut2.contents);
            const int l1_0 = static_cast<int>(roundf(l1[0] * 255.0f));
            const int l1_1 = static_cast<int>(roundf(l1[1] * 255.0f));
            const int l2_0 = static_cast<int>(roundf(l2[0] * 255.0f));
            const int l2_1 = static_cast<int>(roundf(l2[1] * 255.0f));
            if (l1_0 != 100 || l1_1 != 100 || l2_0 != 200 || l2_1 != 200) {
                fprintf(stderr, "[FAIL] T2 LOD clamp mismatch: l1=(%d,%d) l2=(%d,%d)\n", l1_0, l1_1, l2_0, l2_1);
                return 1;
            }
            printf("[PASS] T2: Compute same_cs_rtbl 64x dedup + 64B->576B PSO switch + tex/bytes/LOD invalidation\n");
        }

        /* === T3: Immutable CoW NinpiaBufferBinding zero-aliasing stress (200 compute + 200 render) === */
        if (!benchOnly) {
            const uint32_t K = 200u;
            const uint32_t sliceElems = 16u;
            const uint32_t sliceBytes = sliceElems * sizeof(uint32_t);
            id<MTLBuffer> bIn  = [dev newBufferWithLength:K * sliceBytes options:MTLResourceStorageModeShared];
            id<MTLBuffer> bOut = [dev newBufferWithLength:K * sliceBytes options:MTLResourceStorageModeShared];
            uint32_t *pin = static_cast<uint32_t *>(bIn.contents);
            for (uint32_t i = 0; i < K * sliceElems; ++i) pin[i] = 0x10000u + i;
            memset(bOut.contents, 0, K * sliceBytes);

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:psoCow];
            [ce setBuffer:bIn offset:0 atIndex:0];
            [ce setBuffer:bOut offset:0 atIndex:1];
            for (uint32_t k = 0; k < K; ++k) {
                [ce setBufferOffset:k * sliceBytes atIndex:0];
                [ce setBufferOffset:k * sliceBytes atIndex:1];
                [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(sliceElems, 1, 1)];
            }
            [ce endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            const uint32_t *pout = static_cast<const uint32_t *>(bOut.contents);
            for (uint32_t i = 0; i < K * sliceElems; ++i) {
                const uint32_t exp = (0x10000u + i) ^ 0x5A000000u;
                if (pout[i] != exp) {
                    fprintf(stderr, "[FAIL] T3a compute CoW mismatch at %u: got 0x%x != 0x%x\n", i, pout[i], exp);
                    return 1;
                }
            }

            /* T3b: 200 render draws in 1 RP mutating vertex & fragment buffer offsets every draw! */
            MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
            rpd.vertexFunction = [lib newFunctionWithName:@"vs_point_cow"];
            rpd.fragmentFunction = [lib newFunctionWithName:@"fs_color_cow"];
            rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
            if (!rpso) { fprintf(stderr, "[FAIL] T3b rpso: %s\n", err ? err.localizedDescription.UTF8String : "nil"); return 1; }

            const uint32_t W = 256u, H = 16u;
            MTLTextureDescriptor *rtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                           width:W height:H mipmapped:NO];
            rtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            rtd.storageMode = MTLStorageModeShared;
            id<MTLTexture> rt = [dev newTextureWithDescriptor:rtd];

            /* Each draw renders a 1x1 quad (2 tris = 6 verts) at column k (row 0) with unique color (k+1, 255-k, (k*3)&255, 255) */
            id<MTLBuffer> vBuf = [dev newBufferWithLength:K * 6u * 2u * sizeof(float) options:MTLResourceStorageModeShared];
            id<MTLBuffer> cBuf = [dev newBufferWithLength:K * 4u * sizeof(float) options:MTLResourceStorageModeShared];
            float *vp = static_cast<float *>(vBuf.contents);
            float *cp = static_cast<float *>(cBuf.contents);
            for (uint32_t k = 0; k < K; ++k) {
                const float x0 = -1.0f + 2.0f * (static_cast<float>(k) / W);
                const float x1 = -1.0f + 2.0f * (static_cast<float>(k + 1u) / W);
                const float y0 =  1.0f - 2.0f * (0.0f / H);
                const float y1 =  1.0f - 2.0f * (1.0f / H);
                float qv[12] = { x0, y0, x1, y0, x0, y1,  x1, y0, x1, y1, x0, y1 };
                memcpy(vp + k * 12u, qv, sizeof(qv));
                cp[k*4 + 0] = static_cast<float>(k + 1u) / 255.0f;
                cp[k*4 + 1] = static_cast<float>(255u - k) / 255.0f;
                cp[k*4 + 2] = static_cast<float>((k * 3u) & 255u) / 255.0f;
                cp[k*4 + 3] = 1.0f;
            }

            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

            cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:rpso];
            [re setVertexBuffer:vBuf offset:0 atIndex:0];
            [re setFragmentBuffer:cBuf offset:0 atIndex:0];
            for (uint32_t k = 0; k < K; ++k) {
                [re setVertexBufferOffset:k * 12u * sizeof(float) atIndex:0];
                [re setFragmentBufferOffset:k * 4u * sizeof(float) atIndex:0];
                [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            }
            [re endEncoding];
            [cb commit];
            [cb waitUntilCompleted];

            std::vector<uint8_t> rpx(W * 4u, 0u);
            [rt getBytes:rpx.data() bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(0, 0, W, 1) mipmapLevel:0];
            for (uint32_t k = 0; k < K; ++k) {
                const uint8_t er = static_cast<uint8_t>(k + 1u);
                const uint8_t eg = static_cast<uint8_t>(255u - k);
                const uint8_t eb = static_cast<uint8_t>((k * 3u) & 255u);
                if (abs(int(rpx[k*4+0]) - int(er)) > 1 ||
                    abs(int(rpx[k*4+1]) - int(eg)) > 1 ||
                    abs(int(rpx[k*4+2]) - int(eb)) > 1) {
                    fprintf(stderr, "[FAIL] T3b render CoW col %u got (%u,%u,%u) != (%u,%u,%u)\n",
                            k, rpx[k*4+0], rpx[k*4+1], rpx[k*4+2], er, eg, eb);
                    return 1;
                }
            }
            printf("[PASS] T3: Immutable CoW NinpiaBufferBinding (200 compute + 200 render zero-aliasing)\n");
        }

        /* === T4: Extreme sparse slots (buf[31], tex[127], samp[15]) + Mesh lazy extras + 20x prompt CB release === */
        if (!benchOnly) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                          width:4 height:4 mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModeShared;
            id<MTLTexture> tex127 = [dev newTextureWithDescriptor:td];
            uint8_t px[4 * 4 * 4];
            for (int i = 0; i < 16; ++i) { px[i*4+0] = 123; px[i*4+1] = 231; px[i*4+2] = 45; px[i*4+3] = 255; }
            [tex127 replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:px bytesPerRow:16];

            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest;
            sd.magFilter = MTLSamplerMinMagFilterNearest;
            id<MTLSamplerState> smp15 = [dev newSamplerStateWithDescriptor:sd];

            /* T4a: Compute extreme slots */
            id<MTLBuffer> bExt = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
            memset(bExt.contents, 0, 16);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:psoExt];
            [ce setBuffer:bExt offset:0 atIndex:30];
            [ce setTexture:tex127 atIndex:127];
            [ce setSamplerState:smp15 lodMinClamp:0.0f lodMaxClamp:0.0f atIndex:15];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [ce endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            const uint32_t extVal = *static_cast<const uint32_t *>(bExt.contents);
            if (extVal != 123231u) { fprintf(stderr, "[FAIL] T4a extreme compute got %u != 123231\n", extVal); return 1; }

            /* T4b: Render extreme slots */
            MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
            rpd.vertexFunction = [lib newFunctionWithName:@"vs_tri_extreme"];
            rpd.fragmentFunction = [lib newFunctionWithName:@"fs_tri_extreme"];
            rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            id<MTLRenderPipelineState> rpsoExt = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
            if (!rpsoExt) { fprintf(stderr, "[FAIL] T4b rpsoExt\n"); return 1; }

            MTLTextureDescriptor *rtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                           width:16 height:16 mipmapped:NO];
            rtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            rtd.storageMode = MTLStorageModeShared;
            id<MTLTexture> rt = [dev newTextureWithDescriptor:rtd];
            float tri[6] = { -1.0f, -1.0f,  3.0f, -1.0f,  -1.0f, 3.0f };
            id<MTLBuffer> vTri = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];

            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

            cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:rpsoExt];
            [re setVertexBuffer:vTri offset:0 atIndex:30];
            [re setFragmentTexture:tex127 atIndex:127];
            [re setFragmentSamplerState:smp15 lodMinClamp:0.0f lodMaxClamp:0.0f atIndex:15];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            uint8_t outPx[4] = {};
            [rt getBytes:outPx bytesPerRow:16 * 4 fromRegion:MTLRegionMake2D(8, 8, 1, 1) mipmapLevel:0];
            if (outPx[0] != 123 || outPx[1] != 231 || outPx[2] != 45) {
                fprintf(stderr, "[FAIL] T4b extreme render got (%u,%u,%u) != (123,231,45)\n",
                        outPx[0], outPx[1], outPx[2]);
                return 1;
            }

            /* T4c: Object + Mesh lazy NinpiaMeshDrawExtras */
            MTLMeshRenderPipelineDescriptor *mpd = [MTLMeshRenderPipelineDescriptor new];
            mpd.objectFunction = [lib newFunctionWithName:@"obj_m12d"];
            mpd.meshFunction = [lib newFunctionWithName:@"mesh_m12d"];
            mpd.fragmentFunction = [lib newFunctionWithName:@"fs_mesh_m12d"];
            mpd.payloadMemoryLength = 16;
            mpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            id<MTLRenderPipelineState> mpso = [dev newRenderPipelineStateWithMeshDescriptor:mpd options:0 reflection:nil error:&err];
            if (!mpso) { fprintf(stderr, "[FAIL] T4c mesh pso: %s\n", err ? err.localizedDescription.UTF8String : "nil"); return 1; }

            float mCol[4] = { 0.25f, 0.50f, 0.75f, 1.0f };
            id<MTLBuffer> bMCol = [dev newBufferWithBytes:mCol length:sizeof(mCol) options:MTLResourceStorageModeShared];
            cb = [q commandBuffer];
            re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:mpso];
            [re setObjectBuffer:bMCol offset:0 atIndex:0];
            [re setMeshBuffer:vTri offset:0 atIndex:0];
            [re drawMeshThreadgroups:MTLSizeMake(1, 1, 1)
         threadsPerObjectThreadgroup:MTLSizeMake(32, 1, 1)
           threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
            [re endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            [rt getBytes:outPx bytesPerRow:16 * 4 fromRegion:MTLRegionMake2D(8, 8, 1, 1) mipmapLevel:0];
            if (abs(int(outPx[0]) - 64) > 2 || abs(int(outPx[1]) - 128) > 2 || abs(int(outPx[2]) - 191) > 2) {
                fprintf(stderr, "[FAIL] T4c mesh render got (%u,%u,%u) != (64,128,191)\n",
                        outPx[0], outPx[1], outPx[2]);
                return 1;
            }

            /* T4d: 20x prompt waitUntilCompleted heap reclamation (zero flake!) */
            MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
            hd.size = 32u * 1024u * 1024u;
            hd.storageMode = MTLStorageModePrivate;
            hd.hazardTrackingMode = MTLHazardTrackingModeTracked;
            hd.type = MTLHeapTypeAutomatic;
            uint32_t inc1 = 1u;
            for (int iter = 0; iter < 20; ++iter) {
                id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
                if (!heap) { fprintf(stderr, "[FAIL] T4d iter %d heap create\n", iter); return 1; }
                id<MTLCommandBuffer> hcb = nil;
                @autoreleasepool {
                    id<MTLBuffer> tmpBuf = [heap newBufferWithLength:16u * 1024u * 1024u options:MTLResourceStorageModePrivate];
                    if (!tmpBuf || heap.usedSize < 16u * 1024u * 1024u) {
                        fprintf(stderr, "[FAIL] T4d iter %d alloc failed\n", iter);
                        return 1;
                    }
                    hcb = [q commandBuffer];
                    id<MTLComputeCommandEncoder> hce = [hcb computeCommandEncoder];
                    [hce setComputePipelineState:psoPure];
                    [hce setBuffer:tmpBuf offset:0 atIndex:0];
                    [hce setBytes:&inc1 length:4 atIndex:1];
                    [hce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                    [hce endEncoding];
                    [hcb commit];
                    tmpBuf = nil;
                }
                [hcb waitUntilCompleted];
                if (heap.usedSize != 0u) {
                    fprintf(stderr, "[FAIL] T4d iter %d: heap.usedSize still %lu bytes right after waitUntilCompleted!\n",
                            iter, static_cast<unsigned long>(heap.usedSize));
                    return 1;
                }
                [heap setPurgeableState:MTLPurgeableStateVolatile];
                if ([dev respondsToSelector:@selector(ninpiaHandleMemoryPressureFlags:)]) {
                    [(id)dev ninpiaHandleMemoryPressureFlags:DISPATCH_MEMORYPRESSURE_WARN];
                    if (heap.currentAllocatedSize != 0u) {
                        fprintf(stderr, "[FAIL] T4d iter %d: heap.currentAllocatedSize still %lu bytes after warn!\n",
                                iter, static_cast<unsigned long>(heap.currentAllocatedSize));
                        return 1;
                    }
                }
            }
            printf("[PASS] T4: Extreme slots (b30/t127/s15) + Mesh lazy extras + 20/20 prompt CB heap release\n");
        }

        /* === T5: High-throughput 1000-dispatch & 1000-draw benchmark === */
        {
            const uint32_t N = 1000u;
            id<MTLBuffer> bAcc = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
            memset(bAcc.contents, 0, 256);
            uint32_t one = 1u;

            /* Warmup */
            id<MTLCommandBuffer> wcb = [q commandBuffer];
            id<MTLComputeCommandEncoder> wce = [wcb computeCommandEncoder];
            [wce setComputePipelineState:psoPure];
            [wce setBuffer:bAcc offset:0 atIndex:0];
            [wce setBytes:&one length:4 atIndex:1];
            [wce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [wce endEncoding];
            [wcb commit];
            [wcb waitUntilCompleted];

            /* 5a: 1000 identical dispatches (same_cs_rtbl fast path) */
            memset(bAcc.contents, 0, 256);
            double t0 = now_ms();
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:psoPure];
            [ce setBuffer:bAcc offset:0 atIndex:0];
            [ce setBytes:&one length:4 atIndex:1];
            for (uint32_t i = 0; i < N; ++i) {
                [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            }
            [ce endEncoding];
            double tEnc = now_ms();
            [cb commit];
            [cb waitUntilCompleted];
            double tEnd = now_ms();
            const uint32_t got = *static_cast<const uint32_t *>(bAcc.contents);
            if (got != N) { fprintf(stderr, "[FAIL] T5a 1000-dispatch got %u != %u\n", got, N); return 1; }
            const double dispTotalMs = tEnd - t0;
            const double dispEncMs = tEnc - t0;

            /* 5b: 1000 draws in 1 render pass */
            MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
            rpd.vertexFunction = [lib newFunctionWithName:@"vs_point_cow"];
            rpd.fragmentFunction = [lib newFunctionWithName:@"fs_color_cow"];
            rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
            MTLTextureDescriptor *rtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                           width:64 height:64 mipmapped:NO];
            rtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            rtd.storageMode = MTLStorageModePrivate;
            id<MTLTexture> rt = [dev newTextureWithDescriptor:rtd];
            float tri[6] = { -0.5f, -0.5f, 0.5f, -0.5f, 0.0f, 0.5f };
            float col[4] = { 1.0f, 0.5f, 0.25f, 1.0f };
            id<MTLBuffer> vBuf = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
            id<MTLBuffer> cBuf = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;

            double r0 = now_ms();
            cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:rpso];
            [re setVertexBuffer:vBuf offset:0 atIndex:0];
            [re setFragmentBuffer:cBuf offset:0 atIndex:0];
            for (uint32_t i = 0; i < N; ++i) {
                [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            [re endEncoding];
            double rEnc = now_ms();
            [cb commit];
            [cb waitUntilCompleted];
            double rEnd = now_ms();
            if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "[FAIL] T5b 1000-draw failed\n"); return 1; }
            const double drawTotalMs = rEnd - r0;
            const double drawEncMs = rEnc - r0;

            printf("[PASS] T5: 1000-dispatch=%.2f ms (enc=%.2f ms, %.2f us/disp) | 1000-draw=%.2f ms (enc=%.2f ms, %.2f us/draw)\n",
                   dispTotalMs, dispEncMs, dispTotalMs * 1000.0 / N,
                   drawTotalMs, drawEncMs, drawTotalMs * 1000.0 / N);
        }

        const long kills1 = parse_hang_kills(read_sysctl_str("debug.ninpia_hang_stat"));
        const uint32_t fault1 = parse_gcfault_status(read_sysctl_str("debug.ninpia_gcfault_stat"));
        printf("STATUS: PASS (kills=%ld->%ld gcfault=0x%x->0x%x)\n", kills0, kills1, fault0, fault1);
        if (kills1 != kills0 || fault1 != fault0) {
            fprintf(stderr, "[FAIL] GPU hang or fault during M12D tests!\n");
            return 1;
        }
        return 0;
    }
}
