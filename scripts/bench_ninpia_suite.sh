#!/usr/bin/env bash
# bench_ninpia_suite.sh — Live Telemetry & Microbenchmark Suite for the ninpia Driver Stack.
#
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 ninpia Contributors
#
# Non-destructive, zero-sudo telemetry snapshot & optional Metal/IOSurface microbenchmark
# covering all 6 ninpia layers (KMD GPUVM/PT-pool/TLB, Display DRR/ZC, S0ix/CLPC/E-Core,
# VCN 4.0.2, Metal 3, and daemon CPU/fork overhead).
#
# Usage:
#   bash ninpia/scripts/bench_ninpia_suite.sh [--metal] [--window SECS]
set -eu

RUN_METAL=0
RUN_VCN=0
RUN_ICONS=0
WINDOW_SECS=3
while [[ $# -gt 0 ]]; do
    case "$1" in
        --metal) RUN_METAL=1; shift ;;
        --vcn)   RUN_VCN=1; shift ;;
        --icons) RUN_ICONS=1; shift ;;
        --all)   RUN_METAL=1; RUN_VCN=1; RUN_ICONS=1; shift ;;
        --window) WINDOW_SECS="${2:-3}"; shift 2 ;;
        *) echo "Usage: $0 [--metal] [--vcn] [--icons] [--all] [--window SECS]" >&2; exit 2 ;;
    esac
done

echo "=== ninpia Live Telemetry & Performance Suite ==="
echo "Date   : $(date '+%Y-%m-%d %H:%M:%S')"
echo "Kernel : $(uname -sr)"
echo ""

echo "--- [1/5] KMD GPUVM / PT Free-Pool / TLB / IRQ ---"
vm0="$(sysctl -n debug.ninpia_vm_diag 2>/dev/null || echo 'n/a')"
irq0="$(sysctl -n debug.ninpia_irq_stat 2>/dev/null || echo 'n/a')"
echo "  VM   : ${vm0}"
echo "  FAULT: $(sysctl -n debug.ninpia_gcfault_stat 2>/dev/null || echo n/a)"
echo "  IRQ  : ${irq0}"
echo "  PM   : busy=$(sysctl -n debug.ninpia_pm_busy 2>/dev/null || echo ?)% gfxclk=$(sysctl -n debug.ninpia_pm_gfxclk 2>/dev/null || echo ?)MHz gfxoff=$(sysctl -n debug.ninpia_pm_gfxoff_state 2>/dev/null || echo ?) sock=$(sysctl -n debug.ninpia_pm_socket_mw 2>/dev/null || echo ?)mW vdd=$(sysctl -n debug.ninpia_pm_vdd_mw 2>/dev/null || echo ?)mW"
echo "  HANG : $(sysctl -n debug.ninpia_hang_stat 2>/dev/null || echo n/a)"

echo "--- [2/5] Display DCN 3.1.4 Zero-Copy / DRR / Gamma ---"
echo "  DRR  : $(sysctl -n debug.ninpia_fb_drr_stat 2>/dev/null || echo n/a)"
echo "  GAMMA: $(sysctl -n debug.ninpia_fb_gamma_stat 2>/dev/null || echo n/a)"
echo "  DISP : $(sysctl -n debug.ninpia_disp_stat 2>/dev/null || echo n/a)"
echo "  CURT : wake_curtain=$(sysctl -n debug.ninpia_fb_wake_curtain 2>/dev/null || echo n/a) zc_faults=$(sysctl -n debug.ninpia_fb_zc_faults 2>/dev/null || echo n/a)"

