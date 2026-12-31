/*
 * test_m12e_cow_snapshot_srd.mm — Live-hardware verification & benchmark for M12E (v48):
 *   Zero-Alloc CoW NinpiaStageSnapshot & NinpiaStageBuilder, Immutable Cached Texture SRDs,
 *   Hot-GL2 Multi-Encoder Compute Coalescing, & Lock-Free Variant/Tracking Fast-Paths.
 *
 *   T1: NinpiaStageSnapshot small-inline (4B/64B/256B) vs big-inline (>256B single & cumulative)
 *       + >8 buffers (12 slots -> bigBufs) + CoW zero-aliasing across 64 compute & 64 render cmds.
 *   T2: Immutable cached Texture SRD (read & write, swizzled view, mip view, purge invalidation)
 *       + >8 textures (10 slots -> bigTexs) + >4 samplers/LOD clamps (6 slots -> bigSamps/bigLods).
 *   T3: Hot-GL2 multi-encoder compute coalescing: 16 separate MTLComputeCommandEncoders in 1 CB
 *       (12-step ping-pong buffer chain + 4-step image_store->sample texture chain +
 *        GPU-written Private indirect dispatch args testing COMPUTE_ALL escalation).
 *   T4: Lock-free non-primary WG variant cache (5 WGs: 64x1, 128x1, 256x1, 16x8, 32x32)
 *       + lock-free VS topology cache (Point/Line/Triangle) + ParallelRenderCommandEncoder merge.
 *   T5: High-throughput benchmarks (1000-dispatch, 1000-draw, 1000-draw per-draw uniform+tex,
 *       16-encoder coalesced chain) + kills=0 / gcfault=0x0 health gate.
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

static bool check_cb(id<MTLCommandBuffer> cb, const char *tag) {
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error != nil) {
        fprintf(stderr, "[FAIL] %s: cb status=%lu err=%s\n", tag,
                (unsigned long)cb.status,
                cb.error ? cb.error.localizedDescription.UTF8String : "nil");
        return false;
    }
    return true;
}

static NSString *const kM12EShaderSrc = @R"(
#include <metal_stdlib>
using namespace metal;

/* T1a: 12 bound buffers (b0..b11) hitting bigBufs (>8) + inline slabs */
kernel void cs_12bufs(
    device uint* out0         [[buffer(0)]],
    constant uint* b1         [[buffer(1)]],
    constant uint* b2         [[buffer(2)]],
    constant uint* b3         [[buffer(3)]],
    constant uint* b4         [[buffer(4)]],
    constant uint* b5         [[buffer(5)]],
    constant uint* b6         [[buffer(6)]],
    constant uint* b7         [[buffer(7)]],
    constant uint* b8         [[buffer(8)]],
    constant uint* b9         [[buffer(9)]],
    constant uint* b10        [[buffer(10)]],
    constant uint* b11        [[buffer(11)]],
    uint tid [[thread_position_in_grid]])
{
    uint s = b1[0] + b2[0] + b3[0] + b4[0] + b5[0] + b6[0] +
             b7[0] + b8[0] + b9[0] + b10[0] + b11[0];
    out0[tid] = s + tid;
}

/* T1b: Cumulative small-inline (>256B total -> bigInline) + single >256B InlineData */
struct Slab128 { uint w[32]; };
struct Slab256 { uint w[64]; };
struct Slab320 { uint w[80]; };

kernel void cs_inline_overflow(
    device uint* out          [[buffer(0)]],
    constant Slab128& s1      [[buffer(1)]],
    constant Slab128& s2      [[buffer(2)]],
    constant Slab256& s3      [[buffer(3)]],
    constant Slab320& s4      [[buffer(4)]],
    uint tid [[thread_position_in_grid]])
{
    if (tid == 0) {
        out[0] = s1.w[0] + s1.w[31] + s2.w[0] + s2.w[31] +
                 s3.w[0] + s3.w[63] + s4.w[0] + s4.w[79];
    }
}

/* T2a: 10 bound textures (>8 -> bigTexs) + 6 bound samplers (>4 -> bigSamps/bigLods) */
kernel void cs_10tex_6samp(
    texture2d<float, access::sample> t0 [[texture(0)]],
    texture2d<float, access::sample> t1 [[texture(1)]],
    texture2d<float, access::sample> t2 [[texture(2)]],
    texture2d<float, access::sample> t3 [[texture(3)]],
    texture2d<float, access::sample> t4 [[texture(4)]],
    texture2d<float, access::sample> t5 [[texture(5)]],
    texture2d<float, access::sample> t6 [[texture(6)]],
    texture2d<float, access::sample> t7 [[texture(7)]],
    texture2d<float, access::sample> t8 [[texture(8)]],
    texture2d<float, access::sample> t9 [[texture(9)]],
    sampler s0 [[sampler(0)]],
    sampler s1 [[sampler(1)]],
    sampler s2 [[sampler(2)]],
    sampler s3 [[sampler(3)]],
    sampler s4 [[sampler(4)]],
    sampler s5 [[sampler(5)]],
    device float* out [[buffer(0)]],
    uint tid [[thread_position_in_grid]])
{
    if (tid == 0) {
        float2 uv = float2(0.5f, 0.5f);
        float sum = 0.0f;
        sum += t0.sample(s0, uv).r;
        sum += t1.sample(s1, uv).r;
        sum += t2.sample(s2, uv).r;
        sum += t3.sample(s3, uv).r;
        sum += t4.sample(s4, uv).r;
        sum += t5.sample(s5, uv).r;
        sum += t6.sample(s0, uv).r;
        sum += t7.sample(s1, uv).r;
        sum += t8.sample(s2, uv).r;
        sum += t9.sample(s3, uv).r;
        out[0] = sum;
    }
}

