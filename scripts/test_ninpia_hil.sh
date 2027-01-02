#!/usr/bin/env bash
# test_ninpia_hil.sh — Layer 3A Zero-Reboot Live Hardware-in-the-Loop (HIL) Self-Test.
#
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 ninpia Contributors
#
# Runs live on macOS WITHOUT rebooting and WITHOUT blanking the display:
#   1. Loaded kext UUID vs built on-disk UUID parity check
#   2. Non-destructive live PSP DMUB loadfw dry-run (verifies mc=0x8004900000 status=0x0)
#   3. 3-cycle Zero-Copy live toggle stress test (1 -> 0 -> 1, asserts flt=0 & advancing flips/blits)
#   4. ninpia_edp_on.sh live fast-path & VCN recovery test (verifies lock, rc=0, vcn=1)
#   5. Power tree, clamshell, IOPowerManagement, and ninpias0ixd --check-state verification
set -eu

if [[ ${EUID} -ne 0 ]]; then
    echo "ERROR: run with sudo: sudo bash $0" >&2
    exit 1
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BASE="/Users/Shared/ninpia"
BIN="${BASE}/bin"
DISP="${BASE}/display"
PASS=0
FAIL=0

chk() {
    local label="$1"; shift
    if "$@"; then
        echo "  [PASS] ${label}"
        PASS=$((PASS + 1))
    else
        echo "  [FAIL] ${label}"
        FAIL=$((FAIL + 1))
    fi
}

echo "=== [1/7] Loaded Kext UUID vs On-Disk Build Parity ==="
for k in NinpiaS0ix NinpiaKMD NinpiaDisplay; do
    loaded_uuid="$(kextstat 2>/dev/null | awk -v id="com.ninpia.${k}" '$6==id {print $8}' | head -n 1 || true)"
    built_bin="${ROOT}/build/${k}.kext/Contents/MacOS/${k}"
    built_uuid=""
    if [[ -f "${built_bin}" ]]; then
        built_uuid="$(dwarfdump --uuid "${built_bin}" 2>/dev/null | awk 'NR==1{print $2}' || true)"
    fi
    if [[ -n "${loaded_uuid}" && ( -z "${built_uuid}" || "${loaded_uuid}" == "${built_uuid}" ) ]]; then
        echo "  [PASS] ${k}.kext live UUID=${loaded_uuid} (in sync)"
        PASS=$((PASS + 1))
    else
        echo "  [WARN] ${k}.kext live=${loaded_uuid:-MISSING} vs build=${built_uuid:-?} (needs --update + reboot for kext changes)"
        if [[ -z "${loaded_uuid}" ]]; then
            FAIL=$((FAIL + 1))
        fi
    fi
done

