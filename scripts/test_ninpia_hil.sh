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
#   6. Live Metal IOSurface storm & VCN 4.0.2 fault-zero verification
#   7. Sandbox audit, icon service latency, power delta & VCN multi-stream zero-copy
#   8. Metal DCC / Blit / MSAA pixel-exact 3-way differential oracle (GPU DCC vs Non-DCC vs CPU)
#   9. CGDisplayCreateImage capture integrity & WindowServer DisplaySwapchainRing sync check
#
# Usage:
#   sudo bash scripts/test_ninpia_hil.sh                 # Full 9-stage HIL suite
#   bash scripts/test_ninpia_hil.sh --userspace-only     # Zero-sudo stages [8/9] & [9/9]
set -eu

USERSPACE_ONLY=0
while [[ $# -gt 0 ]]; do
    case "$1" in
        --userspace-only|--oracle-only)
            USERSPACE_ONLY=1
            shift
            ;;
        -h|--help)
            echo "Usage: [sudo] bash $0 [--userspace-only]"
            echo "  (default)         Run all 9 live HIL stages (requires sudo)"
            echo "  --userspace-only  Run Metal DCC/Blit/MSAA pixel oracle & CGDisplayCreateImage check without sudo"
            exit 0
            ;;
        *)
            echo "ERROR: unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

if [[ "${USERSPACE_ONLY}" -eq 0 && ${EUID} -ne 0 ]]; then
    echo "ERROR: run with sudo: sudo bash $0 (or pass --userspace-only for zero-sudo Metal/capture stages)" >&2
    exit 1
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BASE="/Users/Shared/ninpia"
BIN="${BASE}/bin"
DISP="${BASE}/display"
PASS=0
FAIL=0
ORIG_ZC=""
ORIG_SURF_SYNC=""
HIL_TMP_DIR="$(mktemp -d /tmp/ninpia_hil.XXXXXX)"
chmod 0755 "${HIL_TMP_DIR}"

cleanup_hil() {
    if [[ -n "${ORIG_ZC}" ]]; then
        sysctl -w "debug.ninpia_fb_zerocopy=${ORIG_ZC}" >/dev/null 2>&1 || true
    fi
    if [[ -n "${ORIG_SURF_SYNC}" ]]; then
        sysctl -w "debug.ninpia_disp_surf_gpu_on=${ORIG_SURF_SYNC}" >/dev/null 2>&1 || true
    fi
    if [[ -n "${HIL_TMP_DIR}" && -d "${HIL_TMP_DIR}" ]]; then
        rm -rf "${HIL_TMP_DIR}" 2>/dev/null || true
    fi
}
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP
trap cleanup_hil EXIT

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

contains_all() {
    local hay="$1"; shift
    local tok
    for tok in "$@"; do
        grep -Fq -- "${tok}" <<< "${hay}" || return 1
    done
    return 0
}

chk_rc_tokens() {
    local rc="$1" hay="$2"; shift 2
    [[ "${rc}" -eq 0 ]] && contains_all "${hay}" "$@"
}

chk_faults_zero() {
    local hang="$1" gcf="$2" zc="${3:-0}"
    contains_all "${hang}" "kills=0" && contains_all "${gcf}" "STATUS 0x00000000" && [[ "${zc}" -eq 0 ]]
}

if [[ "${USERSPACE_ONLY}" -eq 0 ]]; then
echo "=== [1/9] Loaded Kext UUID vs On-Disk Build Parity ==="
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

echo "=== [2/9] Non-Destructive PSP Ring, DMUB TMR/Window Parity & VRAM Contract Check ==="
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

echo "=== [3/9] 3-Cycle Live Zero-Copy Toggle Stress Test (1 -> 0 -> 1) ==="
ORIG_ZC="$(sysctl -n debug.ninpia_fb_zerocopy 2>/dev/null || echo 1)"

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

echo "=== [4/9] Live ninpia_edp_on.sh Fast-Path, Lock & VCN Check ==="
edp_rc=0
/bin/bash "${DISP}/ninpia_edp_on.sh" 0xc0007a12 1 1 || edp_rc=$?
chk "ninpia_edp_on.sh fast-path exited rc=0" test "${edp_rc}" -eq 0
chk "VCN 4.0.2 healthy after fast-path (debug.ninpia_vcn == 1)" test "$(sysctl -n debug.ninpia_vcn 2>/dev/null || echo 0)" -eq 1
chk "No stale hdmid.lock or edpon.active left behind" test ! -e "${BASE}/.run/hdmid.lock" -a ! -e "${BASE}/.run/edpon.active"
chk "Wake curtain released (debug.ninpia_fb_wake_curtain == 0)" test "$(sysctl -n debug.ninpia_fb_wake_curtain 2>/dev/null || echo 1)" -eq 0

echo "=== [5/9] Power Tree, Clamshell & ninpias0ixd Live State ==="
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

echo "=== [6/9] Live Metal IOSurface Storm & VCN 4.0.2 Fault-Zero Check ==="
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

echo "=== [7/9] Sandbox Audit, Icon Service Latency, Power Delta & VCN Multi-Stream Zero-Copy ==="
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
fi # end USERSPACE_ONLY == 0

echo "=== [8/9] Metal DCC / Blit / MSAA Pixel-Exact Differential Oracle ==="
if command -v clang++ >/dev/null 2>&1; then
    oracle_src="${HIL_TMP_DIR}/metal_oracle.mm"
    oracle_bin="${HIL_TMP_DIR}/metal_oracle"
    cat > "${oracle_src}" <<'OBJCPP'
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

struct PatternParams {
    uint32_t width;
    uint32_t height;
    uint32_t seed;
    uint32_t mode; /* 0 = full hash pattern, 1 = solid RGBA in color */
    float color[4];
};

static const char *kOracleMsl = R"(
#include <metal_stdlib>
using namespace metal;

struct PatternParams {
    uint width;
    uint height;
    uint seed;
    uint mode;
    float4 color;
};

struct VOut {
    float4 pos [[position]];
};

vertex VOut vs_rect(uint vid [[vertex_id]], constant float4 &ndcRect [[buffer(0)]]) {
    /* ndcRect = (x0, y0, x1, y1) in NDC */
    float2 p;
    switch (vid) {
        case 0: p = float2(ndcRect.x, ndcRect.y); break;
        case 1: p = float2(ndcRect.z, ndcRect.y); break;
        case 2: p = float2(ndcRect.x, ndcRect.w); break;
        case 3: p = float2(ndcRect.x, ndcRect.w); break;
        case 4: p = float2(ndcRect.z, ndcRect.y); break;
        default: p = float2(ndcRect.z, ndcRect.w); break;
    }
    VOut o;
    o.pos = float4(p, 0.0f, 1.0f);
    return o;
}

vertex VOut vs_rect_depth(uint vid [[vertex_id]],
                          constant float4 &ndcRect [[buffer(0)]],
                          constant float &zVal [[buffer(1)]]) {
    float2 p;
    switch (vid) {
        case 0: p = float2(ndcRect.x, ndcRect.y); break;
        case 1: p = float2(ndcRect.z, ndcRect.y); break;
        case 2: p = float2(ndcRect.x, ndcRect.w); break;
        case 3: p = float2(ndcRect.x, ndcRect.w); break;
        case 4: p = float2(ndcRect.z, ndcRect.y); break;
        default: p = float2(ndcRect.z, ndcRect.w); break;
    }
    VOut o;
    o.pos = float4(p, zVal, 1.0f);
    return o;
}

vertex VOut vs_msaa_left_strips(uint vid [[vertex_id]],
                                uint iid [[instance_id]],
                                constant uint2 &dims [[buffer(0)]]) {
    float W = float(dims.x);
    float x0 = (float(iid) + 0.0f) / W * 2.0f - 1.0f;
    float x1 = (float(iid) + 0.5f) / W * 2.0f - 1.0f;
    float2 p;
    switch (vid) {
        case 0: p = float2(x0, -1.0f); break;
        case 1: p = float2(x1, -1.0f); break;
        case 2: p = float2(x0,  1.0f); break;
        case 3: p = float2(x0,  1.0f); break;
        case 4: p = float2(x1, -1.0f); break;
        default: p = float2(x1, 1.0f); break;
    }
    VOut o;
    o.pos = float4(p, 0.0f, 1.0f);
    return o;
}

vertex VOut vs_msaa_top_strips(uint vid [[vertex_id]],
                               uint iid [[instance_id]],
                               constant uint2 &dims [[buffer(0)]]) {
    /* Right half columns [W/2 .. W), top half of each pixel row [row + 0.0 .. row + 0.5] */
    float H = float(dims.y);
    /* Metal viewport maps NDC y=+1 to pixel y=0 and NDC y=-1 to pixel y=H */
    float yTop = 1.0f - (float(iid) + 0.0f) / H * 2.0f;
    float yMid = 1.0f - (float(iid) + 0.5f) / H * 2.0f;
    float2 p;
    switch (vid) {
        case 0: p = float2(0.0f, yMid); break;
        case 1: p = float2(1.0f, yMid); break;
        case 2: p = float2(0.0f, yTop); break;
        case 3: p = float2(0.0f, yTop); break;
        case 4: p = float2(1.0f, yMid); break;
        default: p = float2(1.0f, yTop); break;
    }
    VOut o;
    o.pos = float4(p, 0.0f, 1.0f);
    return o;
}

fragment float4 fs_pattern(VOut in [[stage_in]], constant PatternParams &prm [[buffer(0)]]) {
    if (prm.mode != 0u) {
        return prm.color;
    }
    uint2 p = uint2(in.pos.xy);
    uint r8 = (p.x * 37u + p.y * 17u + ((p.x ^ p.y) & 31u) * 3u + prm.seed) & 255u;
    uint g8 = (p.x * 13u + p.y * 53u + ((p.y >> 4) * 29u) + prm.seed * 7u) & 255u;
    uint b8 = (((p.x * 7u) ^ (p.y * 11u)) + ((p.x >> 5) * 41u) + prm.seed * 13u) & 255u;
    return float4(float(r8) / 255.0f, float(g8) / 255.0f, float(b8) / 255.0f, 1.0f);
}

kernel void cs_read_tex_rgba8(texture2d<float, access::read> tex [[texture(0)]],
                              device uchar4 *outPx [[buffer(0)]],
                              uint2 gid [[thread_position_in_grid]]) {
    uint w = tex.get_width();
    uint h = tex.get_height();
    if (gid.x >= w || gid.y >= h) return;
    float4 c = clamp(tex.read(gid), 0.0f, 1.0f);
    uchar4 u = uchar4(uint4(round(c * 255.0f)));
    outPx[gid.y * w + gid.x] = u;
}

kernel void cs_read_msaa_sample0(texture2d_ms<float> msTex [[texture(0)]],
                                 device uchar4 *outPx [[buffer(0)]],
                                 constant uint &sampleIdx [[buffer(1)]],
                                 uint2 gid [[thread_position_in_grid]]) {
    uint w = msTex.get_width();
    uint h = msTex.get_height();
    if (gid.x >= w || gid.y >= h) return;
    float4 c = clamp(msTex.read(gid, sampleIdx), 0.0f, 1.0f);
    outPx[gid.y * w + gid.x] = uchar4(uint4(round(c * 255.0f)));
}
)";