echo "--- [3/5] VCN 4.0.2 & S0ix / CLPC / Virtual E-Core ---"
echo "  VCN  : $(sysctl -n debug.ninpia_vcn_stat 2>/dev/null || echo n/a)"
echo "  S0IX : $(sysctl -n debug.ninpia_s0ix_stat 2>/dev/null || echo n/a)"
echo "  CLPC : $(sysctl -n debug.ninpia_s0ix_clpc_stat 2>/dev/null || echo n/a)"
echo "  ECORE: cnt=$(sysctl -n debug.ninpia_s0ix_ecore_cnt 2>/dev/null || echo n/a) max_perf=$(sysctl -n debug.ninpia_s0ix_ecore_max_perf 2>/dev/null || echo n/a) idle_epp_ac=$(sysctl -n debug.ninpia_s0ix_clpc_idle_epp_ac 2>/dev/null || echo n/a) idle_epp_dc=$(sysctl -n debug.ninpia_s0ix_clpc_idle_epp_dc 2>/dev/null || echo n/a)"

echo "--- [4/5] ${WINDOW_SECS}s Live Delta Sampling (GFX Wakes, TLB, PT Hits, CLPC WRMSR, CC6, Sandbox, Daemons) ---"
gw0="$(sysctl -n debug.ninpia_pm_gfx_wakes 2>/dev/null || echo 0)"
cl0="$(sysctl -n debug.ninpia_s0ix_clpc_stat 2>/dev/null || echo '')"
id0="$(sysctl -n debug.ninpia_s0ix_idle_stat 2>/dev/null || echo '')"
drr0="$(sysctl -n debug.ninpia_fb_drr_stat 2>/dev/null || echo '')"
sleep "${WINDOW_SECS}"
vm1="$(sysctl -n debug.ninpia_vm_diag 2>/dev/null || echo 'n/a')"
gw1="$(sysctl -n debug.ninpia_pm_gfx_wakes 2>/dev/null || echo 0)"
cl1="$(sysctl -n debug.ninpia_s0ix_clpc_stat 2>/dev/null || echo '')"
id1="$(sysctl -n debug.ninpia_s0ix_idle_stat 2>/dev/null || echo '')"
drr1="$(sysctl -n debug.ninpia_fb_drr_stat 2>/dev/null || echo '')"
echo "  VM+  : ${vm1}"
python3 - "${WINDOW_SECS}" "${gw0}" "${gw1}" "${vm0}" "${vm1}" "${cl0}" "${cl1}" "${id0}" "${id1}" "${drr0}" "${drr1}" <<'PY'
import re, sys
def grab(s, key):
    m = re.search(rf'\b{key}=(\d+)', s)
    return int(m.group(1)) if m else 0
w = max(1.0, float(sys.argv[1]))
gw0, gw1 = int(sys.argv[2]), int(sys.argv[3])
vm0, vm1, cl0, cl1, id0, id1, drr0, drr1 = sys.argv[4:12]
fl_d = max(0, grab(vm1, "flushes") - grab(vm0, "flushes"))
ph1, pr1 = grab(vm1, "pt_hits"), grab(vm1, "pt_reclaimed")
pt_pct = (100.0 * ph1 / pr1) if pr1 > 0 else 100.0
wr_d = max(0, grab(cl1, "wr") - grab(cl0, "wr"))
c1_d = max(0, grab(id1, "c1") - grab(id0, "c1"))
c2_d = max(0, grab(id1, "c2") - grab(id0, "c2"))
c3_d = max(0, grab(id1, "c3") - grab(id0, "c3"))
ctot = c1_d + c2_d + c3_d
cc6_pct = (100.0 * c3_d / ctot) if ctot > 0 else 0.0
flips_d = max(0, grab(drr1, "flips") - grab(drr0, "flips"))
drops_d = max(0, grab(drr1, "drops") - grab(drr0, "drops"))
print(f"  RATES: GFX_WAKES={(gw1-gw0)/w:.2f}/s | TLB={fl_d/w:.1f}/s | PT_HITS={pt_pct:.2f}% | CLPC_WRMSR={wr_d/w:.0f}/s | C3/CC6={cc6_pct:.1f}% | FLIPS={flips_d/w:.1f}/s DRR_DROPS={drops_d}")
PY
sb_hits="$(/usr/bin/log show --last 5m --predicate 'eventMessage CONTAINS "Sandbox:" AND eventMessage CONTAINS "IOAccelNinpiaProxy"' --style compact 2>/dev/null | grep -c 'Sandbox:.*IOAccelNinpiaProxy' || true)"
echo "  SBOX : IOAccelNinpiaProxy audit hits (last 5m) = ${sb_hits}"
echo "  PROCS: $(ps -eo pid,pcpu,rss,comm | awk '/ninpia|NinpiaBar|WindowServer/ && !/awk/ {printf "%s[%d](%.1f%%,%dMB) ", $4, $1, $2, $3/1024} END {print ""}')"
python3 - <<'PY'
import ctypes, subprocess
libc = ctypes.CDLL("/usr/lib/libSystem.B.dylib", use_errno=True)
parts = []
for name in ("iconservicesd", "iconservicesagent"):
    for pid_s in subprocess.run(["pgrep", "-x", name], capture_output=True, text=True).stdout.split():
        ctypes.set_errno(0)
        pr = libc.getpriority(4, int(pid_s))
        err = ctypes.get_errno()
        tag = f"EPERM(root)" if (pr == -1 and err != 0) else f"pri={pr}"
        parts.append(f"{name}[{pid_s}]:{tag}")