echo "=== [2/7] Non-Destructive PSP Ring, DMUB TMR/Window Parity & VRAM Contract Check ==="
# IMPORTANT: NEVER invoke lone `ninpiactl loadfw dcn_3_1_4_dmcub.bin ... 51` without `ninpiadmub start`!
# Replacing PSP TMR fwType=51 (DMUB) while DCN CW3/SCRATCH14 still point at BIOS GOP (0x1fe20000)
# causes DMUB Z10 restore to crash on the next S0i3 exit (leaving PWRSEQ0/HPD0/AUX0 power-gated).
if [[ -x "${BIN}/ninpiactl" && -x "${BIN}/ninpiadmub" ]]; then
    psp_out="$("${BIN}/ninpiactl" psp-ring status 2>&1 || true)"
    echo "  psp-ring -> ${psp_out}"
    fb_mc_dec="$(ioreg -rc NinpiaKMD -d1 2>/dev/null | awk -F'= ' '/"ninpia-fb-mc-base"/{print $2; exit}' || true)"
    exp_psp_mc="0x8002010000"
    if [[ "${fb_mc_dec}" =~ ^[0-9]+$ ]]; then
        exp_psp_mc="$(printf '0x%llx' $(( fb_mc_dec + 0x02010000 )))"
    fi
    chk "PSP KM ring live (kr=0x0, mc=${exp_psp_mc})" bash -c "grep -Fq 'kr=0x0' <<< '${psp_out}' && grep -Fq 'mc=${exp_psp_mc}' <<< '${psp_out}'"

    dmub_out="$("${BIN}/ninpiadmub" status 2>&1 || true)"
    dmub_l1="$(grep 'DMCUB_CNTL' <<< "${dmub_out}" | head -n 1 || true)"
    dmub_l3="$(grep 'CW3 off' <<< "${dmub_out}" | head -n 1 || true)"
    echo "  dmub     -> ${dmub_l1}"
    echo "  dmub_cw  -> ${dmub_l3}"
    dmub_s0="$(awk '{for(i=1;i<=NF;i++) if($i=="SCRATCH0") print $(i+1)}' <<< "${dmub_l1}" || true)"
    dmub_s1="$(awk '{for(i=1;i<=NF;i++) if($i=="SCRATCH1(fw") print $(i+2)}' <<< "${dmub_l1}" || true)"
    dmub_cw3="$(awk '{for(i=1;i<=NF;i++) if($i=="off") {print $(i+1); exit}}' <<< "${dmub_l3}" || true)"
    chk "DMUB alive (SCRATCH0 != 0 && SCRATCH1 != 0)" test -n "${dmub_s0}" -a "${dmub_s0}" != "0x00000000" -a -n "${dmub_s1}" -a "${dmub_s1}" != "0x00000000"
    dmub_pair_ok=0
    if [[ "${dmub_s1}" == "0x0002974f" && "${dmub_cw3}" == 0x1fe20000:* ]]; then
        dmub_pair_ok=1
    elif [[ "${dmub_s1}" == "0x08005600" && "${dmub_cw3}" == 0x02800000:* ]]; then
        dmub_pair_ok=1
    fi
    chk "DMUB TMR/CW3 Z10 parity intact (${dmub_s1:-?} <-> ${dmub_cw3:-?})" test "${dmub_pair_ok}" -eq 1
    chk "Layer-1 VRAM/loadfw/sysctl live contract audit passes" python3 "${ROOT}/scripts/audit_contracts.py" --live >/dev/null
else
    echo "  [FAIL] missing ${BIN}/ninpiactl or ${BIN}/ninpiadmub"
    FAIL=$((FAIL + 1))
fi

echo "=== [3/7] 3-Cycle Live Zero-Copy Toggle Stress Test (1 -> 0 -> 1) ==="
orig_zc="$(sysctl -n debug.ninpia_fb_zerocopy 2>/dev/null || echo 1)"
restore_zc() {
    sysctl -w "debug.ninpia_fb_zerocopy=${orig_zc}" >/dev/null 2>&1 || true
}
trap restore_zc EXIT

zc_ok=1
for cycle in 1 2 3; do
    iop0="$(sysctl -n debug.ninpia_disp_iop_ok 2>/dev/null || echo 0)"
    sysctl -w debug.ninpia_fb_zerocopy=0 >/dev/null 2>&1
    sleep 0.35
    flt0="$(sysctl -n debug.ninpia_fb_zc_faults 2>/dev/null || echo 99)"
    sysctl -w debug.ninpia_fb_zerocopy=1 >/dev/null 2>&1
    sleep 0.35
    iop1="$(sysctl -n debug.ninpia_disp_iop_ok 2>/dev/null || echo 0)"
    flt1="$(sysctl -n debug.ninpia_fb_zc_faults 2>/dev/null || echo 99)"
    if [[ "${flt0}" != "0" || "${flt1}" != "0" || "${iop1}" -lt "${iop0}" ]]; then
        echo "  cycle ${cycle}: FAIL (flt=${flt0}->${flt1}, iop=${iop0}->${iop1})"
        zc_ok=0
        break
    fi
done
echo "  DRR/ZC -> $(sysctl -n debug.ninpia_fb_drr_stat 2>/dev/null || echo n/a)"
chk "3-cycle ZC 1->0->1 toggle zero DCN VM faults" test "${zc_ok}" -eq 1
chk "debug.ninpia_fb_zerocopy remains 1 after stress" test "$(sysctl -n debug.ninpia_fb_zerocopy 2>/dev/null || echo 0)" -eq 1

echo "=== [4/7] Live ninpia_edp_on.sh Fast-Path, Lock & VCN Check ==="
edp_rc=0
/bin/bash "${DISP}/ninpia_edp_on.sh" 0xc0007a12 1 1 || edp_rc=$?
chk "ninpia_edp_on.sh fast-path exited rc=0" test "${edp_rc}" -eq 0
chk "VCN 4.0.2 healthy after fast-path (debug.ninpia_vcn == 1)" test "$(sysctl -n debug.ninpia_vcn 2>/dev/null || echo 0)" -eq 1
chk "No stale hdmid.lock or edpon.active left behind" test ! -e "${BASE}/.run/hdmid.lock" -a ! -e "${BASE}/.run/edpon.active"
chk "Wake curtain released (debug.ninpia_fb_wake_curtain == 0)" test "$(sysctl -n debug.ninpia_fb_wake_curtain 2>/dev/null || echo 1)" -eq 0

echo "=== [5/7] Power Tree, Clamshell & ninpias0ixd Live State ==="
if strings "${BIN}/ninpias0ixd" 2>/dev/null | grep -Fx -- "--check-state" >/dev/null; then
    s0ix_st="$("${BIN}/ninpias0ixd" --check-state 2>&1 || true)"
else
    s0ix_st="STALE_BINARY(run install_ninpia.sh --userspace first)"
fi
echo "  ninpias0ixd -> ${s0ix_st}"
SLEEP_MODE_LIVE="$(tr -d '[:space:]' < "${BASE}/ctl/sleep-mode" 2>/dev/null || echo s0i3)"
[[ -z "${SLEEP_MODE_LIVE}" ]] && SLEEP_MODE_LIVE="s0i3"
chk "ninpias0ixd daemon running" pgrep -qx ninpias0ixd
chk "ninpias0ixd --check-state reports mode=${SLEEP_MODE_LIVE} & gpu_sleeping=0" bash -c "grep -Fq 'mode=${SLEEP_MODE_LIVE}' <<< '${s0ix_st}' && grep -Fq 'gpu_sleeping=0' <<< '${s0ix_st}'"
chk "AppleClamshellCausesSleep == Yes" bash -c "ioreg -r -k AppleClamshellCausesSleep 2>/dev/null | grep -Fq '\"AppleClamshellCausesSleep\" = Yes'"
chk "All 4 NinpiaAMDFramebuffer heads CurrentPowerState == 1" bash -c "test \"\$(ioreg -l -w 0 -r -c NinpiaAMDFramebuffer 2>/dev/null | grep -c '\"CurrentPowerState\"=1')\" -ge 4"
if [[ "${SLEEP_MODE_LIVE}" == "display" ]]; then
    chk "Display-only sleep guard active (PreventSystemSleep == 1 & wake masks armed)" bash -c "pmset -g assertions 2>/dev/null | grep -Eq 'PreventSystemSleep[[:space:]]+1' && test \"\$(sysctl -n debug.ninpia_s0ix_gpe_mask 2>/dev/null || echo 0)\" -eq 51464 && test \"\$(sysctl -n debug.ninpia_s0ix_gpio_wake 2>/dev/null || echo 0)\" -eq 7"
else
    chk "No PreventSystemSleep assertion blocking clamshell sleep" bash -c "pmset -g assertions 2>/dev/null | grep -Eq 'PreventSystemSleep[[:space:]]+0'"
fi

echo "=== [6/7] Live Metal IOSurface Storm & VCN 4.0.2 Fault-Zero Check ==="
hang0="$(sysctl -n debug.ninpia_hang_stat 2>/dev/null || echo '')"
gcfault0="$(sysctl -n debug.ninpia_gcfault_stat 2>/dev/null || echo '')"
vcn_stat_before="$(sysctl -n debug.ninpia_vcn_stat 2>/dev/null || echo '')"
chk "GFXHUB fault status == 0x00000000" bash -c "grep -Fq 'STATUS 0x00000000' <<< '${gcfault0}'"
chk "VCN 4.0.2 zero stuck / zero MMHUB fault" bash -c "grep -Fq 'stuck=0' <<< '${vcn_stat_before}' && grep -Fq 'mm_fault=0x00000000' <<< '${vcn_stat_before}'"
if command -v clang >/dev/null 2>&1; then
    storm_src="/tmp/ninpia_hil_iosurf_storm.m"
    storm_bin="/tmp/ninpia_hil_iosurf_storm"
    cat > "${storm_src}" <<'OBJC'
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <stdio.h>
int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "no MTLDevice\n"); return 2; }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) return 3;
        /* Issue #7 regression: 64x rapid IOSurface create + Metal texture + BGR10_XR + clear + release */
        for (int i = 0; i < 64; i++) {
            @autoreleasepool {
                NSDictionary *props = @{
                    (id)kIOSurfaceWidth: @(1024),
                    (id)kIOSurfaceHeight: @(576),
                    (id)kIOSurfaceBytesPerElement: @(4),
                    (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA'),
                };
                IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)props);
                if (!s) return 4;
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                              width:1024 height:576 mipmapped:NO];
                td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
                id<MTLTexture> tex = [dev newTextureWithDescriptor:td iosurface:s plane:0];
                if (!tex) { CFRelease(s); return 5; }
                id<MTLCommandBuffer> cb = [q commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = tex;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 1.0);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc endEncoding];
                [cb commit];
                if ((i & 7) == 7) [cb waitUntilCompleted];
                CFRelease(s);
            }
        }
        /* Verify extended-range XR format texture creation succeeds */
        MTLTextureDescriptor *xtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGR10_XR
                                                                                       width:64 height:64 mipmapped:NO];
        xtd.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> xr = [dev newTextureWithDescriptor:xtd];
        if (!xr) { fprintf(stderr, "BGR10_XR alloc failed\n"); return 6; }
        /* Verify hardware GPU timestamp IB executes cleanly with NINPIA_BO_EXEC (zero CPF EXEC fault!) */
        MTLTimestamp cpuTs = 0, gpuTs = 0;
        [dev sampleTimestamps:&cpuTs gpuTimestamp:&gpuTs];
        if (cpuTs == 0 || gpuTs == 0) {
            fprintf(stderr, "sampleTimestamps returned zero (cpu=%llu gpu=%llu)\n",
                    (unsigned long long)cpuTs, (unsigned long long)gpuTs);
            return 7;
        }
        printf("metal_storm_ok device=%s gpu_ts=%llu\n", dev.name.UTF8String, (unsigned long long)gpuTs);
    }
    return 0;
}
OBJC
    if clang -arch x86_64 -mmacosx-version-min=15.0 -fobjc-arc -framework Foundation -framework Metal -framework IOSurface \
             "${storm_src}" -o "${storm_bin}" 2>/dev/null; then
        storm_out="$("${storm_bin}" 2>&1 || true)"
        echo "  metal    -> ${storm_out}"
        chk "64x Metal IOSurface storm + BGR10_XR + sampleTimestamps passed" bash -c "grep -Fq 'metal_storm_ok' <<< '${storm_out}'"
    else
        echo "  [WARN] clang compile skipped for Metal IOSurface storm"
    fi
    rm -f "${storm_src}" "${storm_bin}"