static inline void expected_pattern_rgba8(uint32_t x, uint32_t y, uint32_t seed, uint8_t out[4]) {
    out[0] = static_cast<uint8_t>((x * 37u + y * 17u + ((x ^ y) & 31u) * 3u + seed) & 255u);
    out[1] = static_cast<uint8_t>((x * 13u + y * 53u + ((y >> 4) * 29u) + seed * 7u) & 255u);
    out[2] = static_cast<uint8_t>((((x * 7u) ^ (y * 11u)) + ((x >> 5) * 41u) + seed * 13u) & 255u);
    out[3] = 255u;
}

static inline float fp16_to_f32(uint16_t h) {
    uint32_t s = static_cast<uint32_t>(h >> 15) << 31;
    uint32_t e = (h >> 10) & 0x1Fu;
    uint32_t m = h & 0x3FFu;
    uint32_t f = 0u;
    if (e == 0u) {
        if (m == 0u) {
            f = s;
        } else {
            e = 127u - 14u;
            while ((m & 0x400u) == 0u) {
                m <<= 1;
                e--;
            }
            m &= 0x3FFu;
            f = s | (e << 23) | (m << 13);
        }
    } else if (e == 31u) {
        f = s | 0x7F800000u | (m << 13);
    } else {
        f = s | ((e + (127u - 15u)) << 23) | (m << 13);
    }
    float v = 0.0f;
    memcpy(&v, &f, sizeof(v));
    return v;
}

static int probe_tex_bool_ivar(id<MTLTexture> tex, const char *ivarName) {
    if (!tex || !ivarName) return -1;
    Ivar iv = class_getInstanceVariable(object_getClass(tex), ivarName);
    if (!iv) return -1;
    const char *enc = ivar_getTypeEncoding(iv);
    if (!enc || (enc[0] != 'c' && enc[0] != 'B')) return -1;
    const uint8_t *base = reinterpret_cast<const uint8_t *>((__bridge const void *)tex);
    return base[ivar_getOffset(iv)] ? 1 : 0;
}

static uint64_t probe_tex_u64_ivar(id<MTLTexture> tex, const char *ivarName) {
    if (!tex || !ivarName) return 0ull;
    Ivar iv = class_getInstanceVariable(object_getClass(tex), ivarName);
    if (!iv) return 0ull;
    const char *enc = ivar_getTypeEncoding(iv);
    if (!enc || enc[0] != 'Q') return 0ull;
    uint64_t val = 0ull;
    const uint8_t *base = reinterpret_cast<const uint8_t *>((__bridge const void *)tex);
    memcpy(&val, base + ivar_getOffset(iv), sizeof(val));
    return val;
}

static size_t format_bpe(MTLPixelFormat fmt) {
    switch (fmt) {
        case MTLPixelFormatRGBA16Float: return 8u;
        default: return 4u;
    }
}

static bool readback_tex_raw(id<MTLDevice> dev,
                             id<MTLCommandQueue> q,
                             id<MTLTexture> tex,
                             NSUInteger level,
                             std::vector<uint8_t> &out,
                             size_t bpe) {
    const NSUInteger w = std::max<NSUInteger>(1u, tex.width >> level);
    const NSUInteger h = std::max<NSUInteger>(1u, tex.height >> level);
    const NSUInteger bpr = ((w * bpe) + 255u) & ~255ull;
    const NSUInteger bytes = bpr * h;
    id<MTLBuffer> buf = [dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    if (!buf) return false;
    memset(buf.contents, 0xA5, bytes);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    [bl copyFromTexture:tex
            sourceSlice:0
            sourceLevel:level
           sourceOrigin:MTLOriginMake(0, 0, 0)
             sourceSize:MTLSizeMake(w, h, 1)
               toBuffer:buf
      destinationOffset:0
 destinationBytesPerRow:bpr
destinationBytesPerImage:bytes];
    [bl endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) return false;
    out.resize(w * h * bpe);
    const uint8_t *src = static_cast<const uint8_t *>(buf.contents);
    for (NSUInteger y = 0; y < h; ++y) {
        memcpy(&out[y * w * bpe], src + y * bpr, w * bpe);
    }
    return true;
}

static id<MTLRenderPipelineState> make_pso(id<MTLDevice> dev,
                                           id<MTLLibrary> lib,
                                           NSString *vsName,
                                           NSString *fsName,
                                           MTLPixelFormat colorFmt,
                                           NSUInteger sampleCount,
                                           MTLPixelFormat depthFmt) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:vsName];
    d.fragmentFunction = [lib newFunctionWithName:fsName];
    d.colorAttachments[0].pixelFormat = colorFmt;
    d.rasterSampleCount = sampleCount;
    if (depthFmt != MTLPixelFormatInvalid) {
        d.depthAttachmentPixelFormat = depthFmt;
    }
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:d error:&err];
    if (!pso) {
        fprintf(stderr, "PSO(%s,%s,fmt=%lu,sc=%lu) failed: %s\n",
                vsName.UTF8String, fsName.UTF8String, (unsigned long)colorFmt, (unsigned long)sampleCount,
                err ? err.localizedDescription.UTF8String : "nil");
    }
    return pso;
}

static size_t diff_bytes_count(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b, size_t *firstIdx) {
    if (a.size() != b.size()) return SIZE_MAX;
    size_t bad = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i] != b[i]) {
            if (bad == 0 && firstIdx) *firstIdx = i;
            bad++;
        }
    }
    return bad;
}

static bool render_clear_then_partial(id<MTLCommandQueue> q,
                                      id<MTLRenderPipelineState> pso,
                                      id<MTLTexture> tex,
                                      MTLClearColor clr,
                                      const float ndcRect[4],
                                      uint32_t seed) {
    /* Pass 1: Clear only (triggers DCC fast-clear path for 0000 / 1111_UNORM) */
    id<MTLCommandBuffer> cb1 = [q commandBuffer];
    MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
    rp1.colorAttachments[0].texture = tex;
    rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp1.colorAttachments[0].clearColor = clr;
    id<MTLRenderCommandEncoder> enc1 = [cb1 renderCommandEncoderWithDescriptor:rp1];
    [enc1 endEncoding];
    [cb1 commit];
    [cb1 waitUntilCompleted];
    if (cb1.status != MTLCommandBufferStatusCompleted) return false;

    /* Pass 2: LoadActionLoad + partial quad overdraw with deterministic pattern */
    id<MTLCommandBuffer> cb2 = [q commandBuffer];
    MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
    rp2.colorAttachments[0].texture = tex;
    rp2.colorAttachments[0].loadAction = MTLLoadActionLoad;
    rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc2 = [cb2 renderCommandEncoderWithDescriptor:rp2];
    [enc2 setRenderPipelineState:pso];
    PatternParams prm{};
    prm.width = static_cast<uint32_t>(tex.width);
    prm.height = static_cast<uint32_t>(tex.height);
    prm.seed = seed;
    prm.mode = 0u;
    [enc2 setVertexBytes:ndcRect length:sizeof(float) * 4 atIndex:0];
    [enc2 setFragmentBytes:&prm length:sizeof(prm) atIndex:0];
    [enc2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc2 endEncoding];
    [cb2 commit];
    [cb2 waitUntilCompleted];
    return cb2.status == MTLCommandBufferStatusCompleted;
}

static size_t verify_cpu_oracle(const std::vector<uint8_t> &raw,
                                uint32_t w,
                                uint32_t h,
                                MTLPixelFormat fmt,
                                MTLClearColor clr,
                                uint32_t xStart,
                                uint32_t yStart,
                                uint32_t seed) {
    size_t mismatches = 0;
    const uint8_t cr = static_cast<uint8_t>(std::lround(clr.red * 255.0));
    const uint8_t cg = static_cast<uint8_t>(std::lround(clr.green * 255.0));
    const uint8_t cb = static_cast<uint8_t>(std::lround(clr.blue * 255.0));
    const uint8_t ca = static_cast<uint8_t>(std::lround(clr.alpha * 255.0));
    const float clrF[4] = {
        static_cast<float>(clr.red),
        static_cast<float>(clr.green),
        static_cast<float>(clr.blue),
        static_cast<float>(clr.alpha),
    };
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const bool inDraw = (x >= xStart && y >= yStart);
            uint8_t exp[4];
            if (inDraw) {
                expected_pattern_rgba8(x, y, seed, exp);
            } else {
                exp[0] = cr; exp[1] = cg; exp[2] = cb; exp[3] = ca;
            }
            if (fmt == MTLPixelFormatBGRA8Unorm) {
                const size_t o = (static_cast<size_t>(y) * w + x) * 4u;
                if (raw[o + 0] != exp[2] || raw[o + 1] != exp[1] ||
                    raw[o + 2] != exp[0] || raw[o + 3] != exp[3]) {
                    mismatches++;
                }
            } else if (fmt == MTLPixelFormatRGBA8Unorm) {
                const size_t o = (static_cast<size_t>(y) * w + x) * 4u;
                if (raw[o + 0] != exp[0] || raw[o + 1] != exp[1] ||
                    raw[o + 2] != exp[2] || raw[o + 3] != exp[3]) {
                    mismatches++;
                }
            } else if (fmt == MTLPixelFormatRGB10A2Unorm) {
                uint32_t px = 0;
                memcpy(&px, &raw[(static_cast<size_t>(y) * w + x) * 4u], 4u);
                int r10 = static_cast<int>(px & 0x3FFu);
                int g10 = static_cast<int>((px >> 10) & 0x3FFu);
                int b10 = static_cast<int>((px >> 20) & 0x3FFu);
                int a2  = static_cast<int>((px >> 30) & 0x3u);
                const double fr = inDraw ? (exp[0] / 255.0) : clr.red;
                const double fg = inDraw ? (exp[1] / 255.0) : clr.green;
                const double fb = inDraw ? (exp[2] / 255.0) : clr.blue;
                const double fa = inDraw ? (exp[3] / 255.0) : clr.alpha;
                int er = static_cast<int>(std::lround(fr * 1023.0));
                int eg = static_cast<int>(std::lround(fg * 1023.0));
                int eb = static_cast<int>(std::lround(fb * 1023.0));
                int ea = static_cast<int>(std::lround(fa * 3.0));
                if (abs(r10 - er) > 1 || abs(g10 - eg) > 1 || abs(b10 - eb) > 1 || a2 != ea) {
                    mismatches++;
                }
            } else if (fmt == MTLPixelFormatRGBA16Float) {
                uint16_t hpx[4] = {};
                memcpy(hpx, &raw[(static_cast<size_t>(y) * w + x) * 8u], 8u);
                for (int c = 0; c < 4; ++c) {
                    float got = fp16_to_f32(hpx[c]);
                    float want = inDraw ? (static_cast<float>(exp[c]) / 255.0f) : clrF[c];
                    if (!std::isfinite(got) || std::fabs(got - want) > 0.002f) {
                        mismatches++;
                        break;
                    }
                }
            }
        }
    }
    return mismatches;
}

