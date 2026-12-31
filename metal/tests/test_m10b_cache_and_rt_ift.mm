/*
 * test_m10b_cache_and_rt_ift.mm — Live-hardware verification for Milestone M10B:
 *   M10B-1: Full-pipeline persistent .phxaco disk cache (Compute + Object + VS + PS + Mesh),
 *           lock-free parallel cache hits, and real persistent PHBA MTLBinaryArchive
 *           (add*PipelineFunctionsWithDescriptor, addFunctionWithDescriptor, serializeToURL,
 *            descriptor.url reload, MTLPipelineOptionFailOnBinaryArchiveMiss pass & fail).
 *   M10B-2: MetalRT dynamic [[intersection(triangle)]] & [[intersection(bounding_box)]]
 *           callbacks with live ray_data [[payload]] mutation, IFT setBuffer:offset:atIndex:
 *           (including Tier-2 device pointer inside constant struct), accept_intersection,
 *           continue_search early-stop, and Cycles-style shadow-all hit accumulation.
 *
 * Links ONLY system frameworks. Loads build/NinpiaNativeMTLDriver.bundle via NSBundle.
 */

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>

#include <dispatch/dispatch.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <atomic>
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

static size_t count_phxaco_files(const std::string &dir) {
    size_t n = 0;
    DIR *d = opendir(dir.c_str());
    if (!d) return 0;
    while (struct dirent *de = readdir(d)) {
        if (de->d_name[0] == '.') continue;
        std::string sub = dir + "/" + de->d_name;
        struct stat st{};
        if (stat(sub.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            n += count_phxaco_files(sub);
        } else if (sub.size() > 7 && sub.compare(sub.size() - 7, 7, ".phxaco") == 0) {
            ++n;
        }
    }
    closedir(d);
    return n;
}

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, fmt, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "  [FAIL] " fmt "\n", ##__VA_ARGS__); \
        ++g_fail; \
        return false; \
    } \
} while (0)

/* ==========================================================================
 * Test 1 + 2 + 3: M10B-1 BinaryArchive + Full-Stage Disk Cache + Parallel Hit
 * ========================================================================== */