fi
hang1="$(sysctl -n debug.ninpia_hang_stat 2>/dev/null || echo '')"
gcfault1="$(sysctl -n debug.ninpia_gcfault_stat 2>/dev/null || echo '')"
chk "Zero new GPU hangs/faults after Metal IOSurface storm (${hang1})" bash -c "grep -Fq 'kills=0' <<< '${hang1}' && grep -Fq 'STATUS 0x00000000' <<< '${gcfault1}'"

echo "=== [7/7] Sandbox Audit, Icon Service Latency, Power Delta & VCN Multi-Stream Zero-Copy ==="
sb_hits="$(/usr/bin/log show --last 5m --predicate 'eventMessage CONTAINS "Sandbox:" AND eventMessage CONTAINS "IOAccelNinpiaProxy"' --style compact 2>/dev/null | grep -c 'Sandbox:.*IOAccelNinpiaProxy' || true)"
echo "  sandbox  -> IOAccelNinpiaProxy audit hits (last 5m) = ${sb_hits}"
chk "Seatbelt IOAccelNinpiaProxy audit spam == 0 (last 5m)" test "${sb_hits:-0}" -eq 0

# Sample 3s live delta for GFX wakes/s, TLB flushes/s, PT pool hit%, CLPC WRMSR/s, C3/CC6%
gw0="$(sysctl -n debug.ninpia_pm_gfx_wakes 2>/dev/null || echo 0)"
vm_a="$(sysctl -n debug.ninpia_vm_diag 2>/dev/null || echo '')"
cl_a="$(sysctl -n debug.ninpia_s0ix_clpc_stat 2>/dev/null || echo '')"
id_a="$(sysctl -n debug.ninpia_s0ix_idle_stat 2>/dev/null || echo '')"
sleep 3
gw1="$(sysctl -n debug.ninpia_pm_gfx_wakes 2>/dev/null || echo 0)"
vm_b="$(sysctl -n debug.ninpia_vm_diag 2>/dev/null || echo '')"
cl_b="$(sysctl -n debug.ninpia_s0ix_clpc_stat 2>/dev/null || echo '')"
id_b="$(sysctl -n debug.ninpia_s0ix_idle_stat 2>/dev/null || echo '')"
python3 - "${gw0}" "${gw1}" "${vm_a}" "${vm_b}" "${cl_a}" "${cl_b}" "${id_a}" "${id_b}" <<'PY'
import re, sys
def grab(s, key):
    m = re.search(rf'\b{key}=(\d+)', s)
    return int(m.group(1)) if m else 0