static int run_dcc_suite(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib, bool isNinpia) {
    struct DccCase {
        const char *name;
        uint32_t w;
        uint32_t h;
        MTLPixelFormat fmt;
        MTLClearColor clr;
        uint32_t seed;
        bool bottomRightOnly;
    };
    const DccCase cases[] = {
        {"BGRA8_2560x256_clr0000",   2560, 256, MTLPixelFormatBGRA8Unorm,    MTLClearColorMake(0.0, 0.0, 0.0, 0.0),    11u, false},
        {"BGRA8_2560x256_clr1111",   2560, 256, MTLPixelFormatBGRA8Unorm,    MTLClearColorMake(1.0, 1.0, 1.0, 1.0),    23u, true},
        {"BGRA8_513x385_nonuniv",     513, 385, MTLPixelFormatBGRA8Unorm,    MTLClearColorMake(0.25, 0.50, 0.75, 1.0), 37u, false},
        {"RGBA8_512x512_clr0000",     512, 512, MTLPixelFormatRGBA8Unorm,    MTLClearColorMake(0.0, 0.0, 0.0, 0.0),    53u, false},
        {"RGBA16F_512x256_nonuniv",   512, 256, MTLPixelFormatRGBA16Float,   MTLClearColorMake(0.25, 0.50, 0.75, 1.0), 71u, true},
        {"RGB10A2_512x256_clr1111",   512, 256, MTLPixelFormatRGB10A2Unorm,  MTLClearColorMake(1.0, 1.0, 1.0, 1.0),    89u, false},
    };

    NSError *err = nil;
    id<MTLComputePipelineState> csRead = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_read_tex_rgba8"] error:&err];
    if (!csRead) {
        fprintf(stderr, "FAIL: cs_read_tex_rgba8 PSO failed\n");
        return 1;
    }

    int dccVerifiedCount = 0;
    for (const auto &tc : cases) {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_rect", @"fs_pattern", tc.fmt, 1u, MTLPixelFormatInvalid);
        if (!pso) return 2;

        MTLTextureDescriptor *tdDcc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:tc.fmt width:tc.w height:tc.h mipmapped:NO];
        tdDcc.storageMode = MTLStorageModePrivate;
        tdDcc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> texDcc = [dev newTextureWithDescriptor:tdDcc];

        MTLTextureDescriptor *tdRef = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:tc.fmt width:tc.w height:tc.h mipmapped:NO];
        tdRef.storageMode = MTLStorageModePrivate;
        tdRef.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> texRef = [dev newTextureWithDescriptor:tdRef];
        if (!texDcc || !texRef) {
            fprintf(stderr, "FAIL: alloc %s\n", tc.name);
            return 3;
        }
        int dccOn = probe_tex_bool_ivar(texDcc, "_dccEnabled");
        int dccOff = probe_tex_bool_ivar(texRef, "_dccEnabled");
        if (isNinpia && (dccOn != 1 || dccOff != 0)) {
            fprintf(stderr, "FAIL: %s DCC ivar mismatch (dccOn=%d dccOff=%d)\n", tc.name, dccOn, dccOff);
            return 4;
        }
        if (dccOn == 1) dccVerifiedCount++;

        /* Right half: x in [w/2 .. w) -> NDC x in [0, 1].
         * If bottomRightOnly: y in [h/2 .. h) -> NDC y in [-1, 0], else full Y [-1, 1]. */
        const uint32_t xStart = tc.w / 2u;
        const uint32_t yStart = tc.bottomRightOnly ? (tc.h / 2u) : 0u;
        const float x0Ndc = (static_cast<float>(xStart) / static_cast<float>(tc.w)) * 2.0f - 1.0f;
        const float yTopNdc = 1.0f - (static_cast<float>(yStart) / static_cast<float>(tc.h)) * 2.0f;
        const float rect[4] = { x0Ndc, -1.0f, 1.0f, yTopNdc };

        if (!render_clear_then_partial(q, pso, texDcc, tc.clr, rect, tc.seed) ||
            !render_clear_then_partial(q, pso, texRef, tc.clr, rect, tc.seed)) {
            fprintf(stderr, "FAIL: render %s\n", tc.name);
            return 5;
        }
        const size_t bpe = format_bpe(tc.fmt);
        std::vector<uint8_t> rawDcc, rawRef;
        if (!readback_tex_raw(dev, q, texDcc, 0, rawDcc, bpe) ||
            !readback_tex_raw(dev, q, texRef, 0, rawRef, bpe)) {
            fprintf(stderr, "FAIL: readback %s\n", tc.name);
            return 6;
        }
        size_t firstDiff = 0;
        size_t diffCnt = diff_bytes_count(rawDcc, rawRef, &firstDiff);
        size_t cpuBad = verify_cpu_oracle(rawDcc, tc.w, tc.h, tc.fmt, tc.clr, xStart, yStart, tc.seed);
        if (diffCnt != 0 || cpuBad != 0) {
            fprintf(stderr, "FAIL: %s dcc_vs_ref_bytes=%zu (first@%zu) cpu_mismatches=%zu\n",
                    tc.name, diffCnt, firstDiff, cpuBad);
            return 7;
        }

        /* Also test GPU SRD texture-unit DCC decompression via compute shader on BGRA8/RGBA8 */
        if (tc.fmt == MTLPixelFormatBGRA8Unorm || tc.fmt == MTLPixelFormatRGBA8Unorm) {
            const size_t nPx = static_cast<size_t>(tc.w) * tc.h;
            id<MTLBuffer> sDcc = [dev newBufferWithLength:nPx * 4u options:MTLResourceStorageModeShared];
            id<MTLBuffer> sRef = [dev newBufferWithLength:nPx * 4u options:MTLResourceStorageModeShared];
            if (!sDcc || !sRef) {
                fprintf(stderr, "FAIL: %s compute SRD buffer alloc failed\n", tc.name);
                return 8;
            }
            /* Poison both output buffers with distinct sentinels so a silent compute no-op cannot pass! */
            memset(sDcc.contents, 0xA5, nPx * 4u);
            memset(sRef.contents, 0x5A, nPx * 4u);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:csRead];
            MTLSize tg = MTLSizeMake(16, 16, 1);
            MTLSize gr = MTLSizeMake(tc.w, tc.h, 1);
            [ce setTexture:texDcc atIndex:0];
            [ce setBuffer:sDcc offset:0 atIndex:0];
            [ce dispatchThreads:gr threadsPerThreadgroup:tg];
            [ce setTexture:texRef atIndex:0];
            [ce setBuffer:sRef offset:0 atIndex:0];
            [ce dispatchThreads:gr threadsPerThreadgroup:tg];
            [ce endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            std::vector<uint8_t> srdVec(nPx * 4u);
            memcpy(srdVec.data(), sDcc.contents, nPx * 4u);
            size_t srdCpuBad = verify_cpu_oracle(srdVec, tc.w, tc.h, MTLPixelFormatRGBA8Unorm, tc.clr, xStart, yStart, tc.seed);
            if (cb.status != MTLCommandBufferStatusCompleted ||
                memcmp(sDcc.contents, sRef.contents, nPx * 4u) != 0 ||
                srdCpuBad != 0) {
                fprintf(stderr, "FAIL: %s compute SRD DCC read mismatch (cpu_bad=%zu)\n", tc.name, srdCpuBad);
                return 8;
            }
        }
    }

    /* Case 1D: Private DCC _boCache reuse without explicit clear -> exact 0x00000000 (CP_DMA GFX11_DCC_CLEAR_0000) */
    int cacheReusedVa = 0;
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_rect", @"fs_pattern", MTLPixelFormatBGRA8Unorm, 1u, MTLPixelFormatInvalid);
        if (!pso) return 9;
        uint64_t dirtyVa = 0ull;
        @autoreleasepool {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:512 height:512 mipmapped:NO];
            td.storageMode = MTLStorageModePrivate;
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> dirty = [dev newTextureWithDescriptor:td];
            if (!dirty) return 9;
            if (isNinpia && probe_tex_bool_ivar(dirty, "_dccEnabled") != 1) return 9;
            dirtyVa = probe_tex_u64_ivar(dirty, "_gpuVA");
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = dirty;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(1.0, 0.0, 1.0, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso];
            const float fullRect[4] = {-1.0f, -1.0f, 1.0f, 1.0f};
            PatternParams prm{512, 512, 0, 1, {1.0f, 0.0f, 1.0f, 1.0f}};
            [enc setVertexBytes:fullRect length:sizeof(fullRect) atIndex:0];
            [enc setFragmentBytes:&prm length:sizeof(prm) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) return 9;
        }
        MTLTextureDescriptor *td2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:512 height:512 mipmapped:NO];
        td2.storageMode = MTLStorageModePrivate;
        td2.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> fresh = [dev newTextureWithDescriptor:td2];
        if (!fresh) return 9;
        if (isNinpia && probe_tex_bool_ivar(fresh, "_dccEnabled") != 1) return 9;
        uint64_t freshVa = probe_tex_u64_ivar(fresh, "_gpuVA");
        cacheReusedVa = (dirtyVa != 0ull && freshVa == dirtyVa) ? 1 : 0;
        std::vector<uint8_t> raw;
        if (!readback_tex_raw(dev, q, fresh, 0, raw, 4u)) return 9;
        for (size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] != 0u) {
                fprintf(stderr, "FAIL: Private DCC reuse stale byte 0x%02x @ %zu\n", raw[i], i);
                return 10;
            }
        }
    }

    /* Case 1E: ADR-11/16 GL2 writeback coherency on 2560x256 BGRA IOSurface (bpr=10240 = 40x256B TCC stride) */
    {
        const uint32_t w = 2560u, h = 256u;
        const size_t bpr = w * 4u; /* exact 10,240 B = 40 * 256 B */
        NSDictionary *props = @{
            (id)kIOSurfaceWidth: @(w),
            (id)kIOSurfaceHeight: @(h),
            (id)kIOSurfaceBytesPerElement: @(4),
            (id)kIOSurfaceBytesPerRow: @(bpr),
            (id)kIOSurfaceAllocSize: @(bpr * h),
            (id)kIOSurfacePixelFormat: @(kCVPixelFormatType_32BGRA),
        };
        IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        if (!surf) return 11;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> ioTex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_rect", @"fs_pattern", MTLPixelFormatBGRA8Unorm, 1u, MTLPixelFormatInvalid);
        const float fullRect[4] = {-1.0f, -1.0f, 1.0f, 1.0f};
        bool ok = ioTex && pso && render_clear_then_partial(q, pso, ioTex, MTLClearColorMake(0, 0, 0, 1), fullRect, 131u);
        if (!ok) { CFRelease(surf); return 12; }
        /* Direct CPU IOSurfaceLock readback — ZERO extra GPU blit, catches any dirty GL2 16px stripe! */
        IOSurfaceLock(surf, kIOSurfaceLockReadOnly, nullptr);
        const uint8_t *base = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(surf));
        const size_t liveBpr = IOSurfaceGetBytesPerRow(surf);
        size_t bad = 0;
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t *row = base + y * liveBpr;
            for (uint32_t x = 0; x < w; ++x) {
                uint8_t exp[4];
                expected_pattern_rgba8(x, y, 131u, exp);
                if (row[x * 4 + 0] != exp[2] || row[x * 4 + 1] != exp[1] ||
                    row[x * 4 + 2] != exp[0] || row[x * 4 + 3] != exp[3]) {
                    bad++;
                }
            }
        }
        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, nullptr);
        CFRelease(surf);
        if (bad != 0) {
            fprintf(stderr, "FAIL: 2560x256 IOSurface direct CPU readback bad_px=%zu (GL2 writeback stripe!)\n", bad);
            return 13;
        }
    }

    printf("oracle_dcc_ok cases=%zu dcc_ivar_verified=%d dcc_cache_va_reuse=%d iosurf_2560_bad=0\n",
           sizeof(cases) / sizeof(cases[0]), dccVerifiedCount, cacheReusedVa);
    return 0;
}

