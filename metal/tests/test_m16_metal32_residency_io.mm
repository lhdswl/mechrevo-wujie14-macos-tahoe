/*
 * test_m16_metal32_residency_io.mm — Live Radeon 780M verification for NinpiaMetal v64 (M16):
 *   T1: Metal 3.2 MTLResidencySet semantics (pending vs committed allocatedSize, add/remove/all,
 *       requestResidency/endResidency, nil descriptor error).
 *   T2: Queue / CommandBuffer / ComputeEncoder ResidencySet lifetime retention across real GPU
 *       bindless-style execution (device pointer via gpuAddress) + deterministic release.
 *   T3: Metal 3 MTLIOFileHandle & MTLIOCommandQueue (Serial & Concurrent) loadBytes,
 *       loadBuffer (Shared fast path & Private GPU blit path) verified by GPU compute checksum.
 *   T4: MTLIOCommandBuffer loadTexture into Private 2D RGBA8 (padded pitch) and Private 3D RGBA8,
 *       verified bit-exact by real GPU compute sampling/readback.
 *   T5: GPU <-> IO MTLSharedEvent handoff (waitForEvent / signalEvent), copyStatusToBuffer
 *       (Shared & Private), enqueueBarrier, addCompletedHandler, and tryCancel wakeup.
 *   T6: Custom MTLIOScratchBufferAllocator (success + nil-return cancellation) & error handling.
 */

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <objc/message.h>

#include <sys/sysctl.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

@interface NSObject (NinpiaM16LoaderSPI)
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
@end

/* Custom MTLIOScratchBuffer & Allocator for T6 */
@interface NinpiaTestScratchBuf : NSObject <MTLIOScratchBuffer>
@property (readonly) id<MTLBuffer> buffer;
- (instancetype)initWithBuffer:(id<MTLBuffer>)buf;
@end

@implementation NinpiaTestScratchBuf
- (instancetype)initWithBuffer:(id<MTLBuffer>)buf {
    self = [super init];
    if (self) _buffer = buf;
    return self;
}
@end

@interface NinpiaTestScratchAllocator : NSObject <MTLIOScratchBufferAllocator> {
  @public
    id<MTLDevice> _dev;
    std::atomic<int> _allocCount;
    BOOL _returnNil;
}
- (instancetype)initWithDevice:(id<MTLDevice>)dev;
@end

@implementation NinpiaTestScratchAllocator
- (instancetype)initWithDevice:(id<MTLDevice>)dev {
    self = [super init];
    if (self) { _dev = dev; _allocCount.store(0); _returnNil = NO; }
    return self;
}
- (id<MTLIOScratchBuffer>)newScratchBufferWithMinimumSize:(NSUInteger)minimumSize {
    _allocCount.fetch_add(1);
    if (_returnNil) return nil;
    id<MTLBuffer> b = [_dev newBufferWithLength:minimumSize options:MTLResourceStorageModeShared];
    return b ? [[NinpiaTestScratchBuf alloc] initWithBuffer:b] : nil;
}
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
    id dev = [[cls alloc] initWithAcceleratorPort:svc];
    IOObjectRelease(svc);
    return (id<MTLDevice>)dev;
}

static NSString *const kM16Shaders = @R"METAL(
#include <metal_stdlib>
using namespace metal;

struct PtrArgs {
    uint64_t srcVa;
    uint32_t count;
    uint32_t pad;
};

kernel void m16_read_ptr_xor(
    constant PtrArgs &args [[buffer(0)]],
    device uint32_t  *out  [[buffer(1)]],
    uint              gid  [[thread_position_in_grid]])
{
    if (gid >= args.count) return;
    const device uint32_t *src = reinterpret_cast<const device uint32_t *>(args.srcVa);
    out[gid] = src[gid] ^ 0xA5A55A5Au;
}

kernel void m16_copy_u32(
    const device uint32_t *src [[buffer(0)]],
    device uint32_t       *dst [[buffer(1)]],
    constant uint32_t     &n   [[buffer(2)]],
    uint                   gid [[thread_position_in_grid]])
{
    if (gid < n) dst[gid] = src[gid];
}