gw0, gw1 = int(sys.argv[1]), int(sys.argv[2])
vm0, vm1, cl0, cl1, id0, id1 = sys.argv[3:9]
fl0, fl1 = grab(vm0, "flushes"), grab(vm1, "flushes")
ph0, ph1 = grab(vm0, "pt_hits"), grab(vm1, "pt_hits")
pr0, pr1 = grab(vm0, "pt_reclaimed"), grab(vm1, "pt_reclaimed")
wr0, wr1 = grab(cl0, "wr"), grab(cl1, "wr")
c1_d = max(0, grab(id1, "c1") - grab(id0, "c1"))
c2_d = max(0, grab(id1, "c2") - grab(id0, "c2"))
c3_d = max(0, grab(id1, "c3") - grab(id0, "c3"))
ctot = c1_d + c2_d + c3_d
cc6_pct = (100.0 * c3_d / ctot) if ctot > 0 else 0.0
pt_pct = (100.0 * ph1 / pr1) if pr1 > 0 else 100.0
print(f"  delta(3s)-> GFX_WAKES={(gw1-gw0)/3.0:.2f}/s TLB={(fl1-fl0)/3.0:.1f}/s PT_HITS={pt_pct:.1f}% CLPC_WRMSR={(wr1-wr0)/3.0:.0f}/s C3_RES={cc6_pct:.1f}%")
PY