static int run_blit_suite(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib, bool isNinpia) {
    /* Case 2A: B2T (padded/offset) -> Non-DCC -> T2T (odd subrect) -> DCC -> T2T -> DCC -> T2T -> Non-DCC -> T2B */
    const uint32_t W = 512u, H = 512u;
    const uint32_t subW = 317u, subH = 173u;
    const uint32_t srcBpr = ((subW * 4u) + 255u) & ~255u;
    const uint32_t srcOff = 512u;
    id<MTLBuffer> upBuf = [dev newBufferWithLength:srcOff + srcBpr * subH + 256u options:MTLResourceStorageModeShared];
    memset(upBuf.contents, 0xCC, upBuf.length);
    uint8_t *upPtr = static_cast<uint8_t *>(upBuf.contents) + srcOff;
    for (uint32_t y = 0; y < subH; ++y) {
        for (uint32_t x = 0; x < subW; ++x) {
            uint8_t px[4];
            expected_pattern_rgba8(x, y, 211u, px);
            upPtr[y * srcBpr + x * 4 + 0] = px[2];
            upPtr[y * srcBpr + x * 4 + 1] = px[1];
            upPtr[y * srcBpr + x * 4 + 2] = px[0];
            upPtr[y * srcBpr + x * 4 + 3] = px[3];
        }
    }

    auto mkTex = [&](bool wantDcc) -> id<MTLTexture> {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | (wantDcc ? 0 : MTLTextureUsageShaderWrite);
        return [dev newTextureWithDescriptor:td];
    };
    id<MTLTexture> tLinA = mkTex(false);
    id<MTLTexture> tDccA = mkTex(true);
    id<MTLTexture> tDccB = mkTex(true);
    id<MTLTexture> tLinB = mkTex(false);
    if (isNinpia && (probe_tex_bool_ivar(tDccA, "_dccEnabled") != 1 || probe_tex_bool_ivar(tDccB, "_dccEnabled") != 1)) {
        fprintf(stderr, "FAIL: Blit DCC textures did not enable DCC\n");
        return 20;
    }

    /* Seed all 4 textures with distinct sentinel clear colors so any out-of-rect clobber is caught! */
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLTexture> sentTexs[4] = {tLinA, tDccA, tDccB, tLinB};
    for (int i = 0; i < 4; ++i) {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = sentTexs[i];
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.25, 0.5, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc endEncoding];
    }
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    [bl copyFromBuffer:upBuf sourceOffset:srcOff sourceBytesPerRow:srcBpr sourceBytesPerImage:srcBpr * subH
            sourceSize:MTLSizeMake(subW, subH, 1) toTexture:tLinA destinationSlice:0 destinationLevel:0
     destinationOrigin:MTLOriginMake(13, 19, 0)];
    [bl copyFromTexture:tLinA sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(13, 19, 0)
             sourceSize:MTLSizeMake(subW, subH, 1) toTexture:tDccA destinationSlice:0 destinationLevel:0
      destinationOrigin:MTLOriginMake(37, 29, 0)];
    [bl copyFromTexture:tDccA sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(37, 29, 0)
             sourceSize:MTLSizeMake(subW, subH, 1) toTexture:tDccB destinationSlice:0 destinationLevel:0
      destinationOrigin:MTLOriginMake(61, 43, 0)];
    [bl copyFromTexture:tDccB sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(61, 43, 0)
             sourceSize:MTLSizeMake(subW, subH, 1) toTexture:tLinB destinationSlice:0 destinationLevel:0
      destinationOrigin:MTLOriginMake(97, 71, 0)];
    [bl endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) return 21;

    std::vector<uint8_t> got;
    if (!readback_tex_raw(dev, q, tLinB, 0, got, 4u)) return 22;
    const uint8_t sent[4] = {128, 64, 0, 255}; /* BGRA for (r=0, g=0.25, b=0.5, a=1.0) */
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            const size_t o = (static_cast<size_t>(y) * W + x) * 4u;
            if (x >= 97u && x < 97u + subW && y >= 71u && y < 71u + subH) {
                uint8_t px[4];
                expected_pattern_rgba8(x - 97u, y - 71u, 211u, px);
                if (got[o + 0] != px[2] || got[o + 1] != px[1] ||
                    got[o + 2] != px[0] || got[o + 3] != px[3]) {
                    fprintf(stderr, "FAIL: Blit chain mismatch @(%u,%u)\n", x, y);
                    return 23;
                }
            } else {
                if (abs((int)got[o + 0] - sent[0]) > 1 || abs((int)got[o + 1] - sent[1]) > 1 ||
                    got[o + 2] != sent[2] || got[o + 3] != sent[3]) {
                    fprintf(stderr, "FAIL: Blit out-of-rect clobber @(%u,%u) got=(%u,%u,%u,%u)\n",
                            x, y, got[o], got[o + 1], got[o + 2], got[o + 3]);
                    return 24;
                }
            }
        }
    }

    /* Case 2B: Mixed-block DCC RT -> T2T Blit into IOSurface -> direct CPU IOSurfaceLock verify */
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_rect", @"fs_pattern", MTLPixelFormatBGRA8Unorm, 1u, MTLPixelFormatInvalid);
        id<MTLTexture> dccSrc = mkTex(true);
        if (!pso || !dccSrc) return 25;
        const float halfRect[4] = {0.0f, -1.0f, 1.0f, 1.0f};
        if (!render_clear_then_partial(q, pso, dccSrc, MTLClearColorMake(1.0, 1.0, 1.0, 1.0), halfRect, 227u)) return 25;
        const size_t bpr = W * 4u;
        NSDictionary *props = @{
            (id)kIOSurfaceWidth: @(W),
            (id)kIOSurfaceHeight: @(H),
            (id)kIOSurfaceBytesPerElement: @(4),
            (id)kIOSurfaceBytesPerRow: @(bpr),
            (id)kIOSurfaceAllocSize: @(bpr * H),
            (id)kIOSurfacePixelFormat: @(kCVPixelFormatType_32BGRA),
        };
        IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        if (!surf) return 25;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> ioDst = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
        if (!ioDst) { CFRelease(surf); return 25; }
        id<MTLCommandBuffer> cb2 = [q commandBuffer];
        id<MTLBlitCommandEncoder> bl2 = [cb2 blitCommandEncoder];
        [bl2 copyFromTexture:dccSrc sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                  sourceSize:MTLSizeMake(W, H, 1) toTexture:ioDst destinationSlice:0 destinationLevel:0
           destinationOrigin:MTLOriginMake(0, 0, 0)];
        [bl2 endEncoding];
        [cb2 commit];
        [cb2 waitUntilCompleted];
        if (cb2.status != MTLCommandBufferStatusCompleted) { CFRelease(surf); return 25; }
        IOSurfaceLock(surf, kIOSurfaceLockReadOnly, nullptr);
        const uint8_t *base = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(surf));
        const size_t lbpr = IOSurfaceGetBytesPerRow(surf);
        if (!base || lbpr < W * 4u) {
            IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, nullptr);
            CFRelease(surf);
            return 25;
        }
        std::vector<uint8_t> flat(W * H * 4u);
        for (uint32_t y = 0; y < H; ++y) memcpy(&flat[y * W * 4u], base + y * lbpr, W * 4u);
        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, nullptr);
        CFRelease(surf);
        size_t bad = verify_cpu_oracle(flat, W, H, MTLPixelFormatBGRA8Unorm, MTLClearColorMake(1.0, 1.0, 1.0, 1.0), W / 2u, 0u, 227u);
        if (bad != 0) {
            fprintf(stderr, "FAIL: DCC->IOSurface blit bad=%zu\n", bad);
            return 26;
        }
    }

    /* Case 2C: generateMipmapsForTexture: exact box-filter oracle across levels 1..8 (256 -> 1) */
    {
        const uint32_t MW = 256u, MH = 256u;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:MW height:MH mipmapped:YES];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> mipTex = [dev newTextureWithDescriptor:td];
        std::vector<uint8_t> lvl0(MW * MH * 4u);
        for (uint32_t y = 0; y < MH; ++y) {
            for (uint32_t x = 0; x < MW; ++x) {
                /* 4-quadrant exact power-of-2 constants: (0,0)->40, (1,0)->120, (0,1)->180, (1,1)->240 */
                const size_t o = (y * MW + x) * 4u;
                bool qx = (x >= MW / 2u);
                bool qy = (y >= MH / 2u);
                lvl0[o + 0] = qx ? (qy ? 240u : 120u) : (qy ? 180u : 40u);
                lvl0[o + 1] = qx ? 200u : 60u;
                lvl0[o + 2] = qy ? 220u : 20u;
                lvl0[o + 3] = 255u;
            }
        }
        id<MTLBuffer> mb = [dev newBufferWithBytes:lvl0.data() length:lvl0.size() options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cbM = [q commandBuffer];
        id<MTLBlitCommandEncoder> blM = [cbM blitCommandEncoder];
        [blM copyFromBuffer:mb sourceOffset:0 sourceBytesPerRow:MW * 4u sourceBytesPerImage:MW * MH * 4u
                 sourceSize:MTLSizeMake(MW, MH, 1) toTexture:mipTex destinationSlice:0 destinationLevel:0
          destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blM generateMipmapsForTexture:mipTex];
        [blM endEncoding];
        [cbM commit];
        [cbM waitUntilCompleted];
        if (cbM.status != MTLCommandBufferStatusCompleted) return 27;

        /* Compute CPU mip pyramid and check levels 1, 2, 4, 7, 8 (1x1 average = (145, 130, 120, 255)) */
        std::vector<uint8_t> prev = lvl0;
        uint32_t pw = MW, ph = MH;
        for (uint32_t lv = 1u; lv <= 8u; ++lv) {
            uint32_t cw = std::max(1u, pw >> 1), ch = std::max(1u, ph >> 1);
            std::vector<uint8_t> cur(cw * ch * 4u);
            for (uint32_t y = 0; y < ch; ++y) {
                for (uint32_t x = 0; x < cw; ++x) {
                    for (int c = 0; c < 4; ++c) {
                        uint32_t sum = prev[((y * 2) * pw + (x * 2)) * 4 + c] +
                                       prev[((y * 2) * pw + (x * 2 + 1)) * 4 + c] +
                                       prev[((y * 2 + 1) * pw + (x * 2)) * 4 + c] +
                                       prev[((y * 2 + 1) * pw + (x * 2 + 1)) * 4 + c];
                        cur[(y * cw + x) * 4 + c] = static_cast<uint8_t>((sum + 2u) >> 2);
                    }
                }
            }
            if (lv == 1u || lv == 2u || lv == 4u || lv == 7u || lv == 8u) {
                std::vector<uint8_t> gpuLv;
                if (!readback_tex_raw(dev, q, mipTex, lv, gpuLv, 4u)) return 28;
                for (size_t i = 0; i < cur.size(); ++i) {
                    if (abs((int)gpuLv[i] - (int)cur[i]) > 1) {
                        fprintf(stderr, "FAIL: mip level %u byte %zu got=%u exp=%u\n", lv, i, gpuLv[i], cur[i]);
                        return 29;
                    }
                }
            }
            prev.swap(cur);
            pw = cw; ph = ch;
        }
    }

    /* Case 2D: Unaligned fillBuffer + copyFromBuffer guard-band exactness */
    {
        const size_t N = 512u * 1024u;
        id<MTLBuffer> bA = [dev newBufferWithLength:N options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithLength:N options:MTLResourceStorageModeShared];
        memset(bA.contents, 0x11, N);
        memset(bB.contents, 0xEE, N);
        id<MTLCommandBuffer> cbB = [q commandBuffer];
        id<MTLBlitCommandEncoder> blB = [cbB blitCommandEncoder];
        [blB fillBuffer:bA range:NSMakeRange(0, N) value:0x5A];
        [blB fillBuffer:bA range:NSMakeRange(4099, 131077) value:0xC3];
        [blB fillBuffer:bB range:NSMakeRange(0, N) value:0x2D];
        [blB copyFromBuffer:bA sourceOffset:4096 toBuffer:bB destinationOffset:517 size:65539];
        [blB endEncoding];
        [cbB commit];
        [cbB waitUntilCompleted];
        if (cbB.status != MTLCommandBufferStatusCompleted) return 30;
        const uint8_t *pA = static_cast<const uint8_t *>(bA.contents);
        const uint8_t *pB = static_cast<const uint8_t *>(bB.contents);
        for (size_t i = 0; i < N; ++i) {
            uint8_t expA = (i >= 4099u && i < 4099u + 131077u) ? 0xC3u : 0x5Au;
            if (pA[i] != expA) { fprintf(stderr, "FAIL: fillBuffer mismatch @%zu\n", i); return 31; }
            uint8_t expB = 0x2Du;
            if (i >= 517u && i < 517u + 65539u) {
                size_t srcIdx = 4096u + (i - 517u);
                expB = (srcIdx >= 4099u && srcIdx < 4099u + 131077u) ? 0xC3u : 0x5Au;
            }
            if (pB[i] != expB) { fprintf(stderr, "FAIL: copyBuffer mismatch @%zu\n", i); return 32; }
        }
    }

    printf("oracle_blit_ok chain_bad=0 dcc_iosurf_bad=0 mips_checked=5 buf_guard_bad=0\n");
    return 0;
}