kernel void m16_dump_tex2d(
    texture2d<uint, access::read> tex [[texture(0)]],
    device uint32_t              *out [[buffer(0)]],
    uint2                         gid [[thread_position_in_grid]])
{
    uint w = tex.get_width();
    uint h = tex.get_height();
    if (gid.x >= w || gid.y >= h) return;
    uint4 px = tex.read(gid);
    out[gid.y * w + gid.x] = (px.x & 0xFFu) | ((px.y & 0xFFu) << 8) |
                             ((px.z & 0xFFu) << 16) | ((px.w & 0xFFu) << 24);
}

kernel void m16_dump_tex3d(
    texture3d<uint, access::read> tex [[texture(0)]],
    device uint32_t              *out [[buffer(0)]],
    uint3                         gid [[thread_position_in_grid]])
{
    uint w = tex.get_width();
    uint h = tex.get_height();
    uint d = tex.get_depth();
    if (gid.x >= w || gid.y >= h || gid.z >= d) return;
    uint4 px = tex.read(gid);
    out[(gid.z * h + gid.y) * w + gid.x] =
        (px.x & 0xFFu) | ((px.y & 0xFFu) << 8) |
        ((px.z & 0xFFu) << 16) | ((px.w & 0xFFu) << 24);
}
)METAL";

#define CHECK(cond, fmt, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "[FAIL] " fmt "\n", ##__VA_ARGS__); \
        return false; \
    } \
} while (0)

static bool run_t1_residency_set_semantics(id<MTLDevice> dev) {
    NSError *err = nil;
    MTLResidencySetDescriptor *nilDesc = nil;
    id<MTLResidencySet> bad = [dev newResidencySetWithDescriptor:nilDesc error:&err];
    CHECK(bad == nil && err != nil, "T1: nil descriptor should fail with NSError");

    MTLResidencySetDescriptor *desc = [[MTLResidencySetDescriptor alloc] init];
    desc.label = @"M16.T1.ResSet";
    desc.initialCapacity = 8;
    err = nil;
    id<MTLResidencySet> rs = [dev newResidencySetWithDescriptor:desc error:&err];
    CHECK(rs != nil && err == nil, "T1: newResidencySetWithDescriptor failed");
    CHECK([rs.label isEqualToString:@"M16.T1.ResSet"], "T1: label mismatch");
    CHECK(rs.allocatedSize == 0ull && rs.allocationCount == 0u, "T1: initial state not empty");

    id<MTLBuffer> b1 = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    id<MTLBuffer> b2 = [dev newBufferWithLength:16384 options:MTLResourceStorageModePrivate];
    id<MTLBuffer> b3 = [dev newBufferWithLength:8192 options:MTLResourceStorageModeShared];
    CHECK(b1 && b2 && b3, "T1: buffer creation failed");

    [rs addAllocation:b1];
    CHECK(rs.allocationCount == 1u, "T1: uncommitted add should reflect in allocationCount");
    CHECK([rs containsAllocation:b1], "T1: containsAllocation should include uncommitted");
    CHECK(rs.allocatedSize == 0ull, "T1: allocatedSize MUST remain 0 before commit");

    id<MTLAllocation> batch[2] = { b2, b3 };
    [rs addAllocations:batch count:2];
    CHECK(rs.allocationCount == 3u && rs.allAllocations.count == 3u, "T1: batch add count mismatch");
    CHECK(rs.allocatedSize == 0ull, "T1: allocatedSize still 0 before commit");

    [rs commit];
    const uint64_t expected3 = b1.allocatedSize + b2.allocatedSize + b3.allocatedSize;
    CHECK(expected3 >= 4096u + 16384u + 8192u, "T1: unexpected buffer allocatedSize");
    CHECK(rs.allocatedSize == expected3, "T1: committed allocatedSize=%llu != expected=%llu",
          (unsigned long long)rs.allocatedSize, (unsigned long long)expected3);

    [rs requestResidency];
    [rs removeAllocation:b2];
    CHECK(rs.allocationCount == 2u && ![rs containsAllocation:b2], "T1: uncommitted remove not reflected");
    CHECK(rs.allocatedSize == expected3, "T1: allocatedSize MUST stay at last commit until next commit");
    [rs commit];
    CHECK(rs.allocatedSize == b1.allocatedSize + b3.allocatedSize,
          "T1: post-remove commit allocatedSize mismatch");

    [rs removeAllAllocations];
    CHECK(rs.allocationCount == 0u, "T1: removeAllAllocations count != 0");
    [rs commit];
    CHECK(rs.allocatedSize == 0ull, "T1: post-clear commit allocatedSize != 0");
    [rs endResidency];

    printf("  [PASS] T1: MTLResidencySet uncommitted/committed semantics & allocatedSize=%llu\n",
           (unsigned long long)expected3);
    return true;
}