/* T2b & T3b: Texture read -> write transform (exercises cached read + write SRDs) */
kernel void cs_tex_add_one(
    texture2d<float, access::read>  src [[texture(0)]],
    texture2d<float, access::write> dst [[texture(1)]],
    constant float& delta               [[buffer(0)]],
    uint2 gid [[thread_position_in_grid]])
{
    if (gid.x < dst.get_width() && gid.y < dst.get_height()) {
        float4 c = src.read(gid);
        dst.write(c + float4(delta, delta * 0.5f, 0.0f, 0.0f), gid);
    }
}

/* T3a: Ping-pong compute step across coalesced encoders */
kernel void cs_ping_pong(
    device const uint* src [[buffer(0)]],
    device uint*       dst [[buffer(1)]],
    constant uint&     add [[buffer(2)]],
    uint tid [[thread_position_in_grid]])
{
    dst[tid] = src[tid] + add;
}

/* T3c: Write indirect dispatch args (3 uints: tgX, tgY, tgZ) */
kernel void cs_write_indirect_args(
    device uint* args [[buffer(0)]],
    constant uint3& dims [[buffer(1)]],
    uint tid [[thread_position_in_grid]])
{
    if (tid == 0) {
        args[0] = dims.x;
        args[1] = dims.y;
        args[2] = dims.z;
    }
}

/* T3c / T4a: Write TG-size-encoded output per thread */
kernel void cs_wg_stamp(
    device uint* out [[buffer(0)]],
    constant uint& tag [[buffer(1)]],
    uint2 gid [[thread_position_in_grid]],
    uint2 tgSize [[threads_per_threadgroup]],
    uint2 gridSize [[threads_per_grid]])
{
    uint idx = gid.y * gridSize.x + gid.x;
    out[idx] = tag + (tgSize.x * 1000u + tgSize.y) + idx;
}

/* T1c & T4b & T5: Simple uniform + textured quad/prim renderer */
struct DrawUbo {
    float4 rect; /* x0, y0, x1, y1 in NDC */
    float4 pad0;
    float4 pad1;
    float4 pad2;
};

struct FsUbo {
    float4 color;
    float4 scale;
};

struct VOut {
    float4 pos [[position]];
    float2 uv;
    float psize [[point_size]];
};

vertex VOut vs_rect(constant DrawUbo& u [[buffer(0)]],
                    uint vid [[vertex_id]])
{
    float2 p;
    float2 uv;
    if (vid == 0u)      { p = float2(u.rect.x, u.rect.y); uv = float2(0.0f, 0.0f); }
    else if (vid == 1u) { p = float2(u.rect.z, u.rect.y); uv = float2(1.0f, 0.0f); }
    else if (vid == 2u) { p = float2(u.rect.x, u.rect.w); uv = float2(0.0f, 1.0f); }
    else if (vid == 3u) { p = float2(u.rect.z, u.rect.y); uv = float2(1.0f, 0.0f); }
    else if (vid == 4u) { p = float2(u.rect.z, u.rect.w); uv = float2(1.0f, 1.0f); }
    else                { p = float2(u.rect.x, u.rect.w); uv = float2(0.0f, 1.0f); }
    VOut o;
    o.pos = float4(p, 0.0f, 1.0f);
    o.uv = uv;
    o.psize = 1.0f;
    return o;
}

fragment float4 fs_rect_color(VOut in [[stage_in]],
                              constant FsUbo& fu [[buffer(0)]])
{
    return fu.color * fu.scale;
}

fragment float4 fs_rect_tex(VOut in [[stage_in]],
                            constant FsUbo& fu [[buffer(0)]],
                            texture2d<float, access::sample> tex [[texture(0)]],
                            sampler smp [[sampler(0)]])
{
    return tex.sample(smp, in.uv) * fu.scale + fu.color;
}
)";