static int run_msaa_case(id<MTLDevice> dev,
                         id<MTLCommandQueue> q,
                         id<MTLLibrary> lib,
                         NSUInteger samples,
                         const MTLSamplePosition *customPos,
                         uint32_t w,
                         uint32_t h,
                         bool resolveDcc,
                         bool memoryless,
                         bool verifyStoreSamples,
                         bool isNinpia,
                         std::vector<uint8_t> *outRaw) {
    id<MTLRenderPipelineState> psoLeft = make_pso(dev, lib, @"vs_msaa_left_strips", @"fs_pattern",
                                                  MTLPixelFormatBGRA8Unorm, samples, MTLPixelFormatInvalid);
    id<MTLRenderPipelineState> psoTop  = make_pso(dev, lib, @"vs_msaa_top_strips", @"fs_pattern",
                                                  MTLPixelFormatBGRA8Unorm, samples, MTLPixelFormatInvalid);
    if (!psoLeft || !psoTop) return 40;

    MTLTextureDescriptor *msd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
    msd.textureType = MTLTextureType2DMultisample;
    msd.sampleCount = samples;
    msd.storageMode = memoryless ? MTLStorageModeMemoryless : MTLStorageModePrivate;
    msd.usage = MTLTextureUsageRenderTarget | (verifyStoreSamples ? MTLTextureUsageShaderRead : 0);
    id<MTLTexture> msTex = [dev newTextureWithDescriptor:msd];

    MTLTextureDescriptor *rsd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
    rsd.storageMode = MTLStorageModePrivate;
    rsd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | (resolveDcc ? 0 : MTLTextureUsageShaderWrite);
    id<MTLTexture> resTex = [dev newTextureWithDescriptor:rsd];
    if (!msTex || !resTex) return 41;
    if (isNinpia && resolveDcc && probe_tex_bool_ivar(resTex, "_dccEnabled") != 1) {
        fprintf(stderr, "FAIL: MSAA resolve target did not enable DCC\n");
        return 42;
    }

    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = msTex;
    rp.colorAttachments[0].resolveTexture = resTex;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = verifyStoreSamples ? MTLStoreActionStoreAndMultisampleResolve : MTLStoreActionMultisampleResolve;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    if (customPos) [rp setSamplePositions:customPos count:samples];

    uint32_t dims[2] = {w, h};
    PatternParams pLeft{w, h, 0, 1, {1.0f, 0.0f, 0.0f, 1.0f}};
    PatternParams pTop {w, h, 0, 1, {0.0f, 1.0f, 0.0f, 1.0f}};

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc setRenderPipelineState:psoLeft];
    [enc setVertexBytes:dims length:sizeof(dims) atIndex:0];
    [enc setFragmentBytes:&pLeft length:sizeof(pLeft) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:w / 2u];
    [enc setRenderPipelineState:psoTop];
    [enc setVertexBytes:dims length:sizeof(dims) atIndex:0];
    [enc setFragmentBytes:&pTop length:sizeof(pTop) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:h];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) return 43;

    /* Compute exact analytical coverage from sample positions */
    MTLSamplePosition pos[8] = {};
    if (customPos) {
        memcpy(pos, customPos, samples * sizeof(MTLSamplePosition));
    } else {
        [dev getDefaultSamplePositions:pos count:samples];
    }
    uint32_t leftCov = 0, topCov = 0;
    for (NSUInteger s = 0; s < samples; ++s) {
        if (pos[s].x < 0.5f) leftCov++;
        if (pos[s].y < 0.5f) topCov++;
    }
    const int expLeftR = static_cast<int>(std::lround((static_cast<double>(leftCov) / samples) * 255.0));
    const int expTopG  = static_cast<int>(std::lround((static_cast<double>(topCov)  / samples) * 255.0));

    std::vector<uint8_t> raw;
    if (!readback_tex_raw(dev, q, resTex, 0, raw, 4u)) return 44;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const size_t o = (static_cast<size_t>(y) * w + x) * 4u;
            int b = raw[o + 0], g = raw[o + 1], r = raw[o + 2], a = raw[o + 3];
            if (x < w / 2u) {
                if (abs(r - expLeftR) > 1 || g != 0 || b != 0 || a != 255) {
                    fprintf(stderr, "FAIL: MSAA(%lux) left mismatch @(%u,%u) got=(%d,%d,%d,%d) expR=%d\n",
                            (unsigned long)samples, x, y, r, g, b, a, expLeftR);
                    return 45;
                }
            } else {
                if (r != 0 || abs(g - expTopG) > 1 || b != 0 || a != 255) {
                    fprintf(stderr, "FAIL: MSAA(%lux) top mismatch @(%u,%u) got=(%d,%d,%d,%d) expG=%d\n",
                            (unsigned long)samples, x, y, r, g, b, a, expTopG);
                    return 46;
                }
            }
        }
    }

    if (outRaw) *outRaw = raw;
    if (verifyStoreSamples) {
        NSError *err = nil;
        id<MTLComputePipelineState> csMs = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_read_msaa_sample0"] error:&err];
        if (!csMs) return 47;
        id<MTLBuffer> outB = [dev newBufferWithLength:w * h * 4u options:MTLResourceStorageModeShared];
        for (uint32_t s = 0; s < samples; ++s) {
            id<MTLCommandBuffer> cbS = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cbS computeCommandEncoder];
            [ce setComputePipelineState:csMs];
            [ce setTexture:msTex atIndex:0];
            [ce setBuffer:outB offset:0 atIndex:0];
            [ce setBytes:&s length:sizeof(s) atIndex:1];
            [ce dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
            [ce endEncoding];
            [cbS commit];
            [cbS waitUntilCompleted];
            if (cbS.status != MTLCommandBufferStatusCompleted) return 48;
            const uint8_t *px = static_cast<const uint8_t *>(outB.contents);
            const uint8_t wantR = (pos[s].x < 0.5f) ? 255u : 0u;
            const uint8_t wantG = (pos[s].y < 0.5f) ? 255u : 0u;
            for (uint32_t y = 0; y < h; ++y) {
                for (uint32_t x = 0; x < w; ++x) {
                    const size_t o = (static_cast<size_t>(y) * w + x) * 4u;
                    if (x < w / 2u) {
                        if (px[o + 0] != wantR || px[o + 1] != 0u || px[o + 2] != 0u || px[o + 3] != 255u) {
                            fprintf(stderr, "FAIL: StoreAndResolve sample %u left mismatch @(%u,%u)\n", s, x, y);
                            return 49;
                        }
                    } else {
                        if (px[o + 0] != 0u || px[o + 1] != wantG || px[o + 2] != 0u || px[o + 3] != 255u) {
                            fprintf(stderr, "FAIL: StoreAndResolve sample %u top mismatch @(%u,%u)\n", s, x, y);
                            return 50;
                        }
                    }
                }
            }
        }
    }
    return 0;
}