static bool run_t2_residency_gpu_lifetime(id<MTLDevice> dev, id<MTLComputePipelineState> ptrPso) {
    id<MTLCommandQueue> q = [dev newCommandQueue];
    CHECK(q != nil, "T2: newCommandQueue failed");

    MTLResidencySetDescriptor *desc = [[MTLResidencySetDescriptor alloc] init];
    desc.label = @"M16.T2.Bindless";
    NSError *err = nil;
    id<MTLResidencySet> rs = [dev newResidencySetWithDescriptor:desc error:&err];
    CHECK(rs != nil && err == nil, "T2: residency set creation failed");

    constexpr uint32_t kCount = 256u;
    uint64_t srcVa = 0ull;
    __weak id<MTLBuffer> weakSrc = nil;

    id<MTLBuffer> outBuf = [dev newBufferWithLength:kCount * sizeof(uint32_t)
                                            options:MTLResourceStorageModeShared];
    CHECK(outBuf != nil, "T2: outBuf alloc failed");

    @autoreleasepool {
        id<MTLBuffer> srcBuf = [dev newBufferWithLength:kCount * sizeof(uint32_t)
                                                options:MTLResourceStorageModeShared];
        CHECK(srcBuf != nil, "T2: srcBuf alloc failed");
        weakSrc = srcBuf;
        srcVa = srcBuf.gpuAddress;
        CHECK(srcVa != 0ull, "T2: srcBuf gpuAddress == 0");
        uint32_t *p = static_cast<uint32_t *>(srcBuf.contents);
        for (uint32_t i = 0; i < kCount; ++i) p[i] = 0x13570000u + i;

        [rs addAllocation:srcBuf];
        [rs commit];
        [q addResidencySet:rs];

        id<MTLCommandBuffer> cb = [q commandBuffer];
        [cb useResidencySet:rs];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        struct { uint64_t va; uint32_t count; uint32_t pad; } args = { srcVa, kCount, 0u };
        [enc setComputePipelineState:ptrPso];
        [enc setBytes:&args length:sizeof(args) atIndex:0];
        [enc setBuffer:outBuf offset:0 atIndex:1];
        [enc dispatchThreads:MTLSizeMake(kCount, 1, 1)
       threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [enc endEncoding];
        [cb commit];

        /* Drop srcBuf from residency set & queue BEFORE GPU finishes: CB must keep committed snapshot alive! */
        [rs removeAllAllocations];
        [rs commit];
        [q removeResidencySet:rs];
        srcBuf = nil;

        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "T2: GPU CB failed");
    }

    CHECK(weakSrc == nil, "T2: srcBuf leaked after CB completion and residency removal");
    const uint32_t *out = static_cast<const uint32_t *>(outBuf.contents);
    for (uint32_t i = 0; i < kCount; ++i) {
        const uint32_t exp = (0x13570000u + i) ^ 0xA5A55A5Au;
        CHECK(out[i] == exp, "T2: mismatch at %u got 0x%08x exp 0x%08x", i, out[i], exp);
    }
    printf("  [PASS] T2: ResidencySet GPU bindless execution + CB retention + deterministic release (256/256)\n");
    return true;
}