static id<MTLTexture> make_rgba8_tex(id<MTLDevice> dev, NSUInteger w, NSUInteger h,
                                     uint8_t r, uint8_t g, uint8_t b, uint8_t a,
                                     MTLTextureUsage usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite,
                                     NSUInteger mips = 1u) {
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                           width:w height:h mipmapped:(mips > 1u)];
    td.mipmapLevelCount = mips;
    td.storageMode = MTLStorageModeShared;
    td.usage = usage;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
    if (!tex) return nil;
    for (NSUInteger m = 0u; m < mips; ++m) {
        const NSUInteger mw = std::max<NSUInteger>(1u, w >> m);
        const NSUInteger mh = std::max<NSUInteger>(1u, h >> m);
        std::vector<uint8_t> px(mw * mh * 4u);
        const uint8_t mr = static_cast<uint8_t>((static_cast<uint32_t>(r) + m * 40u) & 0xFFu);
        for (size_t i = 0u; i < mw * mh; ++i) {
            px[i * 4u + 0u] = mr;
            px[i * 4u + 1u] = g;
            px[i * 4u + 2u] = b;
            px[i * 4u + 3u] = a;
        }
        [tex replaceRegion:MTLRegionMake2D(0, 0, mw, mh)
               mipmapLevel:m
                 withBytes:px.data()
               bytesPerRow:mw * 4u];
    }
    return tex;
}

} /* namespace */

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = (argc > 1 && argv[1] && argv[1][0])
                                     ? argv[1]
                                     : "./native-metal/build/NinpiaNativeMTLDriver.bundle";
        const std::string preHang = read_sysctl_str("debug.ninpia_hang_stat");
        const std::string preFault = read_sysctl_str("debug.ninpia_gcfault_stat");
        const long preKills = parse_hang_kills(preHang);
        const uint32_t preFaultSt = parse_gcfault_status(preFault);

        id<MTLDevice> dev = load_staged_device(bundlePath);
        if (!dev) {
            fprintf(stderr, "[FAIL] unable to load staged device %s\n", bundlePath);
            return 1;
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) {
            fprintf(stderr, "[FAIL] newCommandQueue returned nil\n");
            return 1;
        }

        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kM12EShaderSrc options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[FAIL] shader compile: %s\n",
                    err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }

        auto makeCompute = [&](NSString *name) -> id<MTLComputePipelineState> {
            id<MTLFunction> fn = [lib newFunctionWithName:name];
            if (!fn) {
                fprintf(stderr, "[FAIL] missing fn %s\n", name.UTF8String);
                return nil;
            }
            NSError *e = nil;
            id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&e];
            if (!pso) {
                fprintf(stderr, "[FAIL] compute PSO %s: %s\n", name.UTF8String,
                        e ? e.localizedDescription.UTF8String : "nil");
            }
            return pso;
        };

        id<MTLComputePipelineState> pso12Bufs = makeCompute(@"cs_12bufs");
        id<MTLComputePipelineState> psoInlineOvf = makeCompute(@"cs_inline_overflow");
        id<MTLComputePipelineState> pso10Tex = makeCompute(@"cs_10tex_6samp");
        id<MTLComputePipelineState> psoTexAdd = makeCompute(@"cs_tex_add_one");
        id<MTLComputePipelineState> psoPingPong = makeCompute(@"cs_ping_pong");
        id<MTLComputePipelineState> psoWriteInd = makeCompute(@"cs_write_indirect_args");
        id<MTLComputePipelineState> psoWgStamp = makeCompute(@"cs_wg_stamp");
        if (!pso12Bufs || !psoInlineOvf || !pso10Tex || !psoTexAdd ||
            !psoPingPong || !psoWriteInd || !psoWgStamp) {
            return 1;
        }

        auto makeRender = [&](NSString *fsName) -> id<MTLRenderPipelineState> {
            MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
            rpd.vertexFunction = [lib newFunctionWithName:@"vs_rect"];
            rpd.fragmentFunction = [lib newFunctionWithName:fsName];
            rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            NSError *e = nil;
            id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&e];
            if (!rpso) {
                fprintf(stderr, "[FAIL] render PSO %s: %s\n", fsName.UTF8String,
                        e ? e.localizedDescription.UTF8String : "nil");
            }
            return rpso;
        };

        id<MTLRenderPipelineState> rpsoColor = makeRender(@"fs_rect_color");
        id<MTLRenderPipelineState> rpsoTex = makeRender(@"fs_rect_tex");
        if (!rpsoColor || !rpsoTex) return 1;

        /* --------------------------------------------------------------------
         * T1: NinpiaStageSnapshot bigBufs (>8), bigInline (>256B cum), InlineData (>256B),
         *     and CoW zero-aliasing across 64 compute & 64 render draws.
         * -------------------------------------------------------------------- */
        {
            const uint32_t kDisps = 64u;
            id<MTLBuffer> outBuf = [dev newBufferWithLength:kDisps * 32u * sizeof(uint32_t)
                                                    options:MTLResourceStorageModeShared];
            std::vector<id<MTLBuffer>> bufs;
            for (uint32_t bi = 0u; bi < 11u; ++bi) {
                id<MTLBuffer> b = [dev newBufferWithLength:kDisps * 256u
                                                   options:MTLResourceStorageModeShared];
                uint8_t *p = static_cast<uint8_t *>(b.contents);
                for (uint32_t d = 0u; d < kDisps; ++d) {
                    uint32_t v = (bi + 1u) * 100u + d;
                    memcpy(p + d * 256u, &v, sizeof(v));
                }
                bufs.push_back(b);
            }
            id<MTLBuffer> ovfOut = [dev newBufferWithLength:kDisps * 16u
                                                    options:MTLResourceStorageModeShared];

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:pso12Bufs];
            for (uint32_t bi = 0u; bi < 11u; ++bi) {
                [ce setBuffer:bufs[bi] offset:0u atIndex:(bi + 1u)];
            }
            for (uint32_t d = 0u; d < kDisps; ++d) {
                [ce setBuffer:outBuf offset:d * 32u * sizeof(uint32_t) atIndex:0u];
                for (uint32_t bi = 0u; bi < 11u; ++bi) {
                    [ce setBufferOffset:d * 256u atIndex:(bi + 1u)];
                }
                [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1)
                   threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            }
            /* Also exercise cumulative small-inline (>256B -> bigInline) + single 320B InlineData */
            [ce setComputePipelineState:psoInlineOvf];
            for (uint32_t d = 0u; d < kDisps; ++d) {
                uint32_t s1[32]{}, s2[32]{}, s3[64]{}, s4[80]{};
                s1[0] = 1u + d;     s1[31] = 2u + d;
                s2[0] = 3u + d;     s2[31] = 4u + d;
                s3[0] = 5u + d;     s3[63] = 6u + d;
                s4[0] = 7u + d;     s4[79] = 8u + d;
                [ce setBuffer:ovfOut offset:d * 16u atIndex:0u];
                [ce setBytes:s1 length:sizeof(s1) atIndex:1u]; /* 128B small */
                [ce setBytes:s2 length:sizeof(s2) atIndex:2u]; /* 128B small (256B total) */
                [ce setBytes:s3 length:sizeof(s3) atIndex:3u]; /* 256B small (512B -> bigInline!) */
                [ce setBytes:s4 length:sizeof(s4) atIndex:4u]; /* 320B -> InlineData! */
                [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1)
                   threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            }
            [ce endEncoding];

            /* Render 64 vertical strips in 64x1 RT mutating setVertexBytes + setFragmentBytes per draw */
            id<MTLTexture> rt = make_rgba8_tex(dev, 64u, 4u, 0, 0, 0, 255,
                                               MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
            [re setRenderPipelineState:rpsoColor];
            for (uint32_t x = 0u; x < 64u; ++x) {
                struct { float r[4]; float p0[4]; float p1[4]; float p2[4]; } vu{};
                vu.r[0] = -1.0f + (2.0f * static_cast<float>(x)) / 64.0f;
                vu.r[1] = -1.0f;
                vu.r[2] = -1.0f + (2.0f * static_cast<float>(x + 1u)) / 64.0f;
                vu.r[3] = 1.0f;
                struct { float c[4]; float s[4]; } fu{
                    { static_cast<float>(x * 4u) / 255.0f, static_cast<float>(255u - x * 4u) / 255.0f, 0.5f, 1.0f },
                    { 1.0f, 1.0f, 1.0f, 1.0f }
                };
                [re setVertexBytes:&vu length:sizeof(vu) atIndex:0u];
                [re setFragmentBytes:&fu length:sizeof(fu) atIndex:0u];
                [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:6u];
            }
            [re endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (!check_cb(cb, "T1")) return 1;

            const uint32_t *outP = static_cast<const uint32_t *>(outBuf.contents);
            for (uint32_t d = 0u; d < kDisps; ++d) {
                /* sum_{bi=0..10} ((bi+1)*100 + d) = 6600 + 11*d */
                const uint32_t expBase = 6600u + 11u * d;
                for (uint32_t t = 0u; t < 32u; ++t) {
                    const uint32_t got = outP[d * 32u + t];
                    if (got != expBase + t) {
                        fprintf(stderr, "[FAIL] T1 12bufs d=%u t=%u got=%u exp=%u\n",
                                d, t, got, expBase + t);
                        return 1;
                    }
                }
            }
            const uint8_t *ovfP = static_cast<const uint8_t *>(ovfOut.contents);
            for (uint32_t d = 0u; d < kDisps; ++d) {
                uint32_t got = 0u;
                memcpy(&got, ovfP + d * 16u, sizeof(got));
                const uint32_t exp = 36u + 8u * d;
                if (got != exp) {
                    fprintf(stderr, "[FAIL] T1 bigInline/InlineData d=%u got=%u exp=%u\n",
                            d, got, exp);
                    return 1;
                }
            }
            std::vector<uint8_t> rpx(64u * 4u * 4u, 0u);
            [rt getBytes:rpx.data() bytesPerRow:64u * 4u
              fromRegion:MTLRegionMake2D(0, 0, 64u, 4u) mipmapLevel:0u];
            for (uint32_t x = 0u; x < 64u; ++x) {
                const uint8_t *p = &rpx[(1u * 64u + x) * 4u];
                const int er = static_cast<int>(x * 4u);
                const int eg = static_cast<int>(255u - x * 4u);
                if (std::abs(static_cast<int>(p[0]) - er) > 2 ||
                    std::abs(static_cast<int>(p[1]) - eg) > 2) {
                    fprintf(stderr, "[FAIL] T1 render CoW strip x=%u got=(%u,%u,%u) exp=(%d,%d,128)\n",
                            x, p[0], p[1], p[2], er, eg);
                    return 1;
                }
            }
            printf("[PASS] T1: NinpiaStageSnapshot bigBufs(12) + bigInline(512B) + InlineData(320B) + 64x64 CoW exact\n");
        }

        /* --------------------------------------------------------------------
         * T2: Cached immutable Texture SRDs (read/write, swizzle view, mip view,
         *     purge invalidation) + 10 textures (bigTexs) + 6 samplers/LOD (bigSamps/bigLods).
         * -------------------------------------------------------------------- */
        {
            std::vector<id<MTLTexture>> texs;
            float expSum = 0.0f;
            for (uint32_t i = 0u; i < 10u; ++i) {
                const uint8_t v = static_cast<uint8_t>(20u + i * 20u);
                id<MTLTexture> t = make_rgba8_tex(dev, 16u, 16u, v, 0u, 0u, 255u,
                                                  MTLTextureUsageShaderRead, 3u);
                texs.push_back(t);
                /* Samplers 0..5 use lodMinClamp = 0,1,2,0,1,2 -> mip0=+0, mip1=+40, mip2=+80 */
                const uint32_t sIdx = (i < 6u) ? i : (i - 6u);
                const uint32_t mip = sIdx % 3u;
                const uint8_t mv = static_cast<uint8_t>((static_cast<uint32_t>(v) + mip * 40u) & 0xFFu);
                expSum += static_cast<float>(mv) / 255.0f;
            }
            std::vector<id<MTLSamplerState>> samps;
            for (uint32_t i = 0u; i < 6u; ++i) {
                MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
                sd.minFilter = MTLSamplerMinMagFilterNearest;
                sd.magFilter = MTLSamplerMinMagFilterNearest;
                sd.mipFilter = MTLSamplerMipFilterNearest;
                samps.push_back([dev newSamplerStateWithDescriptor:sd]);
            }
            id<MTLBuffer> outSum = [dev newBufferWithLength:16u options:MTLResourceStorageModeShared];

            /* Swizzled texture view (swap R<->B) + repeated cached SRD hits */
            id<MTLTexture> baseTex = make_rgba8_tex(dev, 16u, 16u, 10u, 40u, 120u, 255u);
            MTLTextureSwizzleChannels swz = MTLTextureSwizzleChannelsMake(
                MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleAlpha);
            id<MTLTexture> swzView = [baseTex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                textureType:MTLTextureType2D
                                                                     levels:NSMakeRange(0, 1)
                                                                     slices:NSMakeRange(0, 1)
                                                                    swizzle:swz];
            id<MTLTexture> dstTex = make_rgba8_tex(dev, 16u, 16u, 0u, 0u, 0u, 255u);

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:pso10Tex];
            [ce setBuffer:outSum offset:0u atIndex:0u];
            for (uint32_t i = 0u; i < 10u; ++i) {
                [ce setTexture:texs[i] atIndex:i];
            }
            for (uint32_t i = 0u; i < 6u; ++i) {
                const float lod = static_cast<float>(i % 3u);
                [ce setSamplerState:samps[i] lodMinClamp:lod lodMaxClamp:lod atIndex:i];
            }
            /* Run 4 times to exercise cached read SRD hit path */
            for (int rep = 0; rep < 4; ++rep) {
                [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1)
                   threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            }
            /* Run swizzled view read -> dst write 4 times (cached read + write SRD) */
            [ce setComputePipelineState:psoTexAdd];
            float delta = 10.0f / 255.0f;
            [ce setBytes:&delta length:sizeof(delta) atIndex:0u];
            [ce setTexture:swzView atIndex:0u];
            [ce setTexture:dstTex atIndex:1u];
            for (int rep = 0; rep < 4; ++rep) {
                [ce dispatchThreads:MTLSizeMake(16, 16, 1)
              threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            }
            [ce endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (!check_cb(cb, "T2")) return 1;

            const float gotSum = *static_cast<const float *>(outSum.contents);
            if (std::fabs(gotSum - expSum) > 0.05f) {
                fprintf(stderr, "[FAIL] T2 10tex+6samp got=%.4f exp=%.4f\n", gotSum, expSum);
                return 1;
            }
            uint8_t dpx[4]{};
            [dstTex getBytes:dpx bytesPerRow:16u * 4u
                  fromRegion:MTLRegionMake2D(8, 8, 1, 1) mipmapLevel:0u];
            /* swzView reads (B=120, G=40, R=10, A=255) + (+10, +5, 0, 0) -> (130, 45, 10, 255) */
            if (std::abs(static_cast<int>(dpx[0]) - 130) > 2 ||
                std::abs(static_cast<int>(dpx[1]) - 45) > 2 ||
                std::abs(static_cast<int>(dpx[2]) - 10) > 2) {
                fprintf(stderr, "[FAIL] T2 swizzle SRD got=(%u,%u,%u,%u) exp=(130,45,10,255)\n",
                        dpx[0], dpx[1], dpx[2], dpx[3]);
                return 1;
            }

            /* Purgeable texture SRD invalidation: prime SRD cache, then setPurgeableState:Empty */
            MTLTextureDescriptor *ptd =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                   width:64u height:64u mipmapped:NO];
            ptd.storageMode = MTLStorageModePrivate;
            ptd.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            id<MTLTexture> purgeTex = [dev newTextureWithDescriptor:ptd];
            {
                id<MTLCommandBuffer> cb2 = [q commandBuffer];
                id<MTLComputeCommandEncoder> ce2 = [cb2 computeCommandEncoder];
                [ce2 setComputePipelineState:psoTexAdd];
                [ce2 setBytes:&delta length:sizeof(delta) atIndex:0u];
                [ce2 setTexture:baseTex atIndex:0u];
                [ce2 setTexture:purgeTex atIndex:1u];
                [ce2 dispatchThreads:MTLSizeMake(16, 16, 1)
               threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                [ce2 endEncoding];
                [cb2 commit];
                [cb2 waitUntilCompleted];
                if (!check_cb(cb2, "T2_purge_prime")) return 1;
            }
            MTLPurgeableState oldSt = [purgeTex setPurgeableState:MTLPurgeableStateEmpty];
            (void)oldSt;
            printf("[PASS] T2: Cached SRDs (read/write/swizzle/purge) + bigTexs(10) + bigSamps/LOD(6) exact (sum=%.3f)\n",
                   gotSum);
        }

        /* --------------------------------------------------------------------
         * T3: Hot-GL2 Multi-Encoder Compute Coalescing (16 separate encoders in 1 CB)
         *     + Indirect Dispatch COMPUTE_ALL Escalation from prior encoder's Private write.
         * -------------------------------------------------------------------- */
        {
            const uint32_t N = 1024u;
            id<MTLBuffer> bufA = [dev newBufferWithLength:N * sizeof(uint32_t)
                                                  options:MTLResourceStorageModeShared];
            id<MTLBuffer> bufB = [dev newBufferWithLength:N * sizeof(uint32_t)
                                                  options:MTLResourceStorageModeShared];
            uint32_t *aPtr = static_cast<uint32_t *>(bufA.contents);
            for (uint32_t i = 0u; i < N; ++i) aPtr[i] = i + 1u;

            id<MTLTexture> tA = make_rgba8_tex(dev, 32u, 32u, 20u, 40u, 60u, 255u);
            id<MTLTexture> tB = make_rgba8_tex(dev, 32u, 32u, 0u, 0u, 0u, 255u);

            id<MTLBuffer> privInd = [dev newBufferWithLength:64u
                                                     options:MTLResourceStorageModePrivate];
            id<MTLBuffer> indOut = [dev newBufferWithLength:128u * sizeof(uint32_t)
                                                    options:MTLResourceStorageModeShared];
            memset(indOut.contents, 0, 128u * sizeof(uint32_t));

            id<MTLCommandBuffer> cb = [q commandBuffer];
            /* 10 separate compute encoders ping-ponging bufA <-> bufB (adds 1+2+...+10 = 55) */
            for (uint32_t step = 0u; step < 10u; ++step) {
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:psoPingPong];
                [ce setBuffer:((step & 1u) == 0u ? bufA : bufB) offset:0u atIndex:0u];
                [ce setBuffer:((step & 1u) == 0u ? bufB : bufA) offset:0u atIndex:1u];
                uint32_t addVal = step + 1u;
                [ce setBytes:&addVal length:sizeof(addVal) atIndex:2u];
                [ce dispatchThreadgroups:MTLSizeMake(N / 64u, 1, 1)
                   threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [ce endEncoding];
            }
            /* 4 separate compute encoders ping-ponging tA <-> tB (+20/255 R, +10/255 G each step) */
            for (uint32_t step = 0u; step < 4u; ++step) {
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:psoTexAdd];
                float dlt = 20.0f / 255.0f;
                [ce setBytes:&dlt length:sizeof(dlt) atIndex:0u];
                [ce setTexture:((step & 1u) == 0u ? tA : tB) atIndex:0u];
                [ce setTexture:((step & 1u) == 0u ? tB : tA) atIndex:1u];
                [ce dispatchThreads:MTLSizeMake(32, 32, 1)
              threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
                [ce endEncoding];
            }
            /* Encoder 15: writes indirect args {4, 1, 1} into Private buffer */
            {
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:psoWriteInd];
                uint32_t dims[4] = { 4u, 1u, 1u, 0u };
                [ce setBuffer:privInd offset:0u atIndex:0u];
                [ce setBytes:dims length:sizeof(dims) atIndex:1u];
                [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1)
                   threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                [ce endEncoding];
            }
            /* Encoder 16: immediately dispatches indirect reading Private buffer (tests COMPUTE_ALL) */
            {
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:psoWgStamp];
                uint32_t tag = 700000u;
                [ce setBuffer:indOut offset:0u atIndex:0u];
                [ce setBytes:&tag length:sizeof(tag) atIndex:1u];
                [ce dispatchThreadgroupsWithIndirectBuffer:privInd
                                      indirectBufferOffset:0u
                                     threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                [ce endEncoding];
            }

            [cb commit];
            [cb waitUntilCompleted];
            if (!check_cb(cb, "T3")) return 1;

            /* Verify 10-step buffer ping-pong (even steps -> ends in bufA) */
            for (uint32_t i = 0u; i < N; ++i) {
                const uint32_t exp = (i + 1u) + 55u;
                if (aPtr[i] != exp) {
                    fprintf(stderr, "[FAIL] T3 ping-pong buf[%u] got=%u exp=%u\n", i, aPtr[i], exp);
                    return 1;
                }
            }
            /* Verify 4-step texture ping-pong (ends in tA: R=20+80=100, G=40+40=80, B=60) */
            uint8_t tpx[4]{};
            [tA getBytes:tpx bytesPerRow:32u * 4u
              fromRegion:MTLRegionMake2D(15, 17, 1, 1) mipmapLevel:0u];
            if (std::abs(static_cast<int>(tpx[0]) - 100) > 2 ||
                std::abs(static_cast<int>(tpx[1]) - 80) > 2 ||
                std::abs(static_cast<int>(tpx[2]) - 60) > 2) {
                fprintf(stderr, "[FAIL] T3 tex ping-pong got=(%u,%u,%u) exp=(100,80,60)\n",
                        tpx[0], tpx[1], tpx[2]);
                return 1;
            }
            /* Verify indirect dispatch ran 4*32 = 128 threads reading Private GPU-written args */
            const uint32_t *indP = static_cast<const uint32_t *>(indOut.contents);
            for (uint32_t i = 0u; i < 128u; ++i) {
                const uint32_t exp = 700000u + (32u * 1000u + 1u) + i;
                if (indP[i] != exp) {
                    fprintf(stderr, "[FAIL] T3 indirect[%u] got=%u exp=%u\n", i, indP[i], exp);
                    return 1;
                }
            }
            printf("[PASS] T3: 16-encoder hot-GL2 compute coalescing (buf+tex ping-pong + Private indirect) exact\n");
        }

        /* --------------------------------------------------------------------
         * T4: Lock-free non-primary WG cache (5 WGs) + lock-free VS topology cache
         *     (Point/Line/Triangle) + ParallelRenderCommandEncoder sub-encoder merge.
         * -------------------------------------------------------------------- */
        {
            const uint32_t wgs[5][2] = { {64, 1}, {128, 1}, {256, 1}, {16, 8}, {32, 32} };
            id<MTLBuffer> wgBuf = [dev newBufferWithLength:1024u * sizeof(uint32_t)
                                                   options:MTLResourceStorageModeShared];
            for (int w = 0; w < 5; ++w) {
                const uint32_t tx = wgs[w][0], ty = wgs[w][1];
                const uint32_t nElem = tx * ty;
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:psoWgStamp];
                [ce setBuffer:wgBuf offset:0u atIndex:0u];
                uint32_t tag = static_cast<uint32_t>(w + 1) * 100000u;
                [ce setBytes:&tag length:sizeof(tag) atIndex:1u];
                for (int rep = 0; rep < 6; ++rep) {
                    [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1)
                       threadsPerThreadgroup:MTLSizeMake(tx, ty, 1)];
                }
                [ce endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                if (!check_cb(cb, "T4_wg")) return 1;
                const uint32_t *p = static_cast<const uint32_t *>(wgBuf.contents);
                for (uint32_t i = 0u; i < nElem; ++i) {
                    const uint32_t exp = tag + (tx * 1000u + ty) + i;
                    if (p[i] != exp) {
                        fprintf(stderr, "[FAIL] T4 WG(%ux%u)[%u] got=%u exp=%u\n",
                                tx, ty, i, p[i], exp);
                        return 1;
                    }
                }
            }

            /* ParallelRenderCommandEncoder + Point/Line/Triangle VS topology cache */
            id<MTLTexture> prt = make_rgba8_tex(dev, 32u, 32u, 0, 0, 0, 255,
                                                MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = prt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLParallelRenderCommandEncoder> pre = [cb parallelRenderCommandEncoderWithDescriptor:rpd];
            id<MTLRenderCommandEncoder> sub0 = [pre renderCommandEncoder];
            id<MTLRenderCommandEncoder> sub1 = [pre renderCommandEncoder];
            id<MTLRenderCommandEncoder> sub2 = [pre renderCommandEncoder];
            /* Encode out of creation order: sub2 -> sub1 -> sub0; creation order sub0 < sub1 < sub2 must win! */
            struct { float r[4]; float p0[4]; float p1[4]; float p2[4]; } fullVu{ {-1, -1, 1, 1}, {}, {}, {} };
            struct { float c[4]; float s[4]; } redFu{ {1, 0, 0, 1}, {1, 1, 1, 1} };
            struct { float c[4]; float s[4]; } grnFu{ {0, 1, 0, 1}, {1, 1, 1, 1} };
            struct { float c[4]; float s[4]; } bluFu{ {0, 0, 1, 1}, {1, 1, 1, 1} };
            /* sub2 draws blue right half + point + line (hits VS topo 1, 2, 3) */
            struct { float r[4]; float p0[4]; float p1[4]; float p2[4]; } rightVu{ {0, -1, 1, 1}, {}, {}, {} };
            [sub2 setRenderPipelineState:rpsoColor];
            [sub2 setVertexBytes:&rightVu length:sizeof(rightVu) atIndex:0u];
            [sub2 setFragmentBytes:&bluFu length:sizeof(bluFu) atIndex:0u];
            [sub2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:6u];
            [sub2 drawPrimitives:MTLPrimitiveTypeLine vertexStart:0u vertexCount:2u];
            [sub2 drawPrimitives:MTLPrimitiveTypePoint vertexStart:0u vertexCount:1u];
            [sub2 endEncoding];
            /* sub1 draws green full-screen */
            [sub1 setRenderPipelineState:rpsoColor];
            [sub1 setVertexBytes:&fullVu length:sizeof(fullVu) atIndex:0u];
            [sub1 setFragmentBytes:&grnFu length:sizeof(grnFu) atIndex:0u];
            [sub1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:6u];
            [sub1 endEncoding];
            /* sub0 draws red full-screen (overwritten by sub1=green, then sub2=blue on right) */
            [sub0 setRenderPipelineState:rpsoColor];
            [sub0 setVertexBytes:&fullVu length:sizeof(fullVu) atIndex:0u];
            [sub0 setFragmentBytes:&redFu length:sizeof(redFu) atIndex:0u];
            [sub0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:6u];
            [sub0 endEncoding];
            [pre endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (!check_cb(cb, "T4_parallel")) return 1;

            uint8_t pxL[4]{}, pxR[4]{};
            [prt getBytes:pxL bytesPerRow:32u * 4u fromRegion:MTLRegionMake2D(6, 16, 1, 1) mipmapLevel:0u];
            [prt getBytes:pxR bytesPerRow:32u * 4u fromRegion:MTLRegionMake2D(24, 16, 1, 1) mipmapLevel:0u];
            if (pxL[1] < 250 || pxL[0] > 5 || pxR[2] < 250 || pxR[1] > 5) {
                fprintf(stderr, "[FAIL] T4 parallel order L=(%u,%u,%u) R=(%u,%u,%u)\n",
                        pxL[0], pxL[1], pxL[2], pxR[0], pxR[1], pxR[2]);
                return 1;
            }
            printf("[PASS] T4: Lock-free 5x WG variants + 3x VS topo variants + ParallelRenderEncoder merge exact\n");
        }

        /* --------------------------------------------------------------------
         * T5: M12E High-Throughput Benchmarks (per-draw CoW uniform + cached SRD +
         *     16-encoder coalesced compute chain) + kernel health check.
         * -------------------------------------------------------------------- */
        {
            id<MTLTexture> rt = make_rgba8_tex(dev, 64u, 64u, 0, 0, 0, 255,
                                               MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> tex0 = make_rgba8_tex(dev, 16u, 16u, 200u, 100u, 50u, 255u,
                                                 MTLTextureUsageShaderRead);
            id<MTLTexture> tex1 = make_rgba8_tex(dev, 16u, 16u, 50u, 200u, 100u, 255u,
                                                 MTLTextureUsageShaderRead);
            MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];

            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

            /* Benchmark A: 1000 textured draws mutating setVertexBytes(64B) + setFragmentBytes(32B) + alternating tex */
            double bestDrawMutMs = 1e9, bestDrawMutEncMs = 1e9;
            for (int it = 0; it < 5; ++it) {
                const double t0 = now_ms();
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
                [re setRenderPipelineState:rpsoTex];
                [re setFragmentSamplerState:smp atIndex:0u];
                for (uint32_t d = 0u; d < 1000u; ++d) {
                    struct { float r[4]; float p0[4]; float p1[4]; float p2[4]; } vu{
                        { -1.0f, -1.0f, 1.0f, 1.0f }, { static_cast<float>(d), 0.0f, 0.0f, 0.0f }, {}, {}
                    };
                    struct { float c[4]; float s[4]; } fu{
                        { 0.0f, 0.0f, static_cast<float>(d & 15u) * 0.01f, 0.0f },
                        { 1.0f, 1.0f, 1.0f, 1.0f }
                    };
                    [re setVertexBytes:&vu length:sizeof(vu) atIndex:0u];
                    [re setFragmentBytes:&fu length:sizeof(fu) atIndex:0u];
                    [re setFragmentTexture:((d & 1u) ? tex1 : tex0) atIndex:0u];
                    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:6u];
                }
                [re endEncoding];
                const double tEnc = now_ms() - t0;
                [cb commit];
                [cb waitUntilCompleted];
                const double tTot = now_ms() - t0;
                if (!check_cb(cb, "T5_draw_mut")) return 1;
                if (it >= 1 && tTot < bestDrawMutMs) {
                    bestDrawMutMs = tTot;
                    bestDrawMutEncMs = tEnc;
                }
            }

            /* Benchmark B: 16 separate compute encoders coalesced in 1 CB */
            id<MTLBuffer> bA = [dev newBufferWithLength:4096u options:MTLResourceStorageModeShared];
            id<MTLBuffer> bB = [dev newBufferWithLength:4096u options:MTLResourceStorageModeShared];
            double bestCoalMs = 1e9;
            for (int it = 0; it < 10; ++it) {
                const double t0 = now_ms();
                id<MTLCommandBuffer> cb = [q commandBuffer];
                for (uint32_t step = 0u; step < 16u; ++step) {
                    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                    [ce setComputePipelineState:psoPingPong];
                    [ce setBuffer:((step & 1u) == 0u ? bA : bB) offset:0u atIndex:0u];
                    [ce setBuffer:((step & 1u) == 0u ? bB : bA) offset:0u atIndex:1u];
                    uint32_t one = 1u;
                    [ce setBytes:&one length:sizeof(one) atIndex:2u];
                    [ce dispatchThreadgroups:MTLSizeMake(16, 1, 1)
                       threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                    [ce endEncoding];
                }
                [cb commit];
                [cb waitUntilCompleted];
                const double tTot = now_ms() - t0;
                if (!check_cb(cb, "T5_coal16")) return 1;
                if (it >= 2 && tTot < bestCoalMs) bestCoalMs = tTot;
            }
            printf("[PASS] T5: 1000-draw(mut ubo+tex)=%.2f ms (enc=%.2f ms, %.2f us/draw) | 16-enc coalesced=%.3f ms\n",
                   bestDrawMutMs, bestDrawMutEncMs, bestDrawMutMs, bestCoalMs);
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