static bool test_m10b1_cache_and_archive(id<MTLDevice> dev, id<MTLCommandQueue> q, const std::string &tmpDir) {
    fprintf(stderr, "\n=== [M10B-1] BinaryArchive (Compute/Render/Mesh+Object) + Disk Cache + Parallel ===\n");
    NSError *err = nil;

    NSString *src = @R"(
#include <metal_stdlib>
using namespace metal;

kernel void cs_add(const device uint *a [[buffer(0)]],
                   device uint *b [[buffer(1)]],
                   uint tid [[thread_position_in_grid]]) {
    b[tid] = a[tid] * 3u + 7u;
}

kernel void cs_unarchived(device uint *b [[buffer(0)]],
                          uint tid [[thread_position_in_grid]]) {
    b[tid] = tid + 100u;
}

struct VsOut {
    float4 pos [[position]];
    float4 col;
};

vertex VsOut vs_tri(uint vid [[vertex_id]]) {
    float2 p[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };
    VsOut o;
    o.pos = float4(p[vid], 0.0, 1.0);
    o.col = float4(0.25, 0.5, 0.75, 1.0);
    return o;
}

fragment float4 ps_col(VsOut in [[stage_in]]) {
    return in.col;
}

struct ObjPayload {
    float4 tint;
};
struct MeshVert {
    float4 pos [[position]];
    float4 col;
};
using TriMesh = metal::mesh<MeshVert, void, 3, 1, metal::topology::triangle>;

[[object]]
void obj_pass(object_data ObjPayload &pl [[payload]],
              mesh_grid_properties mgp,
              uint tid [[thread_index_in_threadgroup]]) {
    if (tid == 0u) {
        pl.tint = float4(0.5, 0.25, 1.0, 1.0);
        mgp.set_threadgroups_per_grid(uint3(1, 1, 1));
    }
}

[[mesh]]
void mesh_tri(TriMesh out_mesh,
              const object_data ObjPayload &pl [[payload]],
              uint tid [[thread_index_in_threadgroup]]) {
    if (tid == 0u) {
        out_mesh.set_primitive_count(1u);
        MeshVert v0{ float4(-1.0, -1.0, 0.0, 1.0), pl.tint };
        MeshVert v1{ float4( 3.0, -1.0, 0.0, 1.0), pl.tint };
        MeshVert v2{ float4(-1.0,  3.0, 0.0, 1.0), pl.tint };
        out_mesh.set_vertex(0, v0);
        out_mesh.set_vertex(1, v1);
        out_mesh.set_vertex(2, v2);
        out_mesh.set_index(0, 0);
        out_mesh.set_index(1, 1);
        out_mesh.set_index(2, 2);
    }
}

fragment float4 ps_mesh(MeshVert in [[stage_in]]) {
    return in.col;
}
)";

    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    CHECK(lib != nil, "newLibraryWithSource failed: %s", err ? err.localizedDescription.UTF8String : "nil");

    id<MTLFunction> fnCs    = [lib newFunctionWithName:@"cs_add"];
    id<MTLFunction> fnUnarc = [lib newFunctionWithName:@"cs_unarchived"];
    id<MTLFunction> fnVs    = [lib newFunctionWithName:@"vs_tri"];
    id<MTLFunction> fnPs    = [lib newFunctionWithName:@"ps_col"];
    id<MTLFunction> fnObj   = [lib newFunctionWithName:@"obj_pass"];
    id<MTLFunction> fnMesh  = [lib newFunctionWithName:@"mesh_tri"];
    id<MTLFunction> fnPsM   = [lib newFunctionWithName:@"ps_mesh"];
    CHECK(fnCs && fnUnarc && fnVs && fnPs && fnObj && fnMesh && fnPsM, "missing shader functions");

    /* 1a. Build empty binary archive and populate Compute + Render + Mesh/Object pipelines. */
    MTLBinaryArchiveDescriptor *baDesc = [MTLBinaryArchiveDescriptor new];
    id<MTLBinaryArchive> ba = [dev newBinaryArchiveWithDescriptor:baDesc error:&err];
    CHECK(ba != nil, "newBinaryArchiveWithDescriptor(nil url) failed");

    MTLComputePipelineDescriptor *csDesc = [MTLComputePipelineDescriptor new];
    csDesc.computeFunction = fnCs;
    CHECK([ba addComputePipelineFunctionsWithDescriptor:csDesc error:&err],
          "addComputePipelineFunctions failed: %s", err ? err.localizedDescription.UTF8String : "nil");

    MTLRenderPipelineDescriptor *rpDesc = [MTLRenderPipelineDescriptor new];
    rpDesc.vertexFunction = fnVs;
    rpDesc.fragmentFunction = fnPs;
    rpDesc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    CHECK([ba addRenderPipelineFunctionsWithDescriptor:rpDesc error:&err],
          "addRenderPipelineFunctions failed: %s", err ? err.localizedDescription.UTF8String : "nil");

    MTLMeshRenderPipelineDescriptor *mpDesc = [MTLMeshRenderPipelineDescriptor new];
    mpDesc.objectFunction = fnObj;
    mpDesc.meshFunction = fnMesh;
    mpDesc.fragmentFunction = fnPsM;
    mpDesc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    CHECK([ba addMeshRenderPipelineFunctionsWithDescriptor:mpDesc error:&err],
          "addMeshRenderPipelineFunctions failed: %s", err ? err.localizedDescription.UTF8String : "nil");

    /* Verify disk cache persisted Compute + VS + PS + Object + Mesh (.phxaco >= 6 files). */
    const size_t nCached = count_phxaco_files(tmpDir + "/cache");
    fprintf(stderr, "  [INFO] .phxaco files persisted across Compute+VS+PS+Object+Mesh: %zu\n", nCached);
    CHECK(nCached >= 6u, "expected >= 6 .phxaco files in disk cache, got %zu", nCached);

    /* 1b. Serialize archive to disk and verify reload + invalid-file rejection. */
    NSURL *archUrl = [NSURL fileURLWithPath:[NSString stringWithUTF8String:(tmpDir + "/test.phba").c_str()]];
    CHECK([ba serializeToURL:archUrl error:&err], "serializeToURL failed: %s",
          err ? err.localizedDescription.UTF8String : "nil");

    struct stat ast{};
    CHECK(stat(archUrl.fileSystemRepresentation, &ast) == 0 && ast.st_size > 128,
          "serialized PHBA archive missing or empty (size=%lld)", (long long)ast.st_size);
    fprintf(stderr, "  [INFO] serialized PHBA archive size = %lld bytes\n", (long long)ast.st_size);

    /* Corrupted file must fail with nil + error. */
    NSURL *badUrl = [NSURL fileURLWithPath:[NSString stringWithUTF8String:(tmpDir + "/corrupt.phba").c_str()]];
    [@"NOT_A_VALID_PHBA_ARCHIVE_0123456789" writeToURL:badUrl atomically:YES encoding:NSUTF8StringEncoding error:nil];
    MTLBinaryArchiveDescriptor *badDesc = [MTLBinaryArchiveDescriptor new];
    badDesc.url = badUrl;
    NSError *badErr = nil;
    id<MTLBinaryArchive> badBa = [dev newBinaryArchiveWithDescriptor:badDesc error:&badErr];
    CHECK(badBa == nil && badErr != nil, "corrupt archive load should fail cleanly");

    /* Missing file must fail with nil + error. */
    MTLBinaryArchiveDescriptor *missDesc = [MTLBinaryArchiveDescriptor new];
    missDesc.url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:(tmpDir + "/does_not_exist.phba").c_str()]];
    NSError *missErr = nil;
    id<MTLBinaryArchive> missBa = [dev newBinaryArchiveWithDescriptor:missDesc error:&missErr];
    CHECK(missBa == nil && missErr != nil, "missing archive load should fail cleanly");

    /* Reload valid archive from disk. */
    MTLBinaryArchiveDescriptor *reloadDesc = [MTLBinaryArchiveDescriptor new];
    reloadDesc.url = archUrl;
    id<MTLBinaryArchive> baReload = [dev newBinaryArchiveWithDescriptor:reloadDesc error:&err];
    CHECK(baReload != nil, "reload valid PHBA archive failed: %s",
          err ? err.localizedDescription.UTF8String : "nil");

    /* 1c. Create Compute + Render + Mesh PSOs with MTLPipelineOptionFailOnBinaryArchiveMiss -> MUST PASS! */
    csDesc.binaryArchives = @[baReload];
    id<MTLComputePipelineState> csPso = [dev newComputePipelineStateWithDescriptor:csDesc
                                                                           options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                                                        reflection:nil
                                                                             error:&err];
    CHECK(csPso != nil, "Compute PSO FailOnBinaryArchiveMiss hit failed: %s",
          err ? err.localizedDescription.UTF8String : "nil");

    /* Unarchived shader with FailOnBinaryArchiveMiss MUST FAIL! */
    MTLComputePipelineDescriptor *unarcDesc = [MTLComputePipelineDescriptor new];
    unarcDesc.computeFunction = fnUnarc;
    unarcDesc.binaryArchives = @[baReload];
    NSError *missPsoErr = nil;
    id<MTLComputePipelineState> missPso = [dev newComputePipelineStateWithDescriptor:unarcDesc
                                                                             options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                                                          reflection:nil
                                                                               error:&missPsoErr];
    CHECK(missPso == nil && missPsoErr != nil, "unarchived compute PSO should fail with FailOnBinaryArchiveMiss");

    rpDesc.binaryArchives = @[baReload];
    id<MTLRenderPipelineState> rpPso = [dev newRenderPipelineStateWithDescriptor:rpDesc
                                                                         options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                                                      reflection:nil
                                                                           error:&err];
    CHECK(rpPso != nil, "Render PSO FailOnBinaryArchiveMiss hit failed: %s",
          err ? err.localizedDescription.UTF8String : "nil");

    mpDesc.binaryArchives = @[baReload];
    id<MTLRenderPipelineState> mpPso = [dev newRenderPipelineStateWithMeshDescriptor:mpDesc
                                                                             options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                                                          reflection:nil
                                                                               error:&err];
    CHECK(mpPso != nil, "Mesh+Object PSO FailOnBinaryArchiveMiss hit failed: %s",
          err ? err.localizedDescription.UTF8String : "nil");

    /* 1d. Execute all 3 archive-loaded PSOs on live GPU & check exact outputs! */
    id<MTLBuffer> inBuf = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
    id<MTLBuffer> outBuf = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
    uint32_t *ip = static_cast<uint32_t *>(inBuf.contents);
    for (uint32_t i = 0; i < 64u; ++i) ip[i] = i + 1u;

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:32 height:32 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> rtRp = [dev newTextureWithDescriptor:td];
    id<MTLTexture> rtMp = [dev newTextureWithDescriptor:td];

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:csPso];
    [ce setBuffer:inBuf offset:0 atIndex:0];
    [ce setBuffer:outBuf offset:0 atIndex:1];
    [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [ce endEncoding];

    MTLRenderPassDescriptor *rpd1 = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd1.colorAttachments[0].texture = rtRp;
    rpd1.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd1.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd1.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:rpd1];
    [re1 setRenderPipelineState:rpPso];
    [re1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re1 endEncoding];

    MTLRenderPassDescriptor *rpd2 = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd2.colorAttachments[0].texture = rtMp;
    rpd2.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd2.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd2.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    id<MTLRenderCommandEncoder> re2 = [cb renderCommandEncoderWithDescriptor:rpd2];
    [re2 setRenderPipelineState:mpPso];
    [re2 drawMeshThreadgroups:MTLSizeMake(1, 1, 1)
        threadsPerObjectThreadgroup:MTLSizeMake(32, 1, 1)
          threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
    [re2 endEncoding];

    [cb commit];
    [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted, "archive-loaded PSO CB failed: %s",
          cb.error ? cb.error.localizedDescription.UTF8String : "nil");

    const uint32_t *op = static_cast<const uint32_t *>(outBuf.contents);
    for (uint32_t i = 0; i < 64u; ++i) {
        CHECK(op[i] == (i + 1u) * 3u + 7u, "cs_add mismatch at %u: got %u", i, op[i]);
    }
    uint8_t px1[4] = {}, px2[4] = {};
    [rtRp getBytes:px1 bytesPerRow:32 * 4 fromRegion:MTLRegionMake2D(16, 16, 1, 1) mipmapLevel:0];
    [rtMp getBytes:px2 bytesPerRow:32 * 4 fromRegion:MTLRegionMake2D(16, 16, 1, 1) mipmapLevel:0];
    CHECK(abs((int)px1[0] - 64) <= 2 && abs((int)px1[1] - 128) <= 2 && abs((int)px1[2] - 191) <= 2,
          "render archive px mismatch: (%u,%u,%u,%u)", px1[0], px1[1], px1[2], px1[3]);
    CHECK(abs((int)px2[0] - 128) <= 2 && abs((int)px2[1] - 64) <= 2 && abs((int)px2[2] - 255) <= 2,
          "mesh+object archive px mismatch: (%u,%u,%u,%u)", px2[0], px2[1], px2[2], px2[3]);

    /* 1e. 8-thread concurrent lock-free BinaryArchive + disk cache hit stress test. */
    std::atomic<int> parFail{0};
    std::atomic<int> *parFailPtr = &parFail;
    dispatch_group_t grp = dispatch_group_create();
    dispatch_queue_t pq = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    for (int t = 0; t < 8; ++t) {
        dispatch_group_async(grp, pq, ^{
            @autoreleasepool {
                for (int r = 0; r < 4; ++r) {
                    NSError *terr = nil;
                    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
                    d.computeFunction = fnCs;
                    d.binaryArchives = @[baReload];
                    id<MTLComputePipelineState> p =
                        [dev newComputePipelineStateWithDescriptor:d
                                                           options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                                        reflection:nil
                                                             error:&terr];
                    if (!p) { parFailPtr->fetch_add(1); return; }
                    MTLMeshRenderPipelineDescriptor *md = [MTLMeshRenderPipelineDescriptor new];
                    md.objectFunction = fnObj;
                    md.meshFunction = fnMesh;
                    md.fragmentFunction = fnPsM;
                    md.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
                    md.binaryArchives = @[baReload];
                    id<MTLRenderPipelineState> mp =
                        [dev newRenderPipelineStateWithMeshDescriptor:md
                                                              options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                                           reflection:nil
                                                                error:&terr];
                    if (!mp) { parFailPtr->fetch_add(1); return; }
                }
            }
        });
    }
    dispatch_group_wait(grp, DISPATCH_TIME_FOREVER);
    CHECK(parFail.load() == 0, "parallel lock-free archive lookup had %d failures", parFail.load());

    fprintf(stderr, "  [PASS] M10B-1 BinaryArchive + Disk Cache (Compute/VS/PS/Object/Mesh) + 8-thread parallel hit\n");
    ++g_pass;
    return true;
}