print("  ICONS:", " ".join(parts) if parts else "none")
PY

if [[ "${RUN_ICONS}" -eq 1 ]]; then
    echo "--- [4b] App Icon Load Microbenchmark (8 System Apps x 512px) ---"
    isrc="/tmp/ninpia_bench_icons.m"
    ibin="/tmp/ninpia_bench_icons"
    cat > "${isrc}" <<'OBJC'
#import <AppKit/AppKit.h>
#import <mach/mach_time.h>
#import <stdio.h>
static double now_ms(void) {
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * (double)tb.numer / (double)tb.denom / 1e6;
}
int main(void) {
    @autoreleasepool {
        NSArray<NSString *> *apps = @[
            @"/System/Applications/Safari.app", @"/System/Applications/Photos.app",
            @"/System/Applications/Messages.app", @"/System/Applications/Music.app",
            @"/System/Applications/Notes.app", @"/System/Applications/Calendar.app",
            @"/System/Applications/Preview.app", @"/System/Applications/System Settings.app"
        ];
        double tot = 0, worst = 0;
        NSWorkspace *ws = [NSWorkspace sharedWorkspace];
        for (NSString *p in apps) {
            double t0 = now_ms();
            NSImage *img = [ws iconForFile:p];
            NSRect r = NSMakeRect(0, 0, 512, 512);
            CGImageRef cg = [img CGImageForProposedRect:&r context:nil hints:nil];
            double dt = now_ms() - t0;
            tot += dt;
            if (dt > worst) worst = dt;
            (void)cg;
        }
        printf("  8x 512px System App Icons: total=%.1f ms avg=%.1f ms worst=%.1f ms\n", tot, tot / apps.count, worst);
    }
    return 0;
}
OBJC
    if clang -arch x86_64 -mmacosx-version-min=15.0 -O2 -fobjc-arc -framework AppKit "${isrc}" -o "${ibin}" 2>/dev/null; then
        "${ibin}"
    fi
    rm -f "${isrc}" "${ibin}"
fi