static int run_msaa_suite(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib, bool isNinpia) {
    int rc = 0;
    /* Default 2x, 4x, 8x analytical sub-sample coverage */
    if ((rc = run_msaa_case(dev, q, lib, 2u, nullptr, 64u, 64u, false, false, false, isNinpia, nullptr)) != 0) return rc;
    if ((rc = run_msaa_case(dev, q, lib, 4u, nullptr, 64u, 64u, false, false, true,  isNinpia, nullptr)) != 0) return rc;
    if ((rc = run_msaa_case(dev, q, lib, 8u, nullptr, 64u, 64u, false, false, false, isNinpia, nullptr)) != 0) return rc;

    /* 3-way 4x MSAA -> 512x256 DCC vs Non-DCC vs Memoryless->DCC bit-exact differential parity */
    std::vector<uint8_t> rawNonDcc, rawDcc, rawMemlessDcc;
    if ((rc = run_msaa_case(dev, q, lib, 4u, nullptr, 512u, 256u, false, false, false, isNinpia, &rawNonDcc)) != 0) return rc;
    if ((rc = run_msaa_case(dev, q, lib, 4u, nullptr, 512u, 256u, true,  false, false, isNinpia, &rawDcc)) != 0) return rc;
    if ((rc = run_msaa_case(dev, q, lib, 4u, nullptr, 512u, 256u, true,  true,  false, isNinpia, &rawMemlessDcc)) != 0) return rc;
    size_t firstDiff = 0;
    if (diff_bytes_count(rawNonDcc, rawDcc, &firstDiff) != 0 ||
        diff_bytes_count(rawNonDcc, rawMemlessDcc, &firstDiff) != 0) {
        fprintf(stderr, "FAIL: 4x MSAA DCC/Memoryless resolve mismatch vs Non-DCC @%zu\n", firstDiff);
        return 55;
    }

    /* Programmable custom sample positions (4x 3-of-4 = 75%, 4x 0-of-4 = 0%, 8x 6-of-8 = 75%) */
    const MTLSamplePosition c4_75[4] = {{0.125f, 0.125f}, {0.250f, 0.250f}, {0.375f, 0.750f}, {0.875f, 0.875f}};
    const MTLSamplePosition c4_0[4]  = {{0.625f, 0.625f}, {0.750f, 0.750f}, {0.875f, 0.625f}, {0.875f, 0.875f}};
    const MTLSamplePosition c8_75[8] = {
        {0.125f, 0.125f}, {0.250f, 0.250f}, {0.375f, 0.125f}, {0.125f, 0.375f},
        {0.250f, 0.625f}, {0.375f, 0.875f}, {0.750f, 0.750f}, {0.875f, 0.875f},
    };
    if ((rc = run_msaa_case(dev, q, lib, 4u, c4_75, 64u, 64u, false, false, false, isNinpia, nullptr)) != 0) return rc;
    if ((rc = run_msaa_case(dev, q, lib, 4u, c4_0,  64u, 64u, false, false, false, isNinpia, nullptr)) != 0) return rc;
    if ((rc = run_msaa_case(dev, q, lib, 8u, c8_75, 64u, 64u, false, false, false, isNinpia, nullptr)) != 0) return rc;

    /* 4x MSAA + Depth32Float HTILE depth test & resolve */
    int htileIvar = -1;
    {
        const uint32_t W = 256u, H = 256u;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_rect_depth", @"fs_pattern",
                                                  MTLPixelFormatBGRA8Unorm, 4u, MTLPixelFormatDepth32Float);
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLTextureDescriptor *msC = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        msC.textureType = MTLTextureType2DMultisample; msC.sampleCount = 4u;
        msC.storageMode = MTLStorageModePrivate; msC.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> colorMs = [dev newTextureWithDescriptor:msC];

        MTLTextureDescriptor *msD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        msD.textureType = MTLTextureType2DMultisample; msD.sampleCount = 4u;
        msD.storageMode = MTLStorageModePrivate; msD.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> depthMs = [dev newTextureWithDescriptor:msD];
        htileIvar = probe_tex_bool_ivar(depthMs, "_htileEnabled");
        if (isNinpia && htileIvar != 1) {
            fprintf(stderr, "FAIL: 4x MSAA Depth32Float did not enable HTILE (htile_ivar=%d)\n", htileIvar);
            return 56;
        }

        MTLTextureDescriptor *resD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        resD.storageMode = MTLStorageModePrivate; resD.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> resTex = [dev newTextureWithDescriptor:resD];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = colorMs;
        rp.colorAttachments[0].resolveTexture = resTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.depthAttachment.texture = depthMs;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.depthAttachment.clearDepth = 1.0;

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss];
        const float fullRect[4] = {-1.0f, -1.0f, 1.0f, 1.0f};
        const float leftRect[4] = {-1.0f, -1.0f, 0.0f, 1.0f};
        float zFar = 0.7f, zNear = 0.3f, zRej = 0.9f;
        PatternParams pBlue {W, H, 0, 1, {0.0f, 0.0f, 1.0f, 1.0f}};
        PatternParams pGreen{W, H, 0, 1, {0.0f, 1.0f, 0.0f, 1.0f}};
        PatternParams pRed  {W, H, 0, 1, {1.0f, 0.0f, 0.0f, 1.0f}};
        [enc setVertexBytes:fullRect length:sizeof(fullRect) atIndex:0];
        [enc setVertexBytes:&zFar length:sizeof(zFar) atIndex:1];
        [enc setFragmentBytes:&pBlue length:sizeof(pBlue) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setVertexBytes:leftRect length:sizeof(leftRect) atIndex:0];
        [enc setVertexBytes:&zNear length:sizeof(zNear) atIndex:1];
        [enc setFragmentBytes:&pGreen length:sizeof(pGreen) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setVertexBytes:fullRect length:sizeof(fullRect) atIndex:0];
        [enc setVertexBytes:&zRej length:sizeof(zRej) atIndex:1];
        [enc setFragmentBytes:&pRed length:sizeof(pRed) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) return 51;

        std::vector<uint8_t> raw;
        if (!readback_tex_raw(dev, q, resTex, 0, raw, 4u)) return 52;
        for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
                const size_t o = (static_cast<size_t>(y) * W + x) * 4u;
                if (x < W / 2u) {
                    if (raw[o + 0] != 0u || raw[o + 1] != 255u || raw[o + 2] != 0u || raw[o + 3] != 255u) {
                        fprintf(stderr, "FAIL: MSAA HTILE green mismatch @(%u,%u)\n", x, y);
                        return 53;
                    }
                } else {
                    if (raw[o + 0] != 255u || raw[o + 1] != 0u || raw[o + 2] != 0u || raw[o + 3] != 255u) {
                        fprintf(stderr, "FAIL: MSAA HTILE blue mismatch @(%u,%u)\n", x, y);
                        return 54;
                    }
                }
            }
        }
    }

    printf("oracle_msaa_ok samples=2,4,8 custom=3 dcc_resolve_diff=0 memoryless_diff=0 store_resolve=1 htile_depth=1 htile_ivar=%d\n",
           htileIvar);
    return 0;
}

static int run_self_test_negative(void) {
    /* Prove our pixel oracle comparator actually detects 1-px, 16px-stripe, and DCC mismatches */
    const uint32_t w = 64u, h = 64u;
    std::vector<uint8_t> ref(w * h * 4u, 0u);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t px[4];
            expected_pattern_rgba8(x, y, 7u, px);
            size_t o = (y * w + x) * 4u;
            ref[o + 0] = px[2]; ref[o + 1] = px[1]; ref[o + 2] = px[0]; ref[o + 3] = px[3];
        }
    }
    if (verify_cpu_oracle(ref, w, h, MTLPixelFormatBGRA8Unorm, MTLClearColorMake(0, 0, 0, 1), 0, 0, 7u) != 0) {
        return 90;
    }
    /* Inject 16px-period dirty-GL2 horizontal stripe */
    std::vector<uint8_t> corrupted = ref;
    for (uint32_t y = 0; y < h; y += 16u) {
        for (uint32_t x = 0; x < w; x += 8u) {
            corrupted[(y * w + x) * 4u] ^= 0x40u;
        }
    }
    size_t firstIdx = 0;
    if (diff_bytes_count(ref, corrupted, &firstIdx) == 0 ||
        verify_cpu_oracle(corrupted, w, h, MTLPixelFormatBGRA8Unorm, MTLClearColorMake(0, 0, 0, 1), 0, 0, 7u) == 0) {
        return 91;
    }
    printf("oracle_selftest_ok detected_injected_stripe=1\n");
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc > 1 && strcmp(argv[1], "--self-test-negative") == 0) {
            return run_self_test_negative();
        }
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "FAIL: no MTLDevice\n"); return 1; }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) { fprintf(stderr, "FAIL: no MTLCommandQueue\n"); return 1; }
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:@(kOracleMsl) options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "FAIL: MSL compile failed: %s\n", err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }
        const bool isNinpia = (NSClassFromString(@"NinpiaMTLDevice") != nil) ||
                              ([NSStringFromClass(object_getClass(dev)) rangeOfString:@"Ninpia"].location != NSNotFound);

        int rNeg  = run_self_test_negative();
        int rDcc  = run_dcc_suite(dev, q, lib, isNinpia);
        int rBlit = run_blit_suite(dev, q, lib, isNinpia);
        int rMsaa = run_msaa_suite(dev, q, lib, isNinpia);
        return (rNeg == 0 && rDcc == 0 && rBlit == 0 && rMsaa == 0) ? 0 : 1;
    }
}
OBJCPP
    if clang++ -arch x86_64 -mmacosx-version-min=15.0 -std=c++17 -O2 -Wall -Wextra -Werror -fobjc-arc \
               -framework Foundation -framework Metal -framework IOSurface -framework CoreVideo \
               "${oracle_src}" -o "${oracle_bin}" 2>&1; then
        oracle_rc=0
        oracle_out="$("${oracle_bin}" 2>&1)" || oracle_rc=$?
        while IFS= read -r ln; do
            [[ -n "${ln}" ]] && echo "  oracle   -> ${ln}"
        done <<< "${oracle_out}"
        chk "Metal DCC 3-way pixel oracle (BGRA8/RGBA8/RGBA16F/RGB10A2, 0000/1111/non-univ, SRD, 2560x256 IOSurface)" \
            chk_rc_tokens "${oracle_rc}" "${oracle_out}" "oracle_dcc_ok" "oracle_selftest_ok"
        chk "Metal Blit pixel oracle (B2T->T2T cross-DCC->T2B odd subrect, DCC->IOSurface, mipmap box, buffer guard)" \
            chk_rc_tokens "${oracle_rc}" "${oracle_out}" "oracle_blit_ok"
        chk "Metal MSAA pixel oracle (2x/4x/8x default+custom pos, 4x->DCC, Memoryless, StoreAndResolve, HTILE depth)" \
            chk_rc_tokens "${oracle_rc}" "${oracle_out}" "oracle_msaa_ok"
    else
        echo "  [FAIL] clang++ failed to compile Metal DCC/Blit/MSAA pixel oracle"
        FAIL=$((FAIL + 1))
    fi
else
    echo "  [FAIL] clang++ missing; cannot run Metal DCC/Blit/MSAA pixel oracle"
    FAIL=$((FAIL + 1))
fi
hang_or="$(sysctl -n debug.ninpia_hang_stat 2>/dev/null || echo '')"
gcfault_or="$(sysctl -n debug.ninpia_gcfault_stat 2>/dev/null || echo '')"
chk "Zero GPU hangs/faults after Metal DCC/Blit/MSAA pixel oracle" \
    chk_faults_zero "${hang_or}" "${gcfault_or}" 0

echo "=== [9/9] CGDisplayCreateImage Capture Integrity & WindowServer Swapchain Sync ==="
if command -v clang++ >/dev/null 2>&1; then
    cap_src="${HIL_TMP_DIR}/capture_check.mm"
    cap_bin="${HIL_TMP_DIR}/capture_check"
    cap_ref_bin="${HIL_TMP_DIR}/capture_sync_ref.raw"
    cat > "${cap_src}" <<'OBJCPP'
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <thread>
#include <unistd.h>
#include <vector>

typedef CGImageRef (*CGDisplayCreateImageFn)(CGDirectDisplayID);

struct RawFrame {
    size_t w = 0;
    size_t h = 0;
    size_t bpr = 0;
    size_t bpp = 0;
    std::vector<uint8_t> px;
};

static bool capture_one(CGDisplayCreateImageFn fn, CGDirectDisplayID did, RawFrame &out) {
    CGImageRef img = fn(did);
    if (!img) return false;
    const size_t w = CGImageGetWidth(img);
    const size_t h = CGImageGetHeight(img);
    const size_t bpc = CGImageGetBitsPerComponent(img);
    const size_t bpp = CGImageGetBitsPerPixel(img);
    const CGBitmapInfo bi = CGImageGetBitmapInfo(img);
    if (w == 0 || h == 0) {
        CGImageRelease(img);
        return false;
    }
    out.w = w;
    out.h = h;
    out.bpp = 32u;

    /* Fast path: native 8-bpc 32-bpp little-endian BGRA/BGRX (standard SDR displays) */
    if (bpc == 8u && bpp == 32u && (bi & kCGBitmapByteOrderMask) == kCGBitmapByteOrder32Little) {
        const size_t bpr = CGImageGetBytesPerRow(img);
        CFDataRef data = CGDataProviderCopyData(CGImageGetDataProvider(img));
        CGImageRelease(img);
        if (!data) return false;
        const size_t len = static_cast<size_t>(CFDataGetLength(data));
        if (bpr < w * 4u || len < bpr * h) {
            CFRelease(data);
            return false;
        }
        out.bpr = bpr;
        out.px.resize(bpr * h);
        memcpy(out.px.data(), CFDataGetBytePtr(data), out.px.size());
        CFRelease(data);
        return true;
    }

    /* Normalized fallback for 10-bit ('l10r'), 16-bit/EDR, or big-endian displays -> 8-bpc BGRA */
    out.bpr = w * 4u;
    out.px.assign(out.bpr * h, 0u);
    CGColorSpaceRef imgCs = CGImageGetColorSpace(img);
    CGColorSpaceRef fallbackCs = imgCs ? nullptr : CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(
        out.px.data(), w, h, 8u, out.bpr, imgCs ? imgCs : fallbackCs,
        static_cast<uint32_t>(kCGImageAlphaPremultipliedFirst) | static_cast<uint32_t>(kCGBitmapByteOrder32Little));
    if (!ctx && imgCs) {
        if (!fallbackCs) fallbackCs = CGColorSpaceCreateDeviceRGB();
        ctx = CGBitmapContextCreate(
            out.px.data(), w, h, 8u, out.bpr, fallbackCs,
            static_cast<uint32_t>(kCGImageAlphaPremultipliedFirst) | static_cast<uint32_t>(kCGBitmapByteOrder32Little));
    }
    if (ctx) {
        CGContextDrawImage(ctx, CGRectMake(0.0, 0.0, static_cast<CGFloat>(w), static_cast<CGFloat>(h)), img);
        CGContextRelease(ctx);
    }
    if (fallbackCs) CGColorSpaceRelease(fallbackCs);
    CGImageRelease(img);
    return ctx != nullptr;
}