/* ==========================================================================
 * Test 4 + 5: M10B-2 MetalRT Dynamic [[intersection(triangle & bounding_box)]]
 * ========================================================================== */
static bool test_m10b2_rt_intersection_callbacks(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    fprintf(stderr, "\n=== [M10B-2] MetalRT Dynamic [[intersection(triangle/bbox)]] + Payload + IFT Buffers ===\n");
    NSError *err = nil;

    NSString *src = @R"(
#include <metal_stdlib>
#include <metal_raytracing>
using namespace metal;
using namespace metal::raytracing;

struct IftParams {
    device uint *hit_log;
    uint skip_prim;
    uint mode; /* 0 = skip self + closest, 1 = early stop (accept=false, cont=false), 2 = shadow_all */
};

struct TriPayload {
    uint visit_count;
    uint prim_sum;
    uint blocked;
    float last_t;
};

struct PrimRes {
    bool accept [[accept_intersection]];
    bool continue_search [[continue_search]];
};

struct BboxRes {
    bool accept [[accept_intersection]];
    bool continue_search [[continue_search]];
    float distance [[distance]];
};

[[intersection(triangle, triangle_data, instancing)]]
PrimRes tri_cb(
    constant IftParams &params [[buffer(1)]],
    ray_data TriPayload &payload [[payload]],
    uint inst_id [[instance_id]],
    uint user_id [[user_instance_id]],
    uint prim_id [[primitive_id]],
    float2 bary [[barycentric_coord]],
    float dist [[distance]])
{
    uint idx = payload.visit_count;
    payload.visit_count = idx + 1u;
    payload.prim_sum += (prim_id + user_id);
    payload.last_t = dist;
    if (idx < 8u && params.hit_log != nullptr) {
        params.hit_log[idx] = prim_id + user_id + inst_id * 1000u;
    }

    PrimRes res;
    if (params.mode == 0u) {
        /* Self-intersection skip: reject skip_prim, accept others & continue searching for closer */
        res.accept = (prim_id != params.skip_prim);
        res.continue_search = true;
    } else if (params.mode == 1u) {
        /* Early terminate without accepting */
        res.accept = false;
        res.continue_search = false;
    } else {
        /* Cycles shadow-all pattern: transparent prims (<2) continue with accept=false,
         * opaque prim (==2) sets payload.blocked=1, accept=true, continue_search=false */
        if (prim_id == 2u) {
            payload.blocked = 1u;
            res.accept = true;
            res.continue_search = false;
        } else {
            res.accept = false;
            res.continue_search = true;
        }
    }
    return res;
}

struct SpherePayload {
    uint calls;
    float hit_z;
};

[[intersection(bounding_box, triangle_data, instancing)]]
BboxRes sphere_cb(
    ray_data SpherePayload &payload [[payload]],
    float3 orig [[origin]],
    float3 dir [[direction]],
    float tmin [[min_distance]],
    float tmax [[max_distance]])
{
    payload.calls += 1u;
    /* Unit sphere at origin (radius = 1.0) */
    float a = dot(dir, dir);
    float b = 2.0f * dot(orig, dir);
    float c = dot(orig, orig) - 1.0f;
    float disc = b * b - 4.0f * a * c;
    BboxRes res;
    res.accept = false;
    res.continue_search = true;
    res.distance = tmax;
    if (disc >= 0.0f) {
        float t = (-b - sqrt(disc)) / (2.0f * a);
        if (t >= tmin && t <= tmax) {
            res.accept = true;
            res.continue_search = true;
            res.distance = t;
            payload.hit_z = orig.z + t * dir.z;
        }
    }
    return res;
}

struct TraceOut {
    uint hit_type;
    uint prim_id;
    uint user_id;
    float dist;
    uint visit_count;
    uint prim_sum;
    uint blocked;
    float last_t;
};

kernel void trace_tri_cb(
    instance_acceleration_structure tlas [[buffer(0)]],
    intersection_function_table<triangle_data, instancing> ift [[buffer(1)]],
    device TraceOut *out [[buffer(2)]],
    uint tid [[thread_position_in_grid]])
{
    if (tid != 0u) return;
    ray r;
    r.origin = float3(0.0f, 0.0f, 0.0f);
    r.direction = float3(0.0f, 0.0f, 1.0f);
    r.min_distance = 0.01f;
    r.max_distance = 100.0f;

    intersector<triangle_data, instancing> inter;
    inter.force_opacity(forced_opacity::non_opaque);
    inter.assume_geometry_type(geometry_type::triangle);

    TriPayload pl{0u, 0u, 0u, 0.0f};
    auto hit = inter.intersect(r, tlas, 0xFFu, ift, pl);
    out[0].hit_type    = (hit.type == intersection_type::triangle) ? 1u : 0u;
    out[0].prim_id     = hit.primitive_id;
    out[0].user_id     = hit.user_instance_id;
    out[0].dist        = hit.distance;
    out[0].visit_count = pl.visit_count;
    out[0].prim_sum    = pl.prim_sum;
    out[0].blocked     = pl.blocked;
    out[0].last_t      = pl.last_t;
}

kernel void trace_tri_ext_mask(
    instance_acceleration_structure tlas [[buffer(0)]],
    constant uint *ray_mask [[buffer(1)]],
    device uint *out [[buffer(2)]],
    uint tid [[thread_position_in_grid]])
{
    if (tid != 0u) return;
    ray r(float3(0.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, 1.0f), 0.01f, 100.0f);
    intersector<triangle_data, instancing, extended_limits> inter;
    inter.force_opacity(forced_opacity::opaque);
    inter.assume_geometry_type(geometry_type::triangle);
    auto hit = inter.intersect(r, tlas, ray_mask[0]);
    out[0] = (hit.type == intersection_type::triangle) ? 1u : 0u;
    out[1] = hit.primitive_id;
}

struct SphereOut {
    uint hit_type;
    float dist;
    uint calls;
    float hit_z;
};

kernel void trace_sphere_cb(
    instance_acceleration_structure tlas [[buffer(0)]],
    intersection_function_table<triangle_data, instancing> ift [[buffer(1)]],
    device SphereOut *out [[buffer(2)]],
    uint tid [[thread_position_in_grid]])
{
    if (tid != 0u) return;
    ray r;
    r.origin = float3(0.0f, 0.0f, -5.0f);
    r.direction = float3(0.0f, 0.0f, 1.0f);
    r.min_distance = 0.01f;
    r.max_distance = 100.0f;

    intersector<triangle_data, instancing> inter;
    inter.force_opacity(forced_opacity::non_opaque);
    inter.assume_geometry_type(geometry_type::bounding_box);

    SpherePayload pl{0u, 0.0f};
    auto hit = inter.intersect(r, tlas, 0xFFu, ift, pl);
    out[0].hit_type = (hit.type == intersection_type::bounding_box) ? 2u : 0u;
    out[0].dist     = hit.distance;
    out[0].calls    = pl.calls;
    out[0].hit_z    = pl.hit_z;
}
)";

    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    CHECK(lib != nil, "M10B-2 Metal source compile failed: %s",
          err ? err.localizedDescription.UTF8String : "nil");

    id<MTLFunction> fnTriCb   = [lib newFunctionWithName:@"tri_cb"];
    id<MTLFunction> fnSphCb   = [lib newFunctionWithName:@"sphere_cb"];
    id<MTLFunction> fnTraceT  = [lib newFunctionWithName:@"trace_tri_cb"];
    id<MTLFunction> fnTraceS  = [lib newFunctionWithName:@"trace_sphere_cb"];
    CHECK(fnTriCb && fnSphCb && fnTraceT && fnTraceS, "missing M10B-2 functions");
    CHECK(fnTriCb.functionType == MTLFunctionTypeIntersection, "tri_cb wrong functionType");
    CHECK(fnSphCb.functionType == MTLFunctionTypeIntersection, "sphere_cb wrong functionType");

    /* Link BOTH callbacks onto BOTH PSOs to test payload-size + geom-kind filtering & FNV-1a dispatch! */
    MTLLinkedFunctions *lf = [MTLLinkedFunctions linkedFunctions];
    lf.functions = @[fnTriCb, fnSphCb];

    MTLComputePipelineDescriptor *dT = [MTLComputePipelineDescriptor new];
    dT.computeFunction = fnTraceT;
    dT.linkedFunctions = lf;
    id<MTLComputePipelineState> psoTri = [dev newComputePipelineStateWithDescriptor:dT options:0 reflection:nil error:&err];
    CHECK(psoTri != nil, "psoTri compile failed: %s", err ? err.localizedDescription.UTF8String : "nil");

    MTLComputePipelineDescriptor *dS = [MTLComputePipelineDescriptor new];
    dS.computeFunction = fnTraceS;
    dS.linkedFunctions = lf;
    id<MTLComputePipelineState> psoSph = [dev newComputePipelineStateWithDescriptor:dS options:0 reflection:nil error:&err];
    CHECK(psoSph != nil, "psoSph compile failed: %s", err ? err.localizedDescription.UTF8String : "nil");

    /* Build 3-triangle stacked BLAS along +Z: prim 0 @ z=1, prim 1 @ z=2, prim 2 @ z=3. */
    const float tris[9 * 3] = {
        -1.0f, -1.0f, 1.0f,   1.0f, -1.0f, 1.0f,   0.0f, 1.0f, 1.0f,
        -1.0f, -1.0f, 2.0f,   1.0f, -1.0f, 2.0f,   0.0f, 1.0f, 2.0f,
        -1.0f, -1.0f, 3.0f,   1.0f, -1.0f, 3.0f,   0.0f, 1.0f, 3.0f,
    };
    id<MTLBuffer> vbuf = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
    MTLAccelerationStructureTriangleGeometryDescriptor *tg = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
    tg.vertexBuffer = vbuf;
    tg.vertexStride = 12;
    tg.triangleCount = 3;
    tg.opaque = NO;
    tg.intersectionFunctionTableOffset = 0;

    MTLPrimitiveAccelerationStructureDescriptor *blasDesc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
    blasDesc.geometryDescriptors = @[tg];
    MTLAccelerationStructureSizes blasSz = [dev accelerationStructureSizesWithDescriptor:blasDesc];
    id<MTLAccelerationStructure> triBlas = [dev newAccelerationStructureWithSize:blasSz.accelerationStructureSize];
    id<MTLBuffer> blasScratch = [dev newBufferWithLength:blasSz.buildScratchBufferSize options:MTLResourceStorageModePrivate];

    /* Build TLAS with userID = 100. */
    MTLAccelerationStructureUserIDInstanceDescriptor instDesc{};
    instDesc.transformationMatrix = MTLPackedFloat4x3(
        MTLPackedFloat3Make(1, 0, 0),
        MTLPackedFloat3Make(0, 1, 0),
        MTLPackedFloat3Make(0, 0, 1),
        MTLPackedFloat3Make(0, 0, 0)
    );
    instDesc.options = MTLAccelerationStructureInstanceOptionNonOpaque |
                       MTLAccelerationStructureInstanceOptionDisableTriangleCulling;
    instDesc.mask = 0x201u; /* bit 0 (standard 8-bit) + bit 9 (extended_limits PATH_RAY_SHADOW_OPAQUE) */
    instDesc.intersectionFunctionTableOffset = 0;
    instDesc.accelerationStructureIndex = 0;
    instDesc.userID = 100;
    id<MTLBuffer> instBuf = [dev newBufferWithBytes:&instDesc length:sizeof(instDesc) options:MTLResourceStorageModeShared];

    MTLInstanceAccelerationStructureDescriptor *tlasDesc = [MTLInstanceAccelerationStructureDescriptor descriptor];
    tlasDesc.instancedAccelerationStructures = @[triBlas];
    tlasDesc.instanceDescriptorBuffer = instBuf;
    tlasDesc.instanceCount = 1;
    tlasDesc.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeUserID;
    tlasDesc.instanceDescriptorStride = sizeof(MTLAccelerationStructureUserIDInstanceDescriptor);
    MTLAccelerationStructureSizes tlasSz = [dev accelerationStructureSizesWithDescriptor:tlasDesc];
    id<MTLAccelerationStructure> triTlas = [dev newAccelerationStructureWithSize:tlasSz.accelerationStructureSize];
    id<MTLBuffer> tlasScratch = [dev newBufferWithLength:tlasSz.buildScratchBufferSize options:MTLResourceStorageModePrivate];

    /* Build Sphere AABB BLAS + TLAS: [-1, 1]^3. */
    const float aabb[6] = { -1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f };
    id<MTLBuffer> abuf = [dev newBufferWithBytes:aabb length:sizeof(aabb) options:MTLResourceStorageModeShared];
    MTLAccelerationStructureBoundingBoxGeometryDescriptor *bg = [MTLAccelerationStructureBoundingBoxGeometryDescriptor descriptor];
    bg.boundingBoxBuffer = abuf;
    bg.boundingBoxCount = 1;
    bg.boundingBoxStride = sizeof(aabb);
    bg.opaque = NO;
    bg.intersectionFunctionTableOffset = 0;

    MTLPrimitiveAccelerationStructureDescriptor *aabbBlasDesc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
    aabbBlasDesc.geometryDescriptors = @[bg];
    MTLAccelerationStructureSizes aBlasSz = [dev accelerationStructureSizesWithDescriptor:aabbBlasDesc];
    id<MTLAccelerationStructure> sphBlas = [dev newAccelerationStructureWithSize:aBlasSz.accelerationStructureSize];
    id<MTLBuffer> aBlasScratch = [dev newBufferWithLength:aBlasSz.buildScratchBufferSize options:MTLResourceStorageModePrivate];

    MTLInstanceAccelerationStructureDescriptor *aTlasDesc = [MTLInstanceAccelerationStructureDescriptor descriptor];
    aTlasDesc.instancedAccelerationStructures = @[sphBlas];
    aTlasDesc.instanceDescriptorBuffer = instBuf;
    aTlasDesc.instanceCount = 1;
    aTlasDesc.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeUserID;
    aTlasDesc.instanceDescriptorStride = sizeof(MTLAccelerationStructureUserIDInstanceDescriptor);
    MTLAccelerationStructureSizes aTlasSz = [dev accelerationStructureSizesWithDescriptor:aTlasDesc];
    id<MTLAccelerationStructure> sphTlas = [dev newAccelerationStructureWithSize:aTlasSz.accelerationStructureSize];
    id<MTLBuffer> aTlasScratch = [dev newBufferWithLength:aTlasSz.buildScratchBufferSize options:MTLResourceStorageModePrivate];

    id<MTLCommandBuffer> bcb = [q commandBuffer];
    id<MTLAccelerationStructureCommandEncoder> ase = [bcb accelerationStructureCommandEncoder];
    [ase buildAccelerationStructure:triBlas descriptor:blasDesc scratchBuffer:blasScratch scratchBufferOffset:0];
    [ase buildAccelerationStructure:triTlas descriptor:tlasDesc scratchBuffer:tlasScratch scratchBufferOffset:0];
    [ase buildAccelerationStructure:sphBlas descriptor:aabbBlasDesc scratchBuffer:aBlasScratch scratchBufferOffset:0];
    [ase buildAccelerationStructure:sphTlas descriptor:aTlasDesc scratchBuffer:aTlasScratch scratchBufferOffset:0];
    [ase endEncoding];
    [bcb commit];
    [bcb waitUntilCompleted];
    CHECK(bcb.status == MTLCommandBufferStatusCompleted, "AS build failed");

    /* Build IFT for triangles (populated with handle from psoSph to prove cross-PSO deterministic ID!). */
    MTLIntersectionFunctionTableDescriptor *iftDesc = [MTLIntersectionFunctionTableDescriptor new];
    iftDesc.functionCount = 2;
    id<MTLIntersectionFunctionTable> iftTri = [psoTri newIntersectionFunctionTableWithDescriptor:iftDesc];
    id<MTLFunctionHandle> hTri = [psoSph functionHandleWithFunction:fnTriCb]; /* intentionally from OTHER PSO! */
    CHECK(iftTri != nil && hTri != nil, "failed to create tri IFT or handle");
    [iftTri setFunction:hTri atIndex:0];

    struct HostIftParams { uint64_t hit_log_va; uint32_t skip_prim; uint32_t mode; };
    struct HostTraceOut {
        uint32_t hit_type, prim_id, user_id;
        float dist;
        uint32_t visit_count, prim_sum, blocked;
        float last_t;
    };
    id<MTLBuffer> hitLogBuf = [dev newBufferWithLength:8 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
    id<MTLBuffer> paramsBuf = [dev newBufferWithLength:sizeof(HostIftParams) options:MTLResourceStorageModeShared];
    id<MTLBuffer> outTriBuf = [dev newBufferWithLength:sizeof(HostTraceOut) options:MTLResourceStorageModeShared];
    [iftTri setBuffer:paramsBuf offset:0 atIndex:1];

    auto run_tri_mode = [&](uint32_t mode, uint32_t skipPrim, HostTraceOut &res, std::vector<uint32_t> &logOut) -> bool {
        memset(hitLogBuf.contents, 0xFF, 8 * sizeof(uint32_t));
        memset(outTriBuf.contents, 0, sizeof(HostTraceOut));
        HostIftParams *p = static_cast<HostIftParams *>(paramsBuf.contents);
        p->hit_log_va = hitLogBuf.gpuAddress;
        p->skip_prim = skipPrim;
        p->mode = mode;

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:psoTri];
        [ce setAccelerationStructure:triTlas atBufferIndex:0];
        [ce setIntersectionFunctionTable:iftTri atBufferIndex:1];
        [ce setBuffer:outTriBuf offset:0 atIndex:2];
        [ce useResource:triBlas usage:MTLResourceUsageRead];
        [ce useResource:paramsBuf usage:MTLResourceUsageRead];
        [ce useResource:hitLogBuf usage:MTLResourceUsageWrite];
        [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) return false;
        memcpy(&res, outTriBuf.contents, sizeof(res));
        logOut.resize(8);
        memcpy(logOut.data(), hitLogBuf.contents, 8 * sizeof(uint32_t));
        return true;
    };

    HostTraceOut r0{}, r1{}, r2{};
    std::vector<uint32_t> log0, log1, log2;

    /* Mode 0: skip_prim=0 -> rejects z=1, accepts z=2 (prim 1, user_id 100), visits >= 2! */
    CHECK(run_tri_mode(0u, 0u, r0, log0), "mode 0 dispatch failed");
    fprintf(stderr, "  [INFO] Mode 0 (self-skip): type=%u prim=%u user=%u dist=%.2f visits=%u log0=%u log1=%u\n",
            r0.hit_type, r0.prim_id, r0.user_id, r0.dist, r0.visit_count, log0[0], log0[1]);
    CHECK(r0.hit_type == 1u && r0.prim_id == 1u && r0.user_id == 100u && fabsf(r0.dist - 2.0f) < 1e-3f,
          "Mode 0 hit mismatch");
    CHECK(r0.visit_count >= 2u && (log0[0] == 100u || log0[1] == 100u) && (log0[0] == 101u || log0[1] == 101u),
          "Mode 0 payload / IFT Tier-2 hit_log mismatch");

    /* Mode 1: accept=false, continue_search=false -> visits == 1, hit_type == 0! */
    CHECK(run_tri_mode(1u, 99u, r1, log1), "mode 1 dispatch failed");
    fprintf(stderr, "  [INFO] Mode 1 (early-stop): type=%u visits=%u log0=%u\n",
            r1.hit_type, r1.visit_count, log1[0]);
    CHECK(r1.hit_type == 0u && r1.visit_count == 1u && log1[0] >= 100u && log1[0] <= 102u,
          "Mode 1 early-stop mismatch");

    /* Mode 2: shadow-all (prims 0,1 transparent -> continue; prim 2 opaque -> blocked=1, accept=true, stop!) */
    CHECK(run_tri_mode(2u, 99u, r2, log2), "mode 2 dispatch failed");
    fprintf(stderr, "  [INFO] Mode 2 (shadow-all): type=%u prim=%u dist=%.2f visits=%u sum=%u blocked=%u\n",
            r2.hit_type, r2.prim_id, r2.dist, r2.visit_count, r2.prim_sum, r2.blocked);
    CHECK(r2.hit_type == 1u && r2.prim_id == 2u && fabsf(r2.dist - 3.0f) < 1e-3f && r2.blocked == 1u,
          "Mode 2 shadow-all hit/blocked mismatch");
    CHECK(r2.visit_count >= 1u && r2.visit_count <= 3u, "Mode 2 visit_count out of range");

    /* Test 5: Bounding-box analytic ray-sphere intersection callback! */
    id<MTLIntersectionFunctionTable> iftSph = [psoSph newIntersectionFunctionTableWithDescriptor:iftDesc];
    id<MTLFunctionHandle> hSph = [psoTri functionHandleWithFunction:fnSphCb];
    CHECK(iftSph != nil && hSph != nil, "failed to create sphere IFT");
    [iftSph setFunction:hSph atIndex:0];

    struct HostSphOut { uint32_t hit_type; float dist; uint32_t calls; float hit_z; };
    id<MTLBuffer> outSphBuf = [dev newBufferWithLength:sizeof(HostSphOut) options:MTLResourceStorageModeShared];
    memset(outSphBuf.contents, 0, sizeof(HostSphOut));

    id<MTLCommandBuffer> scb = [q commandBuffer];
    id<MTLComputeCommandEncoder> sce = [scb computeCommandEncoder];
    [sce setComputePipelineState:psoSph];
    [sce setAccelerationStructure:sphTlas atBufferIndex:0];
    [sce setIntersectionFunctionTable:iftSph atBufferIndex:1];
    [sce setBuffer:outSphBuf offset:0 atIndex:2];
    [sce useResource:sphBlas usage:MTLResourceUsageRead];
    [sce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [sce endEncoding];
    [scb commit];
    [scb waitUntilCompleted];
    CHECK(scb.status == MTLCommandBufferStatusCompleted, "sphere CB failed");

    HostSphOut sout{};
    memcpy(&sout, outSphBuf.contents, sizeof(sout));
    fprintf(stderr, "  [INFO] BBox analytic sphere: type=%u dist=%.4f calls=%u hit_z=%.4f\n",
            sout.hit_type, sout.dist, sout.calls, sout.hit_z);
    CHECK(sout.hit_type == 2u && fabsf(sout.dist - 4.0f) < 1e-3f &&
          sout.calls == 1u && fabsf(sout.hit_z - (-1.0f)) < 1e-3f,
          "BBox sphere callback mismatch");

    /* Test 6: Metal 3.2 extended_limits 32-bit visibility mask (bit 9 = 0x200 hit, bit 10 = 0x400 miss). */
    id<MTLFunction> fnExt = [lib newFunctionWithName:@"trace_tri_ext_mask"];
    CHECK(fnExt != nil, "missing trace_tri_ext_mask");
    id<MTLComputePipelineState> psoExt = [dev newComputePipelineStateWithFunction:fnExt error:&err];
    CHECK(psoExt != nil, "failed to build psoExt");
    auto run_ext_mask = [&](uint32_t mask, uint32_t &hitType) -> bool {
        id<MTLBuffer> mbuf = [dev newBufferWithBytes:&mask length:4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> obuf = [dev newBufferWithLength:8 options:MTLResourceStorageModeShared];
        memset(obuf.contents, 0, 8);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:psoExt];
        [ce setAccelerationStructure:triTlas atBufferIndex:0];
        [ce setBuffer:mbuf offset:0 atIndex:1];
        [ce setBuffer:obuf offset:0 atIndex:2];
        [ce useResource:triBlas usage:MTLResourceUsageRead];
        [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) return false;
        hitType = static_cast<const uint32_t *>(obuf.contents)[0];
        return true;
    };
    uint32_t extHit = 0u, extMiss = 99u;
    CHECK(run_ext_mask(0x200u, extHit) && run_ext_mask(0x400u, extMiss), "extended_limits dispatch failed");
    fprintf(stderr, "  [INFO] extended_limits 32-bit mask: mask=0x200->hit=%u mask=0x400->hit=%u\n",
            extHit, extMiss);
    CHECK(extHit == 1u && extMiss == 0u, "extended_limits 32-bit mask mismatch");

    fprintf(stderr, "  [PASS] M10B-2 MetalRT Triangle & BBox [[intersection]] + Payload + IFT Buffers + 32-bit Mask\n");
    ++g_pass;
    return true;
}

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = (argc > 1) ? argv[1] : "build/NinpiaNativeMTLDriver.bundle";

        /* Use an isolated temp disk cache directory so we strictly verify cold->warm persistence. */
        char tmpl[] = "/tmp/ninpia_m10b_test_XXXXXX";
        char *td = mkdtemp(tmpl);
        if (!td) {
            fprintf(stderr, "[FAIL] mkdtemp failed\n");
            return 1;
        }
        std::string tmpDir(td);
        std::string cacheDir = tmpDir + "/cache";
        mkdir(cacheDir.c_str(), 0700);
        setenv("NINPIA_NATIVE_CACHE_DIR", cacheDir.c_str(), 1);

        const long killsBefore = parse_hang_kills(read_sysctl_str("debug.ninpia_hang_stat"));
        id<MTLDevice> dev = load_staged_device(bundlePath);
        if (!dev) return 2;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) return 3;

        test_m10b1_cache_and_archive(dev, q, tmpDir);
        test_m10b2_rt_intersection_callbacks(dev, q);

        const std::string hangAfter = read_sysctl_str("debug.ninpia_hang_stat");
        const std::string faultAfter = read_sysctl_str("debug.ninpia_gcfault_stat");
        const long killsAfter = parse_hang_kills(hangAfter);
        const uint32_t faultSt = parse_gcfault_status(faultAfter);
        fprintf(stderr, "\n=== GPU Health: kills=%ld->%ld fault=0x%x ===\n",
                killsBefore, killsAfter, faultSt);
        if (killsAfter != killsBefore || faultSt != 0u) {
            fprintf(stderr, "[FAIL] GPU health regression!\n");
            ++g_fail;
        }

        /* Cleanup temp directory */
        NSFileManager *fm = [NSFileManager defaultManager];
        [fm removeItemAtPath:[NSString stringWithUTF8String:tmpDir.c_str()] error:nil];

        fprintf(stderr, "=== M10B SUMMARY: PASS=%d FAIL=%d ===\n", g_pass, g_fail);
        return (g_fail == 0) ? 0 : 1;
    }
}