if [[ "${RUN_VCN}" -eq 1 ]]; then
    echo "--- [4c] VCN 4.0.2 Concurrent 2x 1080p HEVC HW Encode+Decode Zero-Copy Bench ---"
    vsrc="/tmp/ninpia_bench_vcn.m"
    vbin="/tmp/ninpia_bench_vcn"
    cat > "${vsrc}" <<'OBJC'
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#import <CoreVideo/CoreVideo.h>
#import <CoreMedia/CoreMedia.h>
#import <mach/mach_time.h>
#import <stdio.h>
static double now_ms(void) {
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * (double)tb.numer / (double)tb.denom / 1e6;
}
typedef struct { int enc_ok; int dec_ok; VTDecompressionSessionRef dec; } SCtx;
static void cb_dec(void *ref, void *s, OSStatus st, VTDecodeInfoFlags f, CVImageBufferRef img, CMTime p, CMTime d) {
    (void)s; (void)f; (void)p; (void)d; if (st == noErr && img) ((SCtx *)ref)->dec_ok++;
}
static void cb_enc(void *ref, void *s, OSStatus st, VTEncodeInfoFlags f, CMSampleBufferRef sb) {
    (void)s; (void)f; SCtx *c = (SCtx *)ref; if (st != noErr || !sb) return; c->enc_ok++;
    if (!c->dec) {
        NSDictionary *da = @{ (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
                              (id)kCVPixelBufferIOSurfacePropertiesKey: @{} };
        VTDecompressionOutputCallbackRecord r = { cb_dec, c };
        VTDecompressionSessionCreate(NULL, CMSampleBufferGetFormatDescription(sb), NULL, (__bridge CFDictionaryRef)da, &r, &c->dec);
    }
    if (c->dec) { VTDecodeInfoFlags of = 0; VTDecompressionSessionDecodeFrame(c->dec, sb, 0, NULL, &of); }
}
static int run_s(int sid, int frames) {
    SCtx ctx = {0, 0, NULL}; VTCompressionSessionRef enc = NULL;
    NSDictionary *sp = @{ (id)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder: @YES };
    if (VTCompressionSessionCreate(NULL, 1920, 1080, kCMVideoCodecType_HEVC, (__bridge CFDictionaryRef)sp, NULL, NULL, cb_enc, &ctx, &enc) != noErr) return -1;
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@(8000000));
    VTCompressionSessionPrepareToEncodeFrames(enc);
    NSDictionary *pa = @{ (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
                          (id)kCVPixelBufferWidthKey: @(1920), (id)kCVPixelBufferHeightKey: @(1080),
                          (id)kCVPixelBufferIOSurfacePropertiesKey: @{} };
    CVPixelBufferPoolRef pool = NULL; CVPixelBufferPoolCreate(NULL, NULL, (__bridge CFDictionaryRef)pa, &pool);
    for (int i = 0; i < frames; i++) {
        CVPixelBufferRef pb = NULL;
        if (CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &pb) != kCVReturnSuccess || !pb) break;
        CVPixelBufferLockBaseAddress(pb, 0);
        uint8_t *y = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
        if (y) memset(y, (uint8_t)(32 + i * 5 + sid * 20), CVPixelBufferGetBytesPerRowOfPlane(pb, 0) * 1080);
        CVPixelBufferUnlockBaseAddress(pb, 0);
        VTCompressionSessionEncodeFrame(enc, pb, CMTimeMake(i, 60), CMTimeMake(1, 60), NULL, NULL, NULL);
        CVPixelBufferRelease(pb);
    }
    VTCompressionSessionCompleteFrames(enc, kCMTimeInvalid);
    if (ctx.dec) { VTDecompressionSessionWaitForAsynchronousFrames(ctx.dec); VTDecompressionSessionInvalidate(ctx.dec); CFRelease(ctx.dec); }
    VTCompressionSessionInvalidate(enc); CFRelease(enc); if (pool) CFRelease(pool);
    return ctx.dec_ok;
}
int main(void) {
    double t0 = now_ms();
    __block int d0 = 0, d1 = 0;
    dispatch_group_t g = dispatch_group_create();
    dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    dispatch_group_async(g, q, ^{ d0 = run_s(0, 30); });
    dispatch_group_async(g, q, ^{ d1 = run_s(1, 30); });
    dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
    double dt = now_ms() - t0;
    printf("  2x 1080p HEVC Enc+Dec (60 frames total): %.1f ms (%.1f fps agg, s0=%d s1=%d)\n", dt, (d0 + d1) * 1000.0 / dt, d0, d1);
    return 0;
}
OBJC
    if clang -arch x86_64 -mmacosx-version-min=15.0 -O2 -fobjc-arc \
             -framework Foundation -framework VideoToolbox -framework CoreVideo -framework CoreMedia \
             "${vsrc}" -o "${vbin}" 2>/dev/null; then
        "${vbin}"
    fi
    rm -f "${vsrc}" "${vbin}"