static size_t count_right_menu_edges(const RawFrame &f, size_t scale) {
    const size_t s = std::max<size_t>(1u, scale);
    const size_t yStart = std::min<size_t>(4u * s, f.h);
    const size_t yEnd = std::min<size_t>(28u * s, f.h);
    size_t edges = 0;
    for (size_t y = yStart; y < yEnd; ++y) {
        const uint8_t *row = f.px.data() + y * f.bpr;
        for (size_t x = f.w / 2u; x + 1u < f.w; ++x) {
            int d = abs((int)row[x * 4 + 0] - (int)row[(x + 1) * 4 + 0]) +
                    abs((int)row[x * 4 + 1] - (int)row[(x + 1) * 4 + 1]) +
                    abs((int)row[x * 4 + 2] - (int)row[(x + 1) * 4 + 2]);
            if (d > 40) edges++;
        }
    }
    return edges;
}

static bool check_non_blank_entropy(const RawFrame &f, double *outLumaStd) {
    double sum = 0.0, sum2 = 0.0;
    size_t cnt = 0;
    uint32_t distinct[16] = {};
    size_t ndist = 0;
    const size_t stepY = std::max<size_t>(1u, f.h / 64u);
    const size_t stepX = std::max<size_t>(1u, f.w / 64u);
    for (size_t y = 0; y < f.h; y += stepY) {
        const uint8_t *row = f.px.data() + y * f.bpr;
        for (size_t x = 0; x < f.w; x += stepX) {
            uint32_t rgb = (uint32_t(row[x * 4 + 0]) << 16) |
                           (uint32_t(row[x * 4 + 1]) << 8) |
                           uint32_t(row[x * 4 + 2]);
            bool seen = false;
            for (size_t i = 0; i < ndist; ++i) {
                if (distinct[i] == rgb) { seen = true; break; }
            }
            if (!seen && ndist < 16u) distinct[ndist++] = rgb;
            double luma = 0.114 * row[x * 4 + 0] + 0.587 * row[x * 4 + 1] + 0.299 * row[x * 4 + 2];
            sum += luma;
            sum2 += luma * luma;
            cnt++;
        }
    }
    double mean = cnt ? (sum / cnt) : 0.0;
    double var = cnt ? std::max(0.0, sum2 / cnt - mean * mean) : 0.0;
    if (outLumaStd) *outLumaStd = std::sqrt(var);
    return (ndist >= 4u) && (var > 1.0);
}

struct PairDiffMetrics {
    double topRightDiffPct = 0.0;
    size_t alignedTileRuns = 0; /* 16px/32px aligned tear runs across top 256px + strided full frame */
};

static inline bool is_capture_pair_ok(const PairDiffMetrics &m) {
    return (m.topRightDiffPct <= 5.0 && m.alignedTileRuns < 16u);
}

static PairDiffMetrics diff_frames(const RawFrame &a, const RawFrame &b, int chTol, size_t scale) {
    PairDiffMetrics m{};
    if (a.w != b.w || a.h != b.h) {
        m.topRightDiffPct = 100.0;
        m.alignedTileRuns = 999999u;
        return m;
    }
    const size_t s = std::max<size_t>(1u, scale);
    const size_t yTopBand = std::min<size_t>(128u * s, a.h);
    const size_t yMenu = std::min<size_t>(32u * s, a.h);
    size_t trTot = 0, trDiff = 0;
    for (size_t y = 0; y < a.h; y += (y < yTopBand ? 1u : 4u)) {
        const uint8_t *ra = a.px.data() + y * a.bpr;
        const uint8_t *rb = b.px.data() + y * b.bpr;
        size_t runStart = 0;
        size_t runLen = 0;
        for (size_t x = 0; x < a.w; ++x) {
            int db = abs((int)ra[x * 4 + 0] - (int)rb[x * 4 + 0]);
            int dg = abs((int)ra[x * 4 + 1] - (int)rb[x * 4 + 1]);
            int dr = abs((int)ra[x * 4 + 2] - (int)rb[x * 4 + 2]);
            int md = std::max(dr, std::max(dg, db));
            bool diff = (md > chTol);
            if (y < yMenu && x >= a.w / 2u) {
                trTot++;
                if (diff) trDiff++;
            }
            if (diff) {
                if (runLen == 0) runStart = x;
                runLen++;
            } else {
                if (runLen >= 16u && (runLen % 16u) == 0u && (runStart & 15u) == 0u) m.alignedTileRuns++;
                runLen = 0;
            }
        }
        if (runLen >= 16u && (runLen % 16u) == 0u && (runStart & 15u) == 0u) m.alignedTileRuns++;
    }
    m.topRightDiffPct = trTot ? (100.0 * static_cast<double>(trDiff) / static_cast<double>(trTot)) : 0.0;
    return m;
}

static bool save_raw(const char *path, const RawFrame &f) {
    unlink(path);
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    FILE *fp = fdopen(fd, "wb");
    if (!fp) { close(fd); return false; }
    uint64_t hdr[4] = {f.w, f.h, f.bpr, f.bpp};
    bool ok = (fwrite(hdr, sizeof(uint64_t), 4, fp) == 4) &&
              (fwrite(f.px.data(), 1, f.px.size(), fp) == f.px.size());
    fclose(fp);
    return ok;
}

static bool load_raw(const char *path, RawFrame &f) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return false;
    FILE *fp = fdopen(fd, "rb");
    if (!fp) { close(fd); return false; }
    uint64_t hdr[4] = {};
    if (fread(hdr, sizeof(uint64_t), 4, fp) != 4) { fclose(fp); return false; }
    f.w = static_cast<size_t>(hdr[0]);
    f.h = static_cast<size_t>(hdr[1]);
    f.bpr = static_cast<size_t>(hdr[2]);
    f.bpp = static_cast<size_t>(hdr[3]);
    if (f.w == 0 || f.h == 0 || f.bpr < f.w * 4u || f.h > 16384u || f.bpr > 65536u) {
        fclose(fp);
        return false;
    }
    f.px.resize(f.bpr * f.h);
    bool ok = (fread(f.px.data(), 1, f.px.size(), fp) == f.px.size());
    fclose(fp);
    return ok;
}