static bool run_t3_io_bytes_and_buffers(id<MTLDevice> dev,
                                        id<MTLComputePipelineState> copyPso,
                                        NSURL *fileURL,
                                        const std::vector<uint8_t> &fileData) {
    NSError *err = nil;
    id<MTLIOFileHandle> fh = [dev newIOFileHandleWithURL:fileURL error:&err];
    CHECK(fh != nil && err == nil, "T3: newIOFileHandleWithURL failed: %s",
          err ? err.localizedDescription.UTF8String : "nil");
    fh.label = @"M16.T3.RawFile";
    CHECK([fh.label isEqualToString:@"M16.T3.RawFile"], "T3: file handle label mismatch");

    MTLIOCommandQueueDescriptor *qd = [[MTLIOCommandQueueDescriptor alloc] init];
    qd.type = MTLIOCommandQueueTypeSerial;
    qd.priority = MTLIOPriorityHigh;
    qd.maxCommandBufferCount = 16;
    qd.maxCommandsInFlight = 8;
    id<MTLIOCommandQueue> ioq = [dev newIOCommandQueueWithDescriptor:qd error:&err];
    CHECK(ioq != nil && err == nil, "T3: newIOCommandQueueWithDescriptor failed");
    ioq.label = @"M16.T3.SerialIOQ";

    constexpr size_t kChunk = 16384u;
    std::vector<uint8_t> hostDst(kChunk, 0u);
    id<MTLBuffer> sharedBuf = [dev newBufferWithLength:kChunk + 512u options:MTLResourceStorageModeShared];
    id<MTLBuffer> privBuf   = [dev newBufferWithLength:kChunk + 256u options:MTLResourceStorageModePrivate];
    id<MTLBuffer> readback  = [dev newBufferWithLength:kChunk        options:MTLResourceStorageModeShared];
    CHECK(sharedBuf && privBuf && readback, "T3: buffer allocation failed");

    id<MTLIOCommandBuffer> iocb = [ioq commandBuffer];
    iocb.label = @"M16.T3.LoadCB";
    [iocb enqueue];
    [iocb loadBytes:hostDst.data() size:kChunk sourceHandle:fh sourceHandleOffset:128u];
    [iocb loadBuffer:sharedBuf offset:512u size:kChunk sourceHandle:fh sourceHandleOffset:4096u];
    [iocb addBarrier];
    [iocb loadBuffer:privBuf offset:256u size:kChunk sourceHandle:fh sourceHandleOffset:8192u];
    [iocb commit];
    [iocb waitUntilCompleted];
    CHECK(iocb.status == MTLIOStatusComplete && iocb.error == nil,
          "T3: IO CB failed status=%ld err=%s", (long)iocb.status,
          iocb.error ? iocb.error.localizedDescription.UTF8String : "nil");

    CHECK(memcmp(hostDst.data(), fileData.data() + 128u, kChunk) == 0, "T3: loadBytes mismatch");
    CHECK(memcmp(static_cast<const uint8_t *>(sharedBuf.contents) + 512u,
                 fileData.data() + 4096u, kChunk) == 0, "T3: Shared loadBuffer mismatch");

    /* Verify Private buffer via real GPU compute copy */
    id<MTLCommandQueue> gq = [dev newCommandQueue];
    id<MTLCommandBuffer> gcb = [gq commandBuffer];
    id<MTLComputeCommandEncoder> enc = [gcb computeCommandEncoder];
    uint32_t nWords = static_cast<uint32_t>(kChunk / 4u);
    [enc setComputePipelineState:copyPso];
    [enc setBuffer:privBuf offset:256u atIndex:0];
    [enc setBuffer:readback offset:0u atIndex:1];
    [enc setBytes:&nWords length:sizeof(nWords) atIndex:2];
    [enc dispatchThreads:MTLSizeMake(nWords, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [enc endEncoding];
    [gcb commit];
    [gcb waitUntilCompleted];
    CHECK(gcb.status == MTLCommandBufferStatusCompleted, "T3: GPU verify CB failed");
    CHECK(memcmp(readback.contents, fileData.data() + 8192u, kChunk) == 0,
          "T3: Private loadBuffer GPU readback mismatch");

    printf("  [PASS] T3: MTLIO loadBytes + Shared loadBuffer + Private loadBuffer GPU blit (3x16 KiB bit-exact)\n");
    return true;
}

static bool run_t4_io_textures(id<MTLDevice> dev,
                               id<MTLComputePipelineState> dump2dPso,
                               id<MTLComputePipelineState> dump3dPso,
                               NSURL *fileURL,
                               const std::vector<uint8_t> &fileData) {
    NSError *err = nil;
    id<MTLIOFileHandle> fh = [dev newIOFileHandleWithURL:fileURL error:&err];
    MTLIOCommandQueueDescriptor *qd = [[MTLIOCommandQueueDescriptor alloc] init];
    qd.type = MTLIOCommandQueueTypeConcurrent;
    qd.priority = MTLIOPriorityNormal;
    id<MTLIOCommandQueue> ioq = [dev newIOCommandQueueWithDescriptor:qd error:&err];
    CHECK(fh && ioq, "T4: IO setup failed");

    /* 2D Private RGBA8Uint texture (64x32) with padded sourceBytesPerRow = 320 (> 256) */
    constexpr uint32_t W2 = 64u, H2 = 32u, BPR2 = 320u, OFF2 = 1024u;
    MTLTextureDescriptor *td2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Uint
                                                                                   width:W2
                                                                                  height:H2
                                                                               mipmapped:NO];
    td2.storageMode = MTLStorageModePrivate;
    td2.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> tex2d = [dev newTextureWithDescriptor:td2];

    /* 3D Private RGBA8Uint texture (16x8x4), tight bpr=64, bpi=512 */
    constexpr uint32_t W3 = 16u, H3 = 8u, D3 = 4u, BPR3 = W3 * 4u, BPI3 = BPR3 * H3, OFF3 = 16384u;
    MTLTextureDescriptor *td3 = [[MTLTextureDescriptor alloc] init];
    td3.textureType = MTLTextureType3D;
    td3.pixelFormat = MTLPixelFormatRGBA8Uint;
    td3.width = W3; td3.height = H3; td3.depth = D3;
    td3.storageMode = MTLStorageModePrivate;
    td3.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> tex3d = [dev newTextureWithDescriptor:td3];
    CHECK(tex2d && tex3d, "T4: private texture creation failed");

    id<MTLIOCommandBuffer> cb2 = [ioq commandBuffer];
    [cb2 loadTexture:tex2d slice:0 level:0 size:MTLSizeMake(W2, H2, 1)
   sourceBytesPerRow:BPR2 sourceBytesPerImage:0
   destinationOrigin:MTLOriginMake(0, 0, 0)
        sourceHandle:fh sourceHandleOffset:OFF2];
    [cb2 commit];

    id<MTLIOCommandBuffer> cb3 = [ioq commandBuffer];
    [cb3 loadTexture:tex3d slice:0 level:0 size:MTLSizeMake(W3, H3, D3)
   sourceBytesPerRow:BPR3 sourceBytesPerImage:BPI3
   destinationOrigin:MTLOriginMake(0, 0, 0)
        sourceHandle:fh sourceHandleOffset:OFF3];
    [cb3 commit];

    [cb2 waitUntilCompleted];
    [cb3 waitUntilCompleted];
    CHECK(cb2.status == MTLIOStatusComplete && cb3.status == MTLIOStatusComplete,
          "T4: loadTexture IO failed (%ld / %ld)", (long)cb2.status, (long)cb3.status);

    /* Dump both Private textures via GPU compute and verify every pixel bit-exact */
    id<MTLBuffer> out2 = [dev newBufferWithLength:W2 * H2 * 4u options:MTLResourceStorageModeShared];
    id<MTLBuffer> out3 = [dev newBufferWithLength:W3 * H3 * D3 * 4u options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> gq = [dev newCommandQueue];
    id<MTLCommandBuffer> gcb = [gq commandBuffer];
    id<MTLComputeCommandEncoder> enc = [gcb computeCommandEncoder];
    [enc setComputePipelineState:dump2dPso];
    [enc setTexture:tex2d atIndex:0];
    [enc setBuffer:out2 offset:0 atIndex:0];
    [enc dispatchThreads:MTLSizeMake(W2, H2, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [enc setComputePipelineState:dump3dPso];
    [enc setTexture:tex3d atIndex:0];
    [enc setBuffer:out3 offset:0 atIndex:0];
    [enc dispatchThreads:MTLSizeMake(W3, H3, D3) threadsPerThreadgroup:MTLSizeMake(4, 4, 2)];
    [enc endEncoding];
    [gcb commit];
    [gcb waitUntilCompleted];
    CHECK(gcb.status == MTLCommandBufferStatusCompleted, "T4: GPU dump CB failed");

    const uint8_t *p2 = static_cast<const uint8_t *>(out2.contents);
    for (uint32_t y = 0; y < H2; ++y) {
        CHECK(memcmp(p2 + y * W2 * 4u, fileData.data() + OFF2 + y * BPR2, W2 * 4u) == 0,
              "T4: 2D Private texture row %u mismatch", y);
    }
    const uint8_t *p3 = static_cast<const uint8_t *>(out3.contents);
    CHECK(memcmp(p3, fileData.data() + OFF3, W3 * H3 * D3 * 4u) == 0,
          "T4: 3D Private texture mismatch");

    printf("  [PASS] T4: MTLIO loadTexture Private 2D (64x32 padded BPR) + Private 3D (16x8x4) GPU bit-exact\n");
    return true;
}

static bool run_t5_events_status_cancel(id<MTLDevice> dev,
                                        id<MTLComputePipelineState> copyPso,
                                        NSURL *fileURL,
                                        const std::vector<uint8_t> &fileData) {
    NSError *err = nil;
    id<MTLIOFileHandle> fh = [dev newIOFileHandleWithURL:fileURL error:&err];
    MTLIOCommandQueueDescriptor *qd = [[MTLIOCommandQueueDescriptor alloc] init];
    qd.type = MTLIOCommandQueueTypeConcurrent;
    id<MTLIOCommandQueue> ioq = [dev newIOCommandQueueWithDescriptor:qd error:&err];
    id<MTLCommandQueue> gq1 = [dev newCommandQueue];
    id<MTLCommandQueue> gq2 = [dev newCommandQueue];
    id<MTLSharedEvent> ev = [dev newSharedEvent];
    CHECK(fh && ioq && gq1 && gq2 && ev, "T5: setup failed");

    constexpr size_t kSize = 4096u;
    id<MTLBuffer> ioBuf = [dev newBufferWithLength:kSize options:MTLResourceStorageModeShared];
    id<MTLBuffer> gpuOut = [dev newBufferWithLength:kSize options:MTLResourceStorageModeShared];
    id<MTLBuffer> stShared = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
    id<MTLBuffer> stPriv   = [dev newBufferWithLength:16 options:MTLResourceStorageModePrivate];
    id<MTLBuffer> stPrivRb = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
    memset(stShared.contents, 0xCC, 16);

    std::atomic<int> handlerStatus{-1};
    std::atomic<int> *handlerStatusPtr = &handlerStatus;
    dispatch_semaphore_t handlerSem = dispatch_semaphore_create(0);

    /* Pipeline: GPU signals 1 -> IO waits for 1, loads buffer, writes status, signals 2 -> GPU waits for 2, copies ioBuf -> gpuOut */
    id<MTLIOCommandBuffer> iocb = [ioq commandBuffer];
    [iocb waitForEvent:ev value:1];
    [iocb loadBuffer:ioBuf offset:0 size:kSize sourceHandle:fh sourceHandleOffset:2048u];
    [iocb copyStatusToBuffer:stShared offset:8];
    [iocb copyStatusToBuffer:stPriv offset:0];
    [iocb signalEvent:ev value:2];
    [iocb addCompletedHandler:^(id<MTLIOCommandBuffer> cb) {
        handlerStatusPtr->store(static_cast<int>(cb.status));
        dispatch_semaphore_signal(handlerSem);
    }];
    [iocb commit];

    id<MTLCommandBuffer> gcb2 = [gq2 commandBuffer];
    [gcb2 encodeWaitForEvent:ev value:2];
    id<MTLComputeCommandEncoder> enc = [gcb2 computeCommandEncoder];
    uint32_t nWords = static_cast<uint32_t>(kSize / 4u);
    [enc setComputePipelineState:copyPso];
    [enc setBuffer:ioBuf offset:0 atIndex:0];
    [enc setBuffer:gpuOut offset:0 atIndex:1];
    [enc setBytes:&nWords length:sizeof(nWords) atIndex:2];
    [enc dispatchThreads:MTLSizeMake(nWords, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [enc endEncoding];
    [gcb2 commit];

    /* Kick off pipeline from independent GPU queue gq1 (true cross-queue GPU->IO->GPU handoff) */
    id<MTLCommandBuffer> gcb1 = [gq1 commandBuffer];
    [gcb1 encodeSignalEvent:ev value:1];
    [gcb1 commit];

    [gcb2 waitUntilCompleted];
    [iocb waitUntilCompleted];
    CHECK(dispatch_semaphore_wait(handlerSem, dispatch_time(DISPATCH_TIME_NOW, 5ll * NSEC_PER_SEC)) == 0,
          "T5: completedHandler did not fire");
    CHECK(handlerStatus.load() == MTLIOStatusComplete, "T5: handler status=%d", handlerStatus.load());
    CHECK(memcmp(gpuOut.contents, fileData.data() + 2048u, kSize) == 0,
          "T5: GPU->IO->GPU event handoff data mismatch");

    uint64_t shStatus = 0;
    memcpy(&shStatus, static_cast<const uint8_t *>(stShared.contents) + 8, 8);
    CHECK(shStatus == static_cast<uint64_t>(MTLIOStatusComplete),
          "T5: Shared copyStatusToBuffer=%llu != Complete", (unsigned long long)shStatus);

    /* Verify Private copyStatusToBuffer via GPU blit readback */
    id<MTLCommandBuffer> rbCb = [gq2 commandBuffer];
    id<MTLBlitCommandEncoder> blit = [rbCb blitCommandEncoder];
    [blit copyFromBuffer:stPriv sourceOffset:0 toBuffer:stPrivRb destinationOffset:0 size:8];
    [blit endEncoding];
    [rbCb commit];
    [rbCb waitUntilCompleted];
    uint64_t prStatus = 0;
    memcpy(&prStatus, stPrivRb.contents, 8);
    CHECK(prStatus == static_cast<uint64_t>(MTLIOStatusComplete),
          "T5: Private copyStatusToBuffer=%llu != Complete", (unsigned long long)prStatus);

    /* Test enqueueBarrier + tryCancel waking a blocked waitForEvent */
    [ioq enqueueBarrier];
    id<MTLSharedEvent> neverEv = [dev newSharedEvent];
    id<MTLIOCommandBuffer> cancelCb = [ioq commandBuffer];
    [cancelCb waitForEvent:neverEv value:99];
    [cancelCb loadBuffer:ioBuf offset:0 size:64 sourceHandle:fh sourceHandleOffset:0];
    [cancelCb commit];
    usleep(10000);
    [cancelCb tryCancel];
    [cancelCb waitUntilCompleted];
    CHECK(cancelCb.status == MTLIOStatusCancelled, "T5: tryCancel status=%ld != Cancelled",
          (long)cancelCb.status);

    printf("  [PASS] T5: GPU<->IO MTLSharedEvent handoff + Shared/Private copyStatusToBuffer + tryCancel\n");
    return true;
}

static bool run_t6_scratch_allocator_and_errors(id<MTLDevice> dev, NSURL *fileURL) {
    /* 1. Invalid URL error */
    NSError *err = nil;
    id<MTLIOFileHandle> badFh = [dev newIOFileHandleWithURL:[NSURL fileURLWithPath:@"/tmp/ninpia_m16_does_not_exist_99999.bin"]
                                                      error:&err];
    CHECK(badFh == nil && err != nil && [err.domain isEqualToString:MTLIOErrorDomain],
          "T6: missing file should return nil + MTLIOErrorDomain NSError");

    /* 2. Custom scratchBufferAllocator: success + nil-return cancellation */
    NinpiaTestScratchAllocator *alloc = [[NinpiaTestScratchAllocator alloc] initWithDevice:dev];
    MTLIOCommandQueueDescriptor *qd = [[MTLIOCommandQueueDescriptor alloc] init];
    qd.type = MTLIOCommandQueueTypeSerial;
    qd.scratchBufferAllocator = alloc;
    err = nil;
    id<MTLIOCommandQueue> ioq = [dev newIOCommandQueueWithDescriptor:qd error:&err];
    id<MTLIOFileHandle> fh = [dev newIOFileHandleWithURL:fileURL error:&err];
    id<MTLBuffer> privBuf = [dev newBufferWithLength:4096 options:MTLResourceStorageModePrivate];
    CHECK(ioq && fh && privBuf, "T6: setup failed");

    id<MTLIOCommandBuffer> cbOk = [ioq commandBuffer];
    [cbOk loadBuffer:privBuf offset:0 size:4096 sourceHandle:fh sourceHandleOffset:0];
    [cbOk commit];
    [cbOk waitUntilCompleted];
    CHECK(cbOk.status == MTLIOStatusComplete && alloc->_allocCount.load() >= 1,
          "T6: custom scratch allocator not invoked (status=%ld count=%d)",
          (long)cbOk.status, alloc->_allocCount.load());

    alloc->_returnNil = YES;
    id<MTLIOCommandBuffer> cbNil = [ioq commandBuffer];
    [cbNil loadBuffer:privBuf offset:0 size:4096 sourceHandle:fh sourceHandleOffset:0];
    [cbNil commit];
    [cbNil waitUntilCompleted];
    CHECK(cbNil.status == MTLIOStatusCancelled,
          "T6: nil scratch buffer MUST cancel IO CB (got status=%ld)", (long)cbNil.status);

    /* 3. Out-of-bounds read produces MTLIOStatusError + NSError */
    alloc->_returnNil = NO;
    id<MTLIOCommandBuffer> cbErr = [ioq commandBuffer];
    [cbErr loadBuffer:privBuf offset:0 size:4096 sourceHandle:fh sourceHandleOffset:1024u * 1024u];
    [cbErr commit];
    [cbErr waitUntilCompleted];
    CHECK(cbErr.status == MTLIOStatusError && cbErr.error != nil,
          "T6: OOB file read should fail with MTLIOStatusError");

    printf("  [PASS] T6: Custom MTLIOScratchBufferAllocator (ok + nil-cancel) & MTLIOErrorDomain error paths\n");
    return true;
}

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = "build/NinpiaNativeMTLDriver.bundle";
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--bundle") == 0 && i + 1 < argc) {
                bundlePath = argv[++i];
            } else if (argv[i][0] != '-') {
                bundlePath = argv[i];
            }
        }

        const long killsBefore = parse_hang_kills(read_sysctl_str("debug.ninpia_hang_stat"));
        id<MTLDevice> dev = load_staged_device(bundlePath);
        if (!dev) {
            fprintf(stderr, "[FAIL] Could not load staged Metal device from %s\n", bundlePath);
            return 1;
        }
        printf("=== M16 Metal 3.2 MTLResidencySet & Metal 3 MTLIOCommandQueue (%s) ===\n",
               dev.name.UTF8String);

        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kM16Shaders options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] shader compile failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }
        id<MTLComputePipelineState> ptrPso =
            [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"m16_read_ptr_xor"] error:&err];
        id<MTLComputePipelineState> copyPso =
            [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"m16_copy_u32"] error:&err];
        id<MTLComputePipelineState> dump2dPso =
            [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"m16_dump_tex2d"] error:&err];
        id<MTLComputePipelineState> dump3dPso =
            [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"m16_dump_tex3d"] error:&err];
        if (!ptrPso || !copyPso || !dump2dPso || !dump3dPso) {
            fprintf(stderr, "[FAIL] compute PSO creation failed\n");
            return 1;
        }

        /* Create deterministic 64 KiB test fixture file in /tmp */
        constexpr size_t kFileSize = 65536u;
        std::vector<uint8_t> fileData(kFileSize);
        uint32_t rng = 0x51A7F00Du;
        for (size_t i = 0; i < kFileSize; ++i) {
            rng = rng * 1664525u + 1013904223u;
            fileData[i] = static_cast<uint8_t>((rng >> 16) ^ (i & 0xFFu));
        }
        char tmpl[] = "/tmp/ninpia_m16_io_XXXXXX";
        int fd = mkstemp(tmpl);
        if (fd < 0) {
            fprintf(stderr, "[FAIL] mkstemp failed\n");
            return 1;
        }
        const ssize_t written = write(fd, fileData.data(), fileData.size());
        close(fd);
        if (written != static_cast<ssize_t>(fileData.size())) {
            unlink(tmpl);
            fprintf(stderr, "[FAIL] fixture write failed\n");
            return 1;
        }
        NSURL *fileURL = [NSURL fileURLWithPath:[NSString stringWithUTF8String:tmpl]];

        bool ok = true;
        ok = ok && run_t1_residency_set_semantics(dev);
        ok = ok && run_t2_residency_gpu_lifetime(dev, ptrPso);
        ok = ok && run_t3_io_bytes_and_buffers(dev, copyPso, fileURL, fileData);
        ok = ok && run_t4_io_textures(dev, dump2dPso, dump3dPso, fileURL, fileData);
        ok = ok && run_t5_events_status_cancel(dev, copyPso, fileURL, fileData);
        ok = ok && run_t6_scratch_allocator_and_errors(dev, fileURL);

        unlink(tmpl);

        const long killsAfter = parse_hang_kills(read_sysctl_str("debug.ninpia_hang_stat"));
        const uint32_t faultSt = parse_gcfault_status(read_sysctl_str("debug.ninpia_gcfault_stat"));
        if (killsBefore >= 0 && killsAfter > killsBefore) {
            fprintf(stderr, "[FAIL] GPU hang kills increased: %ld -> %ld\n", killsBefore, killsAfter);
            ok = false;
        }
        if (faultSt != 0u) {
            fprintf(stderr, "[FAIL] GFXHUB fault status non-zero: 0x%08x\n", faultSt);
            ok = false;
        }

        if (!ok) return 1;
        printf("PASS: test_m16_metal32_residency_io (6/6 tests PASS, kills=%ld, fault=0x%08x)\n",
               (killsBefore >= 0 && killsAfter >= 0) ? (killsAfter - killsBefore) : 0L, faultSt);
        return 0;
    }
}