fi

if [[ "${RUN_METAL}" -eq 1 ]]; then
    echo "--- [5/5] Metal 3 IOSurface / Render / Compute Microbenchmark ---"
    bsrc="/tmp/ninpia_bench_metal.m"
    bbin="/tmp/ninpia_bench_metal"
    cat > "${bsrc}" <<'OBJC'
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <mach/mach_time.h>
#import <stdio.h>
static double now_ms(void) {
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * (double)tb.numer / (double)tb.denom / 1e6;
}
int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "No MTLDevice\n"); return 1; }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        /* 1. 128x 1080p IOSurface create + clear + commit throughput */
        double t0 = now_ms();
        for (int i = 0; i < 128; i++) {
            @autoreleasepool {
                NSDictionary *p = @{
                    (id)kIOSurfaceWidth: @(1920), (id)kIOSurfaceHeight: @(1080),
                    (id)kIOSurfaceBytesPerElement: @(4), (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA'),
                };
                IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)p);
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                              width:1920 height:1080 mipmapped:NO];
                td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                id<MTLTexture> tex = [dev newTextureWithDescriptor:td iosurface:s plane:0];
                id<MTLCommandBuffer> cb = [q commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = tex;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc endEncoding];
                [cb commit];
                if (i == 127) [cb waitUntilCompleted];
                CFRelease(s);
            }
        }
        double t1 = now_ms();
        /* 2. 64x Compute dispatch burst (tests CB coalescing + PSO cache L1) */
        NSError *err = nil;
        NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
                         "kernel void saxpy(device float *y [[buffer(0)]], const device float *x [[buffer(1)]], uint i [[thread_position_in_grid]]) { y[i] = 2.0f * x[i] + y[i]; }\n";
        double c0 = now_ms();
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"saxpy"] error:&err];
        double c1 = now_ms();
        const NSUInteger n = 262144;
        id<MTLBuffer> bx = [dev newBufferWithLength:n * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> by = [dev newBufferWithLength:n * 4 options:MTLResourceStorageModeShared];
        double d0 = now_ms();
        id<MTLCommandBuffer> last = nil;
        for (int i = 0; i < 64; i++) {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:pso];
            [ce setBuffer:by offset:0 atIndex:0];
            [ce setBuffer:bx offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            [ce endEncoding];
            [cb commit];
            last = cb;
        }
        [last waitUntilCompleted];
        double d1 = now_ms();
        printf("  Device      : %s\n", dev.name.UTF8String);
        printf("  128x 1080p IOSurf+Clear : %.2f ms (%.2f ms/frame)\n", t1 - t0, (t1 - t0) / 128.0);
        printf("  PSO compile (1st/cached): %.2f ms\n", c1 - c0);
        printf("  64x 1MB Compute burst   : %.2f ms (%.3f ms/CB)\n", d1 - d0, (d1 - d0) / 64.0);
    }
    return 0;
}
OBJC
    if clang -arch x86_64 -mmacosx-version-min=15.0 -O2 -fobjc-arc -framework Foundation -framework Metal -framework IOSurface \
             "${bsrc}" -o "${bbin}" 2>/dev/null; then
        "${bbin}"
    else
        echo "  [WARN] Metal microbenchmark build failed"
    fi
    rm -f "${bsrc}" "${bbin}"
else
    echo "--- [5/5] Tip: pass --metal to run live Metal IOSurface + Compute burst microbench ---"
fi