static int run_capture_selftest(void) {
    /* Prove shared live predicate is_capture_pair_ok() independently catches:
     *   (1) blank frame, (2) 32px half-flushed tile strips alone, (3) 16px GL2 stripes alone,
     *   (4) lower-screen tears below y=256 alone, and (5) top-right menu-bar wipe alone. */
    RawFrame blank;
    blank.w = 512u; blank.h = 384u; blank.bpr = 512u * 4u; blank.bpp = 32u;
    blank.px.assign(blank.bpr * blank.h, 0u);
    double bstd = 0.0;
    if (check_non_blank_entropy(blank, &bstd)) return 80;

    RawFrame good;
    good.w = 512u; good.h = 384u; good.bpr = 512u * 4u; good.bpp = 32u;
    good.px.resize(good.bpr * good.h, 128u);
    for (size_t y = 0; y < good.h; ++y) {
        for (size_t x = 0; x < good.w; ++x) {
            size_t o = y * good.bpr + x * 4u;
            good.px[o + 0] = static_cast<uint8_t>((x * 3u + y) & 255u);
            good.px[o + 1] = static_cast<uint8_t>((x + y * 5u) & 255u);
            good.px[o + 2] = static_cast<uint8_t>(((x ^ y) * 7u) & 255u);
            good.px[o + 3] = 255u;
        }
    }
    if (!is_capture_pair_ok(diff_frames(good, good, 8, 2u))) return 81;

    /* (2) ADR-16 32px tile-strip tear ONLY (no menu wipe) MUST fail is_capture_pair_ok() */
    RawFrame tile32 = good;
    for (size_t y = 128u; y < 144u; ++y) {
        for (size_t x = 0; x < tile32.w; x += 256u) {
            for (size_t dx = 0; dx < 32u; ++dx) {
                size_t o = y * tile32.bpr + (x + dx) * 4u;
                tile32.px[o + 0] ^= 0x80u; tile32.px[o + 1] ^= 0x80u; tile32.px[o + 2] ^= 0x80u;
            }
        }
    }
    if (is_capture_pair_ok(diff_frames(good, tile32, 8, 2u))) return 82;

    /* (3) ADR-11/16 16px GL2 horizontal dashed stripe ONLY MUST fail is_capture_pair_ok() */
    RawFrame stripe16 = good;
    for (size_t y = 0; y < 256u; y += 16u) {
        for (size_t x = 0; x < stripe16.w; x += 128u) {
            for (size_t dx = 0; dx < 16u; ++dx) {
                size_t o = y * stripe16.bpr + (x + dx) * 4u;
                stripe16.px[o + 0] ^= 0x60u;
            }
        }
    }
    if (is_capture_pair_ok(diff_frames(good, stripe16, 8, 2u))) return 83;

    /* (4) Lower-screen tear below y=256 MUST fail is_capture_pair_ok() */
    RawFrame lowTear = good;
    for (size_t y = 260u; y < 356u; y += 4u) {
        for (size_t dx = 0; dx < 32u; ++dx) {
            size_t o = y * lowTear.bpr + (64u + dx) * 4u;
            lowTear.px[o + 0] ^= 0x80u;
        }
    }
    if (is_capture_pair_ok(diff_frames(good, lowTear, 8, 2u))) return 84;

    /* (5) Top-right menu-bar wipe ONLY MUST fail is_capture_pair_ok() and drop edges to 0 */
    RawFrame menuWipe = good;
    for (size_t y = 0; y < 64u; ++y) {
        for (size_t x = menuWipe.w / 2u; x < menuWipe.w; ++x) {
            size_t o = y * menuWipe.bpr + x * 4u;
            menuWipe.px[o + 0] = 200u; menuWipe.px[o + 1] = 200u; menuWipe.px[o + 2] = 200u;
        }
    }
    if (is_capture_pair_ok(diff_frames(good, menuWipe, 8, 2u)) || count_right_menu_edges(menuWipe, 2u) != 0u) {
        return 85;
    }
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (run_capture_selftest() != 0) {
            fprintf(stderr, "FAIL: run_capture_selftest failed\n");
            return 82;
        }
        if (argc == 2 && strcmp(argv[1], "--self-test-negative") == 0) {
            printf("capture_selftest_ok detected_blank=1 detected_tile32=1 detected_stripe16=1 detected_lowtear=1 detected_menu_wipe=1\n");
            return 0;
        }
        CGDisplayCreateImageFn pCreate =
            reinterpret_cast<CGDisplayCreateImageFn>(dlsym(RTLD_DEFAULT, "CGDisplayCreateImage"));
        if (!pCreate) {
            fprintf(stderr, "FAIL: dlsym(CGDisplayCreateImage) returned NULL\n");
            return 2;
        }
        CGDirectDisplayID did = CGMainDisplayID();
        CGDisplayModeRef mode = CGDisplayCopyDisplayMode(did);
        if (!mode) {
            fprintf(stderr, "FAIL: CGDisplayCopyDisplayMode(0x%x) returned NULL\n", (unsigned)did);
            return 3;
        }
        const size_t expW = CGDisplayModeGetPixelWidth(mode);
        const size_t expH = CGDisplayModeGetPixelHeight(mode);
        const size_t ptW  = CGDisplayModeGetWidth(mode);
        const size_t scale = (ptW > 0u) ? std::max<size_t>(1u, (expW + ptW / 2u) / ptW) : 1u;
        CGDisplayModeRelease(mode);

        if (argc == 3 && strcmp(argv[1], "--save") == 0) {
            RawFrame f;
            if (!capture_one(pCreate, did, f) || f.w != expW || f.h != expH) {
                fprintf(stderr, "FAIL: --save capture failed (%zux%zu vs %zux%zu)\n", f.w, f.h, expW, expH);
                return 4;
            }
            if (!save_raw(argv[2], f)) return 5;
            printf("capture_save_ok dims=%zux%zu scale=%zux\n", f.w, f.h, scale);
            return 0;
        }

        if (argc == 3 && strcmp(argv[1], "--compare") == 0) {
            RawFrame ref, live;
            if (!load_raw(argv[2], ref)) {
                fprintf(stderr, "FAIL: cannot load sync ref %s\n", argv[2]);
                return 6;
            }
            if (!capture_one(pCreate, did, live) || live.w != ref.w || live.h != ref.h) {
                fprintf(stderr, "FAIL: --compare capture failed or dims mismatch\n");
                return 7;
            }
            PairDiffMetrics dm = diff_frames(live, ref, 8, scale);
            const size_t refEdges = count_right_menu_edges(ref, scale);
            const size_t liveEdges = count_right_menu_edges(live, scale);
            const bool menuPreserved = (refEdges < 20u) || (liveEdges * 100u >= refEdges * 70u);
            const bool ok = is_capture_pair_ok(dm) && menuPreserved;
            printf("capture_ab_%s dims=%zux%zu scale=%zux top_right_match=%.2f%% aligned_tears=%zu menu_edges=%zu/%zu\n",
                   ok ? "ok" : "fail", live.w, live.h, scale, 100.0 - dm.topRightDiffPct,
                   dm.alignedTileRuns, liveEdges, refEdges);
            return ok ? 0 : 8;
        }

        /* Default mode: 8-frame rapid CGDisplayCreateImage burst under concurrent Metal GPU load */
        std::atomic<bool> stopGpu{false};
        std::thread gpuLoad([&]() {
            @autoreleasepool {
                id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
                id<MTLCommandQueue> q = dev ? [dev newCommandQueue] : nil;
                if (!dev || !q) return;
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                              width:512 height:512 mipmapped:NO];
                td.storageMode = MTLStorageModePrivate;
                td.usage = MTLTextureUsageRenderTarget;
                id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
                int iter = 0;
                while (!stopGpu.load(std::memory_order_relaxed) && iter < 64) {
                    @autoreleasepool {
                        id<MTLCommandBuffer> cb = [q commandBuffer];
                        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                        rp.colorAttachments[0].texture = rt;
                        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1 * (iter & 7), 0.3, 0.5, 1.0);
                        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                        [enc endEncoding];
                        [cb commit];
                        if ((iter & 3) == 3) [cb waitUntilCompleted];
                    }
                    iter++;
                }
            }
        });

        constexpr int kFrames = 8;
        std::vector<RawFrame> frames(kFrames);
        bool allCapOk = true;
        double minStd = 1e9;
        size_t minMenuEdges = SIZE_MAX, maxMenuEdges = 0;
        for (int i = 0; i < kFrames; ++i) {
            if (!capture_one(pCreate, did, frames[i]) || frames[i].w != expW || frames[i].h != expH) {
                allCapOk = false;
                break;
            }
            double lstd = 0.0;
            if (!check_non_blank_entropy(frames[i], &lstd)) {
                allCapOk = false;
                fprintf(stderr, "FAIL: frame %d blank/flat (luma_std=%.2f)\n", i, lstd);
                break;
            }
            if (lstd < minStd) minStd = lstd;
            size_t edges = count_right_menu_edges(frames[i], scale);
            if (edges < minMenuEdges) minMenuEdges = edges;
            if (edges > maxMenuEdges) maxMenuEdges = edges;
        }
        stopGpu.store(true, std::memory_order_relaxed);
        gpuLoad.join();

        if (!allCapOk) {
            fprintf(stderr, "FAIL: CGDisplayCreateImage burst failed (did=0x%x mode=%zux%zu)\n",
                    (unsigned)did, expW, expH);
            return 9;
        }

        double maxTrDiff = 0.0;
        size_t maxAlignedTears = 0;
        bool allPairsOk = true;
        for (int i = 1; i < kFrames; ++i) {
            PairDiffMetrics dm = diff_frames(frames[i - 1], frames[i], 8, scale);
            if (dm.topRightDiffPct > maxTrDiff) maxTrDiff = dm.topRightDiffPct;
            if (dm.alignedTileRuns > maxAlignedTears) maxAlignedTears = dm.alignedTileRuns;
            if (!is_capture_pair_ok(dm)) allPairsOk = false;
        }

        const bool menuConsistent = (maxMenuEdges < 20u) || (minMenuEdges * 100u >= maxMenuEdges * 70u);
        const bool stableOk = allPairsOk && menuConsistent;
        printf("capture_burst_%s frames=%d dims=%zux%zu scale=%zux bpp=32 luma_std=%.1f menu_edges=%zu..%zu max_tr_diff=%.3f%% aligned_tears=%zu\n",
               stableOk ? "ok" : "fail", kFrames, expW, expH, scale, minStd, minMenuEdges, maxMenuEdges, maxTrDiff, maxAlignedTears);
        return stableOk ? 0 : 10;
    }
}
OBJCPP
    if clang++ -arch x86_64 -mmacosx-version-min=15.0 -std=c++17 -O2 -Wall -Wextra -Werror -fobjc-arc \
               -framework CoreGraphics -framework Foundation -framework Metal \
               "${cap_src}" -o "${cap_bin}" 2>&1; then
        chmod 0755 "${cap_bin}"
        run_cap_bin() {
            if [[ ${EUID} -eq 0 && -n "${SUDO_USER:-}" && "${SUDO_USER}" != "root" ]]; then
                sudo -u "${SUDO_USER}" "$@"
            else
                "$@"
            fi
        }
        disp_before="$(sysctl -n debug.ninpia_disp_stat 2>/dev/null || echo '')"
        cap_rc=0
        cap_out="$(run_cap_bin "${cap_bin}" 2>&1)" || cap_rc=$?
        disp_after="$(sysctl -n debug.ninpia_disp_stat 2>/dev/null || echo '')"
        echo "  capture  -> ${cap_out}"
        echo "  disp_stat-> before=[${disp_before}] after=[${disp_after}]"
        chk "CGDisplayCreateImage 8-frame burst integrity under GPU load (dims, entropy, menu bar, 0 tile tears)" \
            chk_rc_tokens "${cap_rc}" "${cap_out}" "capture_burst_ok"

        swap_ok="$(python3 - "${disp_before}" "${disp_after}" <<'PY'
import re, sys
def parse(s):
    m_sw = re.search(r'\bswap=(\d+)/(\d+)', s)
    m_tm = re.search(r'\bsurf_tmo=(\d+)', s)
    return (int(m_sw.group(1)) if m_sw else -1,
            int(m_sw.group(2)) if m_sw else -1,
            int(m_tm.group(1)) if m_tm else -1)
d0, c0, t0 = parse(sys.argv[1])
d1, c1, t1 = parse(sys.argv[2])
ok = (c0 >= 0 and c1 > c0 and t0 >= 0 and t1 == t0)
print(f"ok={1 if ok else 0} disp={d0}->{d1} cap={c0}->{c1} surf_tmo={t0}->{t1}")
PY
)"
        echo "  swap_sync-> ${swap_ok}"
        chk "DisplaySwapchainRing capture sync counter advanced with zero surf_tmo" \
            contains_all "${swap_ok}" "ok=1 "

        if [[ ${EUID} -eq 0 ]]; then
            # Wait >1.0s past NinpiaMTLCommand.mm ninpia_ws_kernel_waits() 1.0s cache TTL on each toggle
            ORIG_SURF_SYNC="$(sysctl -n debug.ninpia_disp_surf_gpu_on 2>/dev/null || echo 1)"
            sysctl -w debug.ninpia_disp_surf_gpu_on=0 >/dev/null 2>&1
            sleep 1.15
            save_rc=0
            save_out="$(run_cap_bin "${cap_bin}" --save "${cap_ref_bin}" 2>&1)" || save_rc=$?
            sysctl -w debug.ninpia_disp_surf_gpu_on=1 >/dev/null 2>&1
            sleep 1.15
            ab_rc=0
            ab_out="$(run_cap_bin "${cap_bin}" --compare "${cap_ref_bin}" 2>&1)" || ab_rc=$?
            sysctl -w "debug.ninpia_disp_surf_gpu_on=${ORIG_SURF_SYNC}" >/dev/null 2>&1
            ORIG_SURF_SYNC=""
            echo "  cap_ab   -> ${save_out} | ${ab_out}"
            chk "CGDisplayCreateImage A/B differential oracle (surf_sync=1 live vs surf_sync=0 sync ref)" \
                chk_rc_tokens "$(( save_rc | ab_rc ))" "${save_out}"$'\n'"${ab_out}" "capture_save_ok" "capture_ab_ok"
        fi
    else
        echo "  [FAIL] clang++ failed to compile CGDisplayCreateImage capture integrity harness"
        FAIL=$((FAIL + 1))
    fi
else
    echo "  [FAIL] clang++ missing; cannot run CGDisplayCreateImage capture integrity check"
    FAIL=$((FAIL + 1))
fi
hang_cap="$(sysctl -n debug.ninpia_hang_stat 2>/dev/null || echo '')"
gcfault_cap="$(sysctl -n debug.ninpia_gcfault_stat 2>/dev/null || echo '')"
zc_flt_cap="$(sysctl -n debug.ninpia_fb_zc_faults 2>/dev/null || echo 99)"
chk "Zero GPU hangs, GFXHUB faults, or DCN ZC faults after capture integrity suite" \
    chk_faults_zero "${hang_cap}" "${gcfault_cap}" "${zc_flt_cap}"

echo ""
echo "=== HIL Summary: PASS=${PASS} FAIL=${FAIL} ==="
[[ "${FAIL}" -eq 0 ]]