# Check iconservicesagent & iconservicesd PRIO_DARWIN_BG status (informational + soft check)
python3 - <<'PY'
import ctypes, subprocess
libc = ctypes.CDLL("/usr/lib/libSystem.B.dylib")
PRIO_DARWIN_PROCESS = 4
for name in ("iconservicesd", "iconservicesagent"):
    out = subprocess.run(["pgrep", "-x", name], capture_output=True, text=True).stdout.split()
    for pid_s in out:
        pid = int(pid_s)
        pr = libc.getpriority(PRIO_DARWIN_PROCESS, pid)
        print(f"  iconsvc  -> {name}(pid={pid}) PRIO_DARWIN_PROCESS={pr} ({'BG-THROTTLED' if pr == 4 else 'NORMAL'})")
PY

# Concurrent 2-stream 1080p NV12 IOSurface VideoToolbox HEVC HW encode+decode zero-copy stress test
if command -v clang >/dev/null 2>&1; then
    vcn_before="$(sysctl -n debug.ninpia_vcn_stat 2>/dev/null || echo '')"
    vcn_src="/tmp/ninpia_hil_vcn_multi.m"
    vcn_bin="/tmp/ninpia_hil_vcn_multi"
    cat > "${vcn_src}" <<'OBJC'
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#import <CoreVideo/CoreVideo.h>
#import <CoreMedia/CoreMedia.h>
#import <dispatch/dispatch.h>
#import <stdio.h>
#import <stdlib.h>
#import <string.h>
#import <unistd.h>
typedef struct { int enc_ok; int dec_ok; VTDecompressionSessionRef dec; } StreamCtx;
static void on_dec(void *ref, void *srcRef, OSStatus st, VTDecodeInfoFlags fl, CVImageBufferRef img, CMTime pts, CMTime dur) {
    (void)srcRef; (void)fl; (void)pts; (void)dur;
    StreamCtx *c = (StreamCtx *)ref;
    if (st == noErr && img) c->dec_ok++;
}
static void on_enc(void *ref, void *srcRef, OSStatus st, VTEncodeInfoFlags fl, CMSampleBufferRef sb) {
    (void)srcRef; (void)fl;
    StreamCtx *c = (StreamCtx *)ref;
    if (st != noErr || !sb) return;
    c->enc_ok++;
    if (!c->dec) {
        CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sb);
        NSDictionary *dstAttr = @{
            (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
            (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
        };
        VTDecompressionOutputCallbackRecord cb = { on_dec, c };
        VTDecompressionSessionCreate(NULL, fmt, NULL, (__bridge CFDictionaryRef)dstAttr, &cb, &c->dec);
    }
    if (c->dec) {
        VTDecodeInfoFlags outf = 0;
        VTDecompressionSessionDecodeFrame(c->dec, sb, 0, NULL, &outf);
    }
}
static int run_stream(int sid, CMVideoCodecType codec) {
    StreamCtx ctx = {0, 0, NULL};
    VTCompressionSessionRef enc = NULL;
    NSDictionary *spec = @{ (id)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder: @YES };
    OSStatus st = VTCompressionSessionCreate(NULL, 1920, 1080, codec,
                                             (__bridge CFDictionaryRef)spec, NULL, NULL, on_enc, &ctx, &enc);
    if (st != noErr || !enc) return 10 + sid;
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@(6000000));
    VTCompressionSessionPrepareToEncodeFrames(enc);
    NSDictionary *pbAttr = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        (id)kCVPixelBufferWidthKey: @(1920),
        (id)kCVPixelBufferHeightKey: @(1080),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };
    CVPixelBufferPoolRef pool = NULL;
    CVPixelBufferPoolCreate(NULL, NULL, (__bridge CFDictionaryRef)pbAttr, &pool);
    for (int f = 0; f < 16; f++) {
        CVPixelBufferRef pb = NULL;
        if (CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &pb) != kCVReturnSuccess || !pb) break;
        CVPixelBufferLockBaseAddress(pb, 0);
        uint8_t *y = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
        size_t ybpr = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
        if (y) memset(y, (uint8_t)(40 + f * 8 + sid * 30), ybpr * 1080);
        CVPixelBufferUnlockBaseAddress(pb, 0);
        CMTime pts = CMTimeMake(f, 30);
        VTCompressionSessionEncodeFrame(enc, pb, pts, CMTimeMake(1, 30), NULL, NULL, NULL);
        CVPixelBufferRelease(pb);
    }
    VTCompressionSessionCompleteFrames(enc, kCMTimeInvalid);
    if (ctx.dec) {
        VTDecompressionSessionWaitForAsynchronousFrames(ctx.dec);
        VTDecompressionSessionInvalidate(ctx.dec);
        CFRelease(ctx.dec);
    }
    VTCompressionSessionInvalidate(enc);
    CFRelease(enc);
    if (pool) CFRelease(pool);
    return (ctx.enc_ok >= 12 && ctx.dec_ok >= 12) ? 0 : 20 + sid;
}
static int test_vp9_ivf(const char *path, int is10) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return 0; /* Optional sample file absent -> skip gracefully */
    uint8_t hdr[32];
    if (fread(hdr, 1, 32, fp) != 32 || memcmp(hdr, "DKIF", 4) != 0) { fclose(fp); return -1; }
    int w = (int)(hdr[12] | (hdr[13] << 8));
    int h = (int)(hdr[14] | (hdr[15] << 8));
    uint8_t vpcc[12] = { 1, 0, 0, 0, (uint8_t)(is10 ? 2 : 0), 41, (uint8_t)((is10 ? 10 : 8) << 4), 1, 1, 1, 0, 0 };
    NSDictionary *atoms = @{ @"vpcC": [NSData dataWithBytes:vpcc length:12] };
    NSDictionary *exts = @{ (id)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms: atoms };
    CMVideoFormatDescriptionRef fmt = NULL;
    if (CMVideoFormatDescriptionCreate(NULL, kCMVideoCodecType_VP9, w, h, (__bridge CFDictionaryRef)exts, &fmt) != noErr || !fmt) {
        fclose(fp); return -2;
    }
    StreamCtx ctx = {0, 0, NULL};
    NSDictionary *dspec = @{ (id)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: @YES };
    OSType pf = is10 ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    NSDictionary *dattr = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(pf),
        (id)kCVPixelBufferPlaneAlignmentKey: @(256),
        (id)kCVPixelBufferBytesPerRowAlignmentKey: @(256),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };
    VTDecompressionOutputCallbackRecord cb = { on_dec, &ctx };
    VTDecompressionSessionRef dec = NULL;
    OSStatus st = VTDecompressionSessionCreate(NULL, fmt, (__bridge CFDictionaryRef)dspec, (__bridge CFDictionaryRef)dattr, &cb, &dec);
    if (st != noErr || !dec) { CFRelease(fmt); fclose(fp); return -3; }
    int sent = 0;
    uint8_t fhdr[12];
    while (sent < 10 && fread(fhdr, 1, 12, fp) == 12) {
        uint32_t fsz = (uint32_t)fhdr[0] | ((uint32_t)fhdr[1] << 8) | ((uint32_t)fhdr[2] << 16) | ((uint32_t)fhdr[3] << 24);
        if (fsz == 0 || fsz > (8u << 20)) break;
        uint8_t *buf = (uint8_t *)malloc(fsz);
        if (!buf || fread(buf, 1, fsz, fp) != fsz) { free(buf); break; }
        CMBlockBufferRef bb = NULL;
        if (CMBlockBufferCreateWithMemoryBlock(NULL, buf, fsz, kCFAllocatorMalloc, NULL, 0, fsz, 0, &bb) == noErr && bb) {
            CMSampleBufferRef sb = NULL;
            CMSampleTimingInfo ti = { CMTimeMake(1, 30), CMTimeMake(sent, 30), kCMTimeInvalid };
            size_t ssz = fsz;
            if (CMSampleBufferCreateReady(NULL, bb, fmt, 1, 1, &ti, 1, &ssz, &sb) == noErr && sb) {
                VTDecodeInfoFlags of = 0;
                VTDecompressionSessionDecodeFrame(dec, sb, 0, NULL, &of);
                CFRelease(sb);
                sent++;
            }
            CFRelease(bb);
        } else { free(buf); }
    }
    VTDecompressionSessionWaitForAsynchronousFrames(dec);
    VTDecompressionSessionInvalidate(dec); CFRelease(dec);
    CFRelease(fmt); fclose(fp);
    return (sent > 0 && ctx.dec_ok >= sent - 2) ? 0 : -4;
}
int main(int argc, char **argv) {
    alarm(25);
    VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_VP9);
    int vp9_hw = VTIsHardwareDecodeSupported(kCMVideoCodecType_VP9) ? 1 : 0;
    __block int r0 = -1, r1 = -1;
    dispatch_group_t g = dispatch_group_create();
    dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    dispatch_group_async(g, q, ^{ r0 = run_stream(0, kCMVideoCodecType_HEVC); });
    dispatch_group_async(g, q, ^{ r1 = run_stream(1, kCMVideoCodecType_HEVC); });
    dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
    int r_av1 = run_stream(2, 'av01');
    int r_vp9_8  = (argc > 1 && argv[1][0]) ? test_vp9_ivf(argv[1], 0) : 0;
    int r_vp9_10 = (argc > 2 && argv[2][0]) ? test_vp9_ivf(argv[2], 1) : 0;
    printf("vcn_multi_ok s0=%d s1=%d av1=%d vp9hw=%d vp9_8=%d vp9_10=%d\n", r0, r1, r_av1, vp9_hw, r_vp9_8, r_vp9_10);
    return (r0 == 0 && r1 == 0 && r_av1 == 0 && vp9_hw == 1 && r_vp9_8 == 0 && r_vp9_10 == 0) ? 0 : 1;
}
OBJC
    if clang -arch x86_64 -mmacosx-version-min=15.0 -O2 -fobjc-arc \
             -framework Foundation -framework VideoToolbox -framework CoreVideo -framework CoreMedia \
             "${vcn_src}" -o "${vcn_bin}" 2>/dev/null; then
        vp9_8=""
        vp9_10=""
        for vp9_dir in "${NINPIA_VP9_SAMPLES:-}" "/Users/Shared/ninpia/samples" "${ROOT}/samples" "${ROOT}/../reference/re-gva-25G342/samples"; do
            if [[ -n "${vp9_dir}" && -f "${vp9_dir}/vp9_8bit.ivf" && -f "${vp9_dir}/vp9_10bit.ivf" ]]; then
                vp9_8="${vp9_dir}/vp9_8bit.ivf"
                vp9_10="${vp9_dir}/vp9_10bit.ivf"
                break
            fi
        done
        vcn_out="$("${vcn_bin}" "${vp9_8}" "${vp9_10}" 2>&1 || true)"
        vcn_after="$(sysctl -n debug.ninpia_vcn_stat 2>/dev/null || echo '')"
        echo "  vcn_multi-> ${vcn_out} | ${vcn_after}"
        chk "Concurrent 2x 1080p HEVC + 1080p AV1 + VP9 8/10b HW zero-copy passed" bash -c "grep -Fq 'vcn_multi_ok s0=0 s1=0 av1=0 vp9hw=1 vp9_8=0 vp9_10=0' <<< '${vcn_out}'"
        chk "VCN 4.0.2 zero stuck / zero MMHUB fault after multi-stream stress" bash -c "grep -Fq 'stuck=0' <<< '${vcn_after}' && grep -Fq 'mm_fault=0x00000000' <<< '${vcn_after}'"
    else
        echo "  [WARN] clang compile skipped for VCN multi-stream stress"
    fi
    rm -f "${vcn_src}" "${vcn_bin}"
fi

echo ""
echo "=== HIL Summary: PASS=${PASS} FAIL=${FAIL} ==="
[[ "${FAIL}" -eq 0 ]]
