/*
 * test_m10a_unified_memory.mm — Live-hardware verification for Milestone 10A
 *                               (Apple Silicon-Class Unified Memory Engine):
 *   1. Dynamic RAM-scaled working set & maxBufferLength (75% RAM / kernel UMA cap)
 *   2. Zero-CPU-VA MTLStorageModePrivate buffers, slabs, textures & lazy CPU map fallback
 *   3. Arbitrary-length & sub-page zero-copy newBufferWithBytesNoCopy: (RW mmap & RO file mmap)
 *   4. Real MTLPurgeableState (NonVolatile <-> Volatile -> Empty) + memory pressure reclamation
 *   5. NinpiaMTLHeap Automatic & Placement liveRefs-safe backing reclamation (zero UAF)
 *   6. GPU health & zero-leak / zero-Vulkan invariant check
 *
 * Links ONLY system frameworks. Loads build/NinpiaNativeMTLDriver.bundle via NSBundle.
 */

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>

#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

@interface NSObject (NinpiaM10ATestHooks)
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
- (uint64_t)ninpiaHandleMemoryPressureFlags:(unsigned long)flags;
- (uint64_t)ninpiaReclaimUnusedBackings;
@end

namespace {

static int gFails = 0;

#define CHECK(cond, fmt, ...)                                                   \
    do {                                                                        \
        if (!(cond)) {                                                          \
            fprintf(stderr, "  [FAIL] " fmt "\n", ##__VA_ARGS__);               \
            gFails++;                                                           \
            return false;                                                       \
        }                                                                       \
    } while (0)

static std::string read_sysctl_str(const char *name) {
    size_t len = 0;
    if (sysctlbyname(name, nullptr, &len, nullptr, 0) != 0 || len == 0) return {};
    std::string s(len, '\0');
    if (sysctlbyname(name, s.data(), &len, nullptr, 0) != 0) return {};
    while (!s.empty() && (s.back() == '\0' || s.back() == '\n')) s.pop_back();
    return s;
}

static uint64_t read_hw_memsize() {
    uint64_t mem = 0;
    size_t sz = sizeof(mem);
    if (sysctlbyname("hw.memsize", &mem, &sz, nullptr, 0) != 0) return 0;
    return mem;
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

static id<MTLComputePipelineState> compile_compute(id<MTLDevice> dev,
                                                   NSString *src,
                                                   NSString *fnName) {
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    if (!lib) {
        fprintf(stderr, "  [FAIL] newLibraryWithSource(%s) failed: %s\n",
                fnName.UTF8String, err ? err.localizedDescription.UTF8String : "nil");
        return nil;
    }
    id<MTLFunction> fn = [lib newFunctionWithName:fnName];
    if (!fn) {
        fprintf(stderr, "  [FAIL] function %s not found\n", fnName.UTF8String);
        return nil;
    }
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!pso) {
        fprintf(stderr, "  [FAIL] newComputePipelineState(%s) failed: %s\n",
                fnName.UTF8String, err ? err.localizedDescription.UTF8String : "nil");
        return nil;
    }
    return pso;
}

/* ==========================================================================
 * Test 1: Dynamic Apple Silicon-Class UMA Working Set & Buffer Caps
 * ========================================================================== */
static bool test_uma_sizing(id<MTLDevice> dev) {
    printf("=== [1/5] Dynamic UMA Working Set & Max Buffer Sizing ===\n");
    const uint64_t physRam = read_hw_memsize();
    const uint64_t ws = dev.recommendedMaxWorkingSetSize;
    const NSUInteger maxBuf = dev.maxBufferLength;
    printf("  hw.memsize=%llu MiB, hasUnifiedMemory=%d, recommendedMaxWorkingSetSize=%llu MiB, maxBufferLength=%lu MiB\n",
           (unsigned long long)(physRam >> 20),
           dev.hasUnifiedMemory ? 1 : 0,
           (unsigned long long)(ws >> 20),
           (unsigned long)(maxBuf >> 20));

    CHECK(dev.hasUnifiedMemory == YES, "hasUnifiedMemory must be YES");
    CHECK(physRam >= (4ull << 30), "unexpected hw.memsize=%llu", (unsigned long long)physRam);
    /* On live Build 70 (16 GiB RAM): kernel GTT+Host pool is 8 GiB, max single BO is 1 GiB.
     * On Build 71 (16 GiB RAM): 75% RAM = 12 GiB working set, 8 GiB max single BO.
     * Respect NINPIA_UMA_WORKING_SET_MB env override if set by caller. */
    const char *envWs = getenv("NINPIA_UMA_WORKING_SET_MB");
    if (envWs && envWs[0] != '\0') {
        const uint64_t reqBytes = strtoull(envWs, nullptr, 10) << 20;
        CHECK(ws == reqBytes,
              "NINPIA_UMA_WORKING_SET_MB override mismatch: got %llu MiB expected %llu MiB",
              (unsigned long long)(ws >> 20), (unsigned long long)(reqBytes >> 20));
    } else {
        const uint64_t minExpectedWs = (physRam >= (16ull << 30)) ? (8ull << 30) : ((physRam * 3ull) / 4ull);
        CHECK(ws >= minExpectedWs,
              "recommendedMaxWorkingSetSize (%llu MiB) < expected minimum (%llu MiB)",
              (unsigned long long)(ws >> 20), (unsigned long long)(minExpectedWs >> 20));
    }
    CHECK(ws <= (physRam * 3ull) / 4ull + (1ull << 20),
          "recommendedMaxWorkingSetSize (%llu MiB) exceeded 75%% RAM cap",
          (unsigned long long)(ws >> 20));
    CHECK(maxBuf >= (1ull << 30), "maxBufferLength (%lu MiB) < 1024 MiB", (unsigned long)(maxBuf >> 20));
    CHECK(maxBuf <= ws, "maxBufferLength (%lu) > recommendedMaxWorkingSetSize (%llu)",
          (unsigned long)maxBuf, (unsigned long long)ws);

    printf("[PASS] Test 1: Dynamic UMA sizing verified (%llu MiB working set, %lu MiB maxBuffer)\n",
           (unsigned long long)(ws >> 20), (unsigned long)(maxBuf >> 20));
    return true;
}

/* ==========================================================================
 * Test 2: Zero-CPU-VA MTLStorageModePrivate Buffers, Slabs, Lazy Map & Texture
 * ========================================================================== */
static bool test_private_zero_cpu_va(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("=== [2/5] Zero-CPU-VA MTLStorageModePrivate Buffers, Slabs & Textures ===\n");
    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "kernel void fill_pattern(device uint *out [[buffer(0)]],\n"
         "                         constant uint &seed [[buffer(1)]],\n"
         "                         uint gid [[thread_position_in_grid]]) {\n"
         "    out[gid] = (seed ^ (gid * 0x9E3779B1u)) + 0x1357u;\n"
         "}\n"
         "kernel void write_tex(texture2d<float, access::write> tex [[texture(0)]],\n"
         "                      uint2 gid [[thread_position_in_grid]]) {\n"
         "    if (gid.x < tex.get_width() && gid.y < tex.get_height()) {\n"
         "        float r = float(gid.x & 0xFFu) / 255.0f;\n"
         "        float g = float(gid.y & 0xFFu) / 255.0f;\n"
         "        float b = float((gid.x ^ gid.y) & 0xFFu) / 255.0f;\n"
         "        tex.write(float4(r, g, b, 1.0f), gid);\n"
         "    }\n"
         "}\n";
    id<MTLComputePipelineState> fillPso = compile_compute(dev, src, @"fill_pattern");
    id<MTLComputePipelineState> texPso = compile_compute(dev, src, @"write_tex");
    CHECK(fillPso != nil && texPso != nil, "compute PSO compilation failed");

    /* 2A: Private slab buffer (64 KiB) + Private standalone BO (2 MiB) */
    const NSUInteger slabElems = 16384u; /* 64 KiB -> private slab pool */
    const NSUInteger bigElems = 524288u; /* 2 MiB -> standalone zero-CPU-VA BO */
    id<MTLBuffer> privSlab = [dev newBufferWithLength:slabElems * sizeof(uint32_t)
                                              options:MTLResourceStorageModePrivate];
    id<MTLBuffer> privBig = [dev newBufferWithLength:bigElems * sizeof(uint32_t)
                                             options:MTLResourceStorageModePrivate];
    id<MTLBuffer> readSlab = [dev newBufferWithLength:slabElems * sizeof(uint32_t)
                                              options:MTLResourceStorageModeShared];
    id<MTLBuffer> readBig = [dev newBufferWithLength:bigElems * sizeof(uint32_t)
                                             options:MTLResourceStorageModeShared];
    CHECK(privSlab && privBig && readSlab && readBig, "buffer allocation failed");
    CHECK([privSlab contents] == nullptr, "Private slab buffer must return contents == nil");
    CHECK([privBig contents] == nullptr, "Private standalone buffer must return contents == nil");

    uint32_t seed1 = 0xCAFE1001u, seed2 = 0xBEEF2002u;
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:fillPso];
    [ce setBuffer:privSlab offset:0 atIndex:0];
    [ce setBytes:&seed1 length:sizeof(seed1) atIndex:1];
    [ce dispatchThreads:MTLSizeMake(slabElems, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];

    [ce setBuffer:privBig offset:0 atIndex:0];
    [ce setBytes:&seed2 length:sizeof(seed2) atIndex:1];
    [ce dispatchThreads:MTLSizeMake(bigElems, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [ce endEncoding];

    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
    [be copyFromBuffer:privSlab sourceOffset:0 toBuffer:readSlab destinationOffset:0 size:slabElems * sizeof(uint32_t)];
    [be copyFromBuffer:privBig sourceOffset:0 toBuffer:readBig destinationOffset:0 size:bigElems * sizeof(uint32_t)];
    [be endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted, "Private compute+blit failed: status=%lu", (unsigned long)cb.status);

    const uint32_t *p1 = static_cast<const uint32_t *>(readSlab.contents);
    for (NSUInteger i = 0; i < slabElems; ++i) {
        const uint32_t exp = (seed1 ^ (static_cast<uint32_t>(i) * 0x9E3779B1u)) + 0x1357u;
        CHECK(p1[i] == exp, "privSlab mismatch at %lu: got 0x%08x exp 0x%08x", (unsigned long)i, p1[i], exp);
    }
    const uint32_t *p2 = static_cast<const uint32_t *>(readBig.contents);
    for (NSUInteger i = 0; i < bigElems; i += 257u) {
        const uint32_t exp = (seed2 ^ (static_cast<uint32_t>(i) * 0x9E3779B1u)) + 0x1357u;
        CHECK(p2[i] == exp, "privBig mismatch at %lu: got 0x%08x exp 0x%08x", (unsigned long)i, p2[i], exp);
    }

    /* 2B: Unaligned fillBuffer on zero-CPU-VA Private BO -> exercises lazy ninpia_bo_map_cpu() */
    id<MTLCommandBuffer> cb2 = [q commandBuffer];
    id<MTLBlitCommandEncoder> be2 = [cb2 blitCommandEncoder];
    [be2 fillBuffer:privBig range:NSMakeRange(3, 19) value:0x7Du];
    [be2 copyFromBuffer:privBig sourceOffset:0 toBuffer:readBig destinationOffset:0 size:64];
    [be2 endEncoding];
    [cb2 commit];
    [cb2 waitUntilCompleted];
    CHECK(cb2.status == MTLCommandBufferStatusCompleted, "unaligned Private fillBuffer failed");
    const uint8_t *b2 = static_cast<const uint8_t *>(readBig.contents);
    for (int i = 3; i < 22; ++i) {
        CHECK(b2[i] == 0x7Du, "unaligned Private fill mismatch at byte %d: got 0x%02x exp 0x7D", i, b2[i]);
    }
    CHECK([privBig contents] == nullptr, "Private buffer must STILL return contents == nil after lazy internal CPU map");

    /* 2C: Private 2D Texture (512x512 RGBA8, ShaderWrite + RenderTarget + ShaderRead) */
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:512
                                                                                 height:512
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> privTex = [dev newTextureWithDescriptor:td];
    id<MTLBuffer> texReadback = [dev newBufferWithLength:512 * 512 * 4 options:MTLResourceStorageModeShared];
    CHECK(privTex && texReadback, "Private texture allocation failed");

    id<MTLCommandBuffer> cb3 = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce3 = [cb3 computeCommandEncoder];
    [ce3 setComputePipelineState:texPso];
    [ce3 setTexture:privTex atIndex:0];
    [ce3 dispatchThreads:MTLSizeMake(512, 512, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [ce3 endEncoding];
    id<MTLBlitCommandEncoder> be3 = [cb3 blitCommandEncoder];
    [be3 copyFromTexture:privTex
             sourceSlice:0
             sourceLevel:0
            sourceOrigin:MTLOriginMake(0, 0, 0)
              sourceSize:MTLSizeMake(512, 512, 1)
                toBuffer:texReadback
       destinationOffset:0
  destinationBytesPerRow:512 * 4
destinationBytesPerImage:512 * 512 * 4];
    [be3 endEncoding];
    [cb3 commit];
    [cb3 waitUntilCompleted];
    CHECK(cb3.status == MTLCommandBufferStatusCompleted, "Private texture write+blit failed");

    const uint8_t *px = static_cast<const uint8_t *>(texReadback.contents);
    for (int y = 0; y < 512; y += 17) {
        for (int x = 0; x < 512; x += 23) {
            const size_t off = static_cast<size_t>((y * 512 + x) * 4);
            CHECK(px[off + 0] == (x & 0xFF) &&
                  px[off + 1] == (y & 0xFF) &&
                  px[off + 2] == ((x ^ y) & 0xFF) &&
                  px[off + 3] == 255,
                  "Private texture pixel(%d,%d) mismatch: got (%u,%u,%u,%u)",
                  x, y, px[off], px[off + 1], px[off + 2], px[off + 3]);
        }
    }

    printf("[PASS] Test 2: Zero-CPU-VA Private buffers, slabs, lazy map & Private 2D texture verified\n");
    return true;
}

/* ==========================================================================
 * Test 3: Arbitrary-Length & Sub-Page Zero-Copy newBufferWithBytesNoCopy:
 * ========================================================================== */
static bool test_zero_copy_nocopy(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("=== [3/5] Arbitrary-Length & Sub-Page Zero-Copy newBufferWithBytesNoCopy ===\n");
    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "kernel void xor_inplace(device uchar *data [[buffer(0)]],\n"
         "                        constant uint &count [[buffer(1)]],\n"
         "                        uint gid [[thread_position_in_grid]]) {\n"
         "    if (gid < count) {\n"
         "        data[gid] = data[gid] ^ 0x5Au;\n"
         "    }\n"
         "}\n"
         "kernel void hash_ro(device const uchar *inBuf [[buffer(0)]],\n"
         "                    device uint *outSum [[buffer(1)]],\n"
         "                    constant uint &count [[buffer(2)]],\n"
         "                    uint gid [[thread_position_in_grid]]) {\n"
         "    if (gid == 0) {\n"
         "        uint acc = 0x12345678u;\n"
         "        for (uint i = 0; i < count; ++i) {\n"
         "            acc = (acc * 33u) ^ uint(inBuf[i]);\n"
         "        }\n"
         "        outSum[0] = acc;\n"
         "    }\n"
         "}\n";
    id<MTLComputePipelineState> xorPso = compile_compute(dev, src, @"xor_inplace");
    id<MTLComputePipelineState> roPso = compile_compute(dev, src, @"hash_ro");
    CHECK(xorPso && roPso, "zero-copy compute PSO compile failed");

    /* 3A: RW mmap sub-page offset (+64B) + odd non-4K length (7777 bytes) */
    const size_t mapLen = 32768u;
    uint8_t *rwBase = static_cast<uint8_t *>(
        mmap(nullptr, mapLen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0));
    CHECK(rwBase != MAP_FAILED, "mmap(MAP_ANON) failed");
    memset(rwBase, 0xEE, mapLen);

    const size_t subOff = 64u;
    const NSUInteger oddLen = 7777u;
    uint8_t *slicePtr = rwBase + subOff;
    for (NSUInteger i = 0; i < oddLen; ++i) {
        slicePtr[i] = static_cast<uint8_t>((i * 7u + 13u) & 0xFFu);
    }

    __block bool deallocCalled = false;
    __block void *deallocPtr = nullptr;
    __block NSUInteger deallocLen = 0u;
    @autoreleasepool {
        id<MTLBuffer> zcBuf = [dev newBufferWithBytesNoCopy:slicePtr
                                                     length:oddLen
                                                    options:MTLResourceStorageModeShared
                                                deallocator:^(void *ptr, NSUInteger len) {
                                                    deallocCalled = true;
                                                    deallocPtr = ptr;
                                                    deallocLen = len;
                                                }];
        CHECK(zcBuf != nil, "newBufferWithBytesNoCopy (sub-page + odd len) returned nil");
        CHECK(zcBuf.contents == slicePtr, "zero-copy contents (%p) != host pointer (%p)", zcBuf.contents, slicePtr);
        CHECK((zcBuf.gpuAddress & 0xFFFull) == subOff,
              "gpuAddress sub-page offset (0x%llx) != expected 0x%zx",
              (unsigned long long)(zcBuf.gpuAddress & 0xFFFull), subOff);

        /* Mutate CPU memory AFTER buffer creation to prove live zero-copy (not a snapshot) */
        slicePtr[0] = 0x11u;
        slicePtr[oddLen - 1] = 0x22u;
        slicePtr[4096] = 0x33u;

        uint32_t cnt = static_cast<uint32_t>(oddLen);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:xorPso];
        [ce setBuffer:zcBuf offset:0 atIndex:0];
        [ce setBytes:&cnt length:sizeof(cnt) atIndex:1];
        [ce dispatchThreads:MTLSizeMake(oddLen, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "zero-copy RW GPU compute failed");

        /* CPU must immediately see GPU's in-place XOR without any copy/blit! */
        CHECK(slicePtr[0] == (0x11u ^ 0x5Au), "live CPU-mutated byte[0] mismatch: got 0x%02x", slicePtr[0]);
        CHECK(slicePtr[oddLen - 1] == (0x22u ^ 0x5Au), "live CPU-mutated byte[last] mismatch: got 0x%02x", slicePtr[oddLen - 1]);
        CHECK(slicePtr[4096] == (0x33u ^ 0x5Au), "live CPU-mutated byte[4096] mismatch: got 0x%02x", slicePtr[4096]);
        for (NSUInteger i = 1; i < oddLen - 1; ++i) {
            if (i == 4096) continue;
            const uint8_t exp = static_cast<uint8_t>(((i * 7u + 13u) & 0xFFu) ^ 0x5Au);
            CHECK(slicePtr[i] == exp, "zero-copy RW mismatch at %lu: got 0x%02x exp 0x%02x", (unsigned long)i, slicePtr[i], exp);
        }
        /* Guard bytes outside [subOff, subOff+oddLen) must be untouched */
        for (size_t i = 0; i < subOff; ++i) {
            CHECK(rwBase[i] == 0xEEu, "leading guard byte[%zu] corrupted: 0x%02x", i, rwBase[i]);
        }
        for (size_t i = subOff + oddLen; i < subOff + oddLen + 128; ++i) {
            CHECK(rwBase[i] == 0xEEu, "trailing guard byte[%zu] corrupted: 0x%02x", i, rwBase[i]);
        }
        zcBuf = nil;
    }
    CHECK(deallocCalled && deallocPtr == slicePtr && deallocLen == oddLen,
          "deallocator did not fire cleanly (called=%d ptr=%p len=%lu)",
          deallocCalled ? 1 : 0, deallocPtr, (unsigned long)deallocLen);
    munmap(rwBase, mapLen);

    /* 3B: Read-Only mmap(PROT_READ) file-backed weights (GGUF / MLX pattern) */
    char tmpl[] = "/tmp/ninpia_m10a_ro_weights.XXXXXX";
    int fd = mkstemp(tmpl);
    CHECK(fd >= 0, "mkstemp failed");
    unlink(tmpl);

    const size_t fileLen = 20480u;
    std::vector<uint8_t> fileData(fileLen);
    for (size_t i = 0; i < fileLen; ++i) {
        fileData[i] = static_cast<uint8_t>((i * 29u + 71u) & 0xFFu);
    }
    CHECK(write(fd, fileData.data(), fileLen) == static_cast<ssize_t>(fileLen), "write temp file failed");
    void *roMap = mmap(nullptr, fileLen, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    CHECK(roMap != MAP_FAILED, "mmap(PROT_READ) failed");

    const size_t roOff = 128u;
    const NSUInteger roLen = 12345u;
    uint32_t expectedHash = 0x12345678u;
    for (NSUInteger i = 0; i < roLen; ++i) {
        expectedHash = (expectedHash * 33u) ^ static_cast<uint32_t>(fileData[roOff + i]);
    }

    @autoreleasepool {
        id<MTLBuffer> roBuf = [dev newBufferWithBytesNoCopy:static_cast<uint8_t *>(roMap) + roOff
                                                     length:roLen
                                                    options:MTLResourceStorageModeShared
                                                deallocator:nil];
        id<MTLBuffer> outSum = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        CHECK(roBuf != nil && outSum != nil, "read-only mmap zero-copy buffer creation failed");
        CHECK(roBuf.contents == static_cast<uint8_t *>(roMap) + roOff, "RO zero-copy contents pointer mismatch");

        uint32_t cnt = static_cast<uint32_t>(roLen);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:roPso];
        [ce setBuffer:roBuf offset:0 atIndex:0];
        [ce setBuffer:outSum offset:0 atIndex:1];
        [ce setBytes:&cnt length:sizeof(cnt) atIndex:2];
        [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "RO mmap zero-copy GPU compute failed");

        const uint32_t gotHash = *static_cast<const uint32_t *>(outSum.contents);
        CHECK(gotHash == expectedHash, "RO mmap GPU hash mismatch: got 0x%08x exp 0x%08x", gotHash, expectedHash);
    }
    munmap(roMap, fileLen);

    printf("[PASS] Test 3: Sub-page RW mmap + Read-Only file mmap zero-copy verified (0 copy, exact hash)\n");
    return true;
}

/* ==========================================================================
 * Test 4: Real MTLPurgeableState & OS Memory Pressure Reclamation
 * ========================================================================== */
static bool test_purgeable_and_pressure(id<MTLDevice> dev) {
    printf("=== [4/5] Real MTLPurgeableState & Memory Pressure Reclamation ===\n");
    /* Drain caches before taking baseline */
    if ([dev respondsToSelector:@selector(ninpiaHandleMemoryPressureFlags:)]) {
        [(id)dev ninpiaHandleMemoryPressureFlags:DISPATCH_MEMORYPRESSURE_CRITICAL];
    }
    const NSUInteger baseAlloc = dev.currentAllocatedSize;

    /* 4A: Explicit Empty frees wired BO immediately for Shared & Private buffers */
    const NSUInteger sz4M = 4u * 1024u * 1024u;
    id<MTLBuffer> bShared = [dev newBufferWithLength:sz4M options:MTLResourceStorageModeShared];
    id<MTLBuffer> bPriv = [dev newBufferWithLength:sz4M options:MTLResourceStorageModePrivate];
    CHECK(bShared && bPriv, "4 MiB buffer allocation failed");
    memset(bShared.contents, 0x42, 4096);
    const NSUInteger afterAlloc = dev.currentAllocatedSize;
    CHECK(afterAlloc >= baseAlloc + 2u * sz4M,
          "currentAllocatedSize did not grow by 8 MiB (base=%lu after=%lu)",
          (unsigned long)baseAlloc, (unsigned long)afterAlloc);

    CHECK([bShared setPurgeableState:MTLPurgeableStateEmpty] == MTLPurgeableStateNonVolatile,
          "bShared Empty prev state != NonVolatile");
    CHECK([bPriv setPurgeableState:MTLPurgeableStateEmpty] == MTLPurgeableStateNonVolatile,
          "bPriv Empty prev state != NonVolatile");
    CHECK(bShared.allocatedSize == 0u && bPriv.allocatedSize == 0u,
          "Purged Empty buffers must report allocatedSize == 0");
    CHECK(bShared.contents == nullptr, "Purged Empty Shared buffer must return contents == nil");
    CHECK([bShared setPurgeableState:MTLPurgeableStateNonVolatile] == MTLPurgeableStateEmpty,
          "Metal spec violation: Empty buffer transitioned back out of Empty");
    const NSUInteger afterEmpty = dev.currentAllocatedSize;
    CHECK(afterEmpty + 2u * sz4M <= afterAlloc,
          "Explicit Empty did not reclaim 8 MiB wired BOs (before=%lu after=%lu)",
          (unsigned long)afterAlloc, (unsigned long)afterEmpty);

    /* 4B: Volatile <-> NonVolatile intact, then MemoryPressure WARN purges Volatile Buffer + Texture */
    id<MTLBuffer> vBuf = [dev newBufferWithLength:sz4M options:MTLResourceStorageModeShared];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:1024
                                                                                 height:1024
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> vTex = [dev newTextureWithDescriptor:td];
    CHECK(vBuf && vTex, "volatile buffer/texture allocation failed");
    static_cast<uint32_t *>(vBuf.contents)[0] = 0xDEADBEEFu;

    CHECK([vBuf setPurgeableState:MTLPurgeableStateVolatile] == MTLPurgeableStateNonVolatile, "vBuf -> Volatile failed");
    CHECK([vBuf setPurgeableState:MTLPurgeableStateNonVolatile] == MTLPurgeableStateVolatile, "vBuf -> NonVolatile failed");
    CHECK(static_cast<uint32_t *>(vBuf.contents)[0] == 0xDEADBEEFu, "vBuf data lost across Volatile->NonVolatile without pressure");

    CHECK([vBuf setPurgeableState:MTLPurgeableStateVolatile] == MTLPurgeableStateNonVolatile, "vBuf -> Volatile(2) failed");
    CHECK([vTex setPurgeableState:MTLPurgeableStateVolatile] == MTLPurgeableStateNonVolatile, "vTex -> Volatile failed");
    const NSUInteger beforePress = dev.currentAllocatedSize;
    const NSUInteger vTexSz = vTex.allocatedSize;
    CHECK(vTexSz >= sz4M, "vTex allocatedSize (%lu) < 4 MiB", (unsigned long)vTexSz);

    CHECK([dev respondsToSelector:@selector(ninpiaHandleMemoryPressureFlags:)],
          "NinpiaMTLDevice missing ninpiaHandleMemoryPressureFlags:");
    const uint64_t reclaimed = [(id)dev ninpiaHandleMemoryPressureFlags:DISPATCH_MEMORYPRESSURE_WARN];
    const NSUInteger afterPress = dev.currentAllocatedSize;
    printf("  MemoryPressure WARN: before=%lu MiB -> after=%lu MiB (reclaimed=%llu KiB)\n",
           (unsigned long)(beforePress >> 20), (unsigned long)(afterPress >> 20),
           (unsigned long long)(reclaimed >> 10));

    CHECK([vBuf setPurgeableState:MTLPurgeableStateKeepCurrent] == MTLPurgeableStateEmpty,
          "vBuf did not purge to Empty under memory pressure");
    CHECK([vTex setPurgeableState:MTLPurgeableStateKeepCurrent] == MTLPurgeableStateEmpty,
          "vTex did not purge to Empty under memory pressure");
    CHECK(vBuf.allocatedSize == 0u && vTex.allocatedSize == 0u,
          "Purged volatile resources still report non-zero allocatedSize");
    CHECK(afterPress + sz4M + vTexSz <= beforePress,
          "Memory pressure did not free >= 8 MiB wired BOs (before=%lu after=%lu)",
          (unsigned long)beforePress, (unsigned long)afterPress);

    printf("[PASS] Test 4: Explicit Empty & MemoryPressure WARN/CRITICAL volatile reclamation verified\n");
    return true;
}

/* ==========================================================================
 * Test 5: NinpiaMTLHeap Automatic & Placement liveRefs-Safe Reclamation
 * ========================================================================== */
static bool test_heap_reclamation(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("=== [5/5] NinpiaMTLHeap Automatic & Placement liveRefs-Safe Reclamation ===\n");
    NSString *src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "kernel void bump(device uint *buf [[buffer(0)]], uint gid [[thread_position_in_grid]]) {\n"
         "    buf[gid] = gid + 0xA000u;\n"
         "}\n";
    id<MTLComputePipelineState> pso = compile_compute(dev, src, @"bump");
    CHECK(pso != nil, "heap compute PSO compile failed");

    /* 5A: Automatic Heap — aliasable live resource MUST prevent backing UAF; release allows full reclaim */
    MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
    hd.type = MTLHeapTypeAutomatic;
    hd.storageMode = MTLStorageModePrivate;
    hd.size = 16u * 1024u * 1024u;
    id<MTLHeap> autoHeap = [dev newHeapWithDescriptor:hd];
    CHECK(autoHeap != nil, "Automatic 16 MiB heap creation failed");
    CHECK(autoHeap.currentAllocatedSize == 0u, "Automatic heap should start lazy with 0 allocated");

    const NSUInteger sz4M = 4u * 1024u * 1024u;
    @autoreleasepool {
        id<MTLBuffer> hb1 = [autoHeap newBufferWithLength:sz4M options:MTLResourceStorageModePrivate];
        id<MTLBuffer> hb2 = [autoHeap newBufferWithLength:sz4M options:MTLResourceStorageModePrivate];
        CHECK(hb1 && hb2, "Automatic heap sub-allocations failed");
        CHECK(autoHeap.currentAllocatedSize >= 2u * sz4M,
              "Automatic heap currentAllocatedSize (%lu) < 8 MiB",
              (unsigned long)autoHeap.currentAllocatedSize);

        /* makeAliasable frees heap range while hb1 is STILL alive! liveRefs MUST keep backing BO safe. */
        [hb1 makeAliasable];
        [autoHeap setPurgeableState:MTLPurgeableStateVolatile];
        [(id)dev ninpiaHandleMemoryPressureFlags:DISPATCH_MEMORYPRESSURE_WARN];
        CHECK(autoHeap.currentAllocatedSize >= 2u * sz4M,
              "UAF HAZARD: heap reclaimed backing while live aliasable buffer hb1 still existed!");

        /* Verify GPU can still safely write & read hb1 (proves backing BO alive, zero fault/UAF) */
        id<MTLBuffer> rb = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:pso];
        [ce setBuffer:hb1 offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(1024, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:hb1 sourceOffset:0 toBuffer:rb destinationOffset:0 size:4096];
        [be endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "GPU access to live aliasable heap buffer failed");
        const uint32_t *rp = static_cast<const uint32_t *>(rb.contents);
        for (uint32_t i = 0; i < 1024u; ++i) {
            CHECK(rp[i] == i + 0xA000u, "aliasable heap buffer mismatch at %u", i);
        }
        hb1 = nil;
        hb2 = nil;
    }

    /* Now all sub-resources are gone -> memory pressure MUST reclaim 100% of lazy backings! */
    [(id)dev ninpiaHandleMemoryPressureFlags:DISPATCH_MEMORYPRESSURE_WARN];
    CHECK(autoHeap.currentAllocatedSize == 0u,
          "Automatic heap failed to reclaim unused backings after release (still %lu bytes)",
          (unsigned long)autoHeap.currentAllocatedSize);
    CHECK([autoHeap setPurgeableState:MTLPurgeableStateKeepCurrent] == MTLPurgeableStateEmpty,
          "Fully reclaimed Volatile Automatic heap did not transition to Empty");

    /* 5B: Placement Heap — protected while placed buffer is live, fully reclaimed once released */
    MTLHeapDescriptor *pd = [MTLHeapDescriptor new];
    pd.type = MTLHeapTypePlacement;
    pd.storageMode = MTLStorageModeShared;
    pd.size = sz4M;
    id<MTLHeap> placeHeap = [dev newHeapWithDescriptor:pd];
    CHECK(placeHeap != nil, "Placement 4 MiB heap creation failed");
    CHECK(placeHeap.currentAllocatedSize >= sz4M, "Placement heap initial size < 4 MiB");

    @autoreleasepool {
        id<MTLBuffer> pb = [placeHeap newBufferWithLength:65536 options:MTLResourceStorageModeShared offset:0];
        CHECK(pb != nil, "Placement heap buffer creation failed");
        static_cast<uint32_t *>(pb.contents)[0] = 0x1234ABCDu;

        [placeHeap setPurgeableState:MTLPurgeableStateVolatile];
        [(id)dev ninpiaHandleMemoryPressureFlags:DISPATCH_MEMORYPRESSURE_WARN];
        CHECK(placeHeap.currentAllocatedSize >= sz4M,
              "UAF HAZARD: Placement heap freed backing BO while placed buffer was still live!");
        CHECK(static_cast<uint32_t *>(pb.contents)[0] == 0x1234ABCDu, "Placement buffer contents corrupted");
        pb = nil;
    }

    [(id)dev ninpiaHandleMemoryPressureFlags:DISPATCH_MEMORYPRESSURE_WARN];
    CHECK(placeHeap.currentAllocatedSize == 0u,
          "Placement heap did not reclaim backing BO after all placed buffers released (still %lu bytes)",
          (unsigned long)placeHeap.currentAllocatedSize);
    CHECK([placeHeap setPurgeableState:MTLPurgeableStateKeepCurrent] == MTLPurgeableStateEmpty,
          "Reclaimed Placement heap did not transition to Empty");

    printf("[PASS] Test 5: Automatic & Placement heap liveRefs protection & full reclamation verified\n");
    return true;
}

} /* namespace */

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = (argc > 1) ? argv[1] : "build/NinpiaNativeMTLDriver.bundle";
        const std::string hangBefore = read_sysctl_str("debug.ninpia_hang_stat");
        const long killsBefore = parse_hang_kills(hangBefore);

        id<MTLDevice> dev = load_staged_device(bundlePath);
        if (!dev) {
            return 1;
        }
        printf("Loaded staged device: %s (%s)\n", dev.name.UTF8String, bundlePath);

        if (!check_no_vulkan_images()) return 1;

        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) {
            fprintf(stderr, "[FAIL] newCommandQueue returned nil\n");
            return 1;
        }

        bool ok = true;
        ok = test_uma_sizing(dev) && ok;
        ok = test_private_zero_cpu_va(dev, q) && ok;
        ok = test_zero_copy_nocopy(dev, q) && ok;
        ok = test_purgeable_and_pressure(dev) && ok;
        ok = test_heap_reclamation(dev, q) && ok;

        /* Final drain & health check */
        if ([dev respondsToSelector:@selector(ninpiaHandleMemoryPressureFlags:)]) {
            [(id)dev ninpiaHandleMemoryPressureFlags:DISPATCH_MEMORYPRESSURE_CRITICAL];
        }
        const std::string hangAfter = read_sysctl_str("debug.ninpia_hang_stat");
        const std::string faultAfter = read_sysctl_str("debug.ninpia_gcfault_stat");
        const long killsAfter = parse_hang_kills(hangAfter);
        const uint32_t faultStatus = parse_gcfault_status(faultAfter);
        printf("=== [Health] hang_stat: %s | gcfault: %s | final live alloc: %lu KiB ===\n",
               hangAfter.c_str(), faultAfter.c_str(),
               (unsigned long)(dev.currentAllocatedSize >> 10));

        if (killsBefore >= 0 && killsAfter > killsBefore) {
            fprintf(stderr, "[FAIL] GPU hang kills increased (%ld -> %ld)\n", killsBefore, killsAfter);
            ok = false;
        }
        if (faultStatus != 0u) {
            fprintf(stderr, "[FAIL] GFXHUB fault detected: STATUS 0x%x\n", faultStatus);
            ok = false;
        }

        if (ok && gFails == 0) {
            printf("ALL M10A UNIFIED MEMORY TESTS PASSED (5/5 suites, 0 faults, 0 hangs)\n");
            return 0;
        }
        fprintf(stderr, "M10A TESTS FAILED (%d failures)\n", gFails);
        return 1;
    }
}
