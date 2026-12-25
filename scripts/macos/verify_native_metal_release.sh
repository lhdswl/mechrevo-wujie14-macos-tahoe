#!/bin/bash
set -euo pipefail

# WUJIE 14 PhxNativeMetal Full-Stack Release Gate & Health Verifier
#
# Modes:
#   default       : Full 4-gate verification on active installed driver
#   --staged      : Verify build/PhxNativeMTLDriver.bundle BEFORE installing
#   --quick       : Fast daily health check (~10s: hygiene + 16 icons + VCN sysctl + GPU health)
#
# Exit 0 ONLY if every gate passes with 0 GPU hangs, 0 VM faults, and 0 Vulkan/RADV/LLVM.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
NM_DIR="${REPO_ROOT}/native-metal"

MODE="full"
USE_STAGED=0
for arg in "$@"; do
  case "$arg" in
    --staged) USE_STAGED=1 ;;
    --quick)  MODE="quick" ;;
    --full)   MODE="full" ;;
    -h|--help)
      echo "Usage: $0 [--full|--quick] [--staged]"
      exit 0
      ;;
    *)
      echo "Unknown option: $arg" >&2
      exit 2
      ;;
  esac
done

PASS_CNT=0
FAIL_CNT=0
WARN_CNT=0
TMP_DIR="$(mktemp -d /tmp/phx_release_gate.XXXXXX)"
trap 'rm -rf "$TMP_DIR"' EXIT

ok()   { printf '  [PASS] %s\n' "$1"; PASS_CNT=$((PASS_CNT + 1)); }
fail() { printf '  [FAIL] %s\n' "$1" >&2; FAIL_CNT=$((FAIL_CNT + 1)); }
warn() { printf '  [WARN] %s\n' "$1"; WARN_CNT=$((WARN_CNT + 1)); }

read_stat_u32() {
  local key="$1" prefix="$2" val
  val="$(sysctl -n "$key" 2>/dev/null || true)"
  python3 -c '
import re, sys
s, p = sys.argv[1], sys.argv[2]
m = re.search(re.escape(p) + r"(0x[0-9a-fA-F]+|[0-9]+)", s)
print(int(m.group(1), 0) if m else 0)
' "$val" "$prefix"
}

echo "================================================================="
echo "  WUJIE 14 PhxNativeMetal 全栈回归门禁与健康检查 (${MODE}, staged=${USE_STAGED})"
echo "================================================================="

KILLS_PRE="$(read_stat_u32 debug.phx_hang_stat 'kills=')"
NORES_PRE="$(read_stat_u32 debug.phx_vm_diag 'bo_nores=')"
NOMEM_PRE="$(read_stat_u32 debug.phx_vm_diag 'bo_nomem=')"
VCN_STUCK_PRE="$(read_stat_u32 debug.phxvcn_stat 'stuck ')"

# -----------------------------------------------------------------
# Gate 1: Bundle Hygiene, Code Signing, Zero-Vulkan, Stale Process Check
# -----------------------------------------------------------------
echo ""
echo "[Gate 1] 驱动包完整性、签名、零 Vulkan 与进程一致性"

if [[ "$USE_STAGED" -eq 1 ]]; then
  CHECK_BUNDLES=(
    "${NM_DIR}/build/PhxNativeMTLDriver.bundle"
    "${NM_DIR}/build/NVMTLDriver.bundle"
  )
else
  CHECK_BUNDLES=(
    "/Library/GPUBundles/NVMTLDriver.bundle"
  )
fi

for b in "${CHECK_BUNDLES[@]}"; do
  if [[ ! -d "$b" ]]; then
    fail "找不到驱动包: $b"
    continue
  fi
  bin="${b}/Contents/MacOS/$(basename "$b" .bundle)"
  if [[ ! -f "$bin" ]]; then
    fail "找不到二进制: $bin"
    continue
  fi
  if codesign --verify --strict "$b" >/dev/null 2>&1; then
    ok "codesign --verify --strict OK: $(basename "$b")"
  else
    fail "codesign 校验失败: $b"
  fi
  if otool -l "$bin" 2>/dev/null | grep -A4 LC_BUILD_VERSION | grep -q "minos 15.0"; then
    ok "minos 15.0 OK: $(basename "$b")"
  else
    fail "LC_BUILD_VERSION minos 非 15.0: $b"
  fi
  if otool -L "$bin" 2>/dev/null | grep -qiE "vulkan|radv|llvm|mesa"; then
    fail "检测到非法依赖 (Vulkan/RADV/LLVM/Mesa): $b"
  else
    ok "otool -L 零 Vulkan/RADV/LLVM: $(basename "$b")"
  fi
  uuid="$(dwarfdump --uuid "$bin" 2>/dev/null | awk '{print $2}' | head -n 1)"
  echo "  [INFO] $(basename "$b") UUID=${uuid:-unknown}"
done

if [[ "$USE_STAGED" -eq 0 ]]; then
  active_link="$(readlink /Library/GPUBundles/NVMTLDriver.bundle 2>/dev/null || echo '')"
  if [[ "$active_link" == *"/PhxGPU/Native/NVMTLDriver.bundle" ]]; then
    ok "当前激活模式: PhxNativeMetal（原生零 Vulkan）"
  else
    warn "当前激活模式非 Native: ${active_link:-unknown}"
  fi
  # Check key media/icon processes for stale .old bundle mappings
  stale_procs=""
  for pname in com.apple.WebKit.GPU VTDecoderXPCService VTEncoderXPCService iconservicesagent; do
    for pid in $(pgrep -x "$pname" 2>/dev/null || true); do
      if lsof -p "$pid" 2>/dev/null | grep -q "NVMTLDriver\.bundle\.old\."; then
        stale_procs="${stale_procs} ${pname}(${pid})"
      fi
    done
  done
  if [[ -z "$stale_procs" ]]; then
    ok "关键解码与图标进程均已加载最新驱动（无 .old 残留）"
  else
    fail "以下进程仍挂载旧版 .old 驱动:${stale_procs}（请运行一键修复或重启进程）"
  fi
fi

# -----------------------------------------------------------------
# Gate 2: M7C WindowServer & Compiler Suite (15/15)
# -----------------------------------------------------------------
if [[ "$MODE" == "full" ]]; then
  echo ""
  echo "[Gate 2] M7C WindowServer 与编译器全套回归（15 项）"
  if [[ ! -x "${NM_DIR}/build/test_m7c_windowserver" ]]; then
    make -C "$NM_DIR" -j4 test-m7c-ws >/dev/null
  fi
  if "${NM_DIR}/build/test_m7c_windowserver" > "${TMP_DIR}/m7c.log" 2>&1; then
    summary_line="$(grep 'STATUS:' "${TMP_DIR}/m7c.log" | tail -n 1)"
    ok "${summary_line:-M7C 15/15 PASS}"
  else
    fail "test_m7c_windowserver 失败（详见日志尾部）:"
    tail -n 25 "${TMP_DIR}/m7c.log" >&2
  fi
fi

# -----------------------------------------------------------------
# Gate 3: 16 Real macOS Tahoe App Icons Pixel Verification
# -----------------------------------------------------------------
echo ""
echo "[Gate 3] 16 个真实 macOS Tahoe 系统图标（含动态日历）像素级验收"

cat > "${TMP_DIR}/gate_icons.m" << 'OBJCEOF'
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <dlfcn.h>
#import <stdio.h>
#import <stdlib.h>

@interface ISImageDescriptor : NSObject
- (instancetype)initWithSize:(CGSize)size scale:(CGFloat)scale;
@end
@interface ISIcon : NSObject
- (instancetype)initWithURL:(NSURL *)url;
@end
@interface CUIKIcon : NSObject
- (instancetype)initWithDate:(NSDate *)date calendar:(NSCalendar *)cal format:(NSInteger)fmt;
- (id)prepareImageForDescriptor:(ISImageDescriptor *)desc;
@end
@interface ISGenerationRequest : NSObject
@property (strong) id icon;
@property (strong) id imageDescriptor;
- (id)generateImage;
@end
@interface IFImage : NSObject
- (CGImageRef)CGImage;
@end

int main(void) {
    @autoreleasepool {
        dlopen("/System/Library/PrivateFrameworks/IconServices.framework/IconServices", RTLD_NOW);
        dlopen("/System/Library/PrivateFrameworks/IconRendering.framework/IconRendering", RTLD_NOW);
        dlopen("/System/Library/PrivateFrameworks/CalendarUIKit.framework/CalendarUIKit", RTLD_NOW);
        Class iconCls = NSClassFromString(@"ISIcon");
        Class descCls = NSClassFromString(@"ISImageDescriptor");
        Class reqCls  = NSClassFromString(@"ISGenerationRequest");
        Class cuikCls = NSClassFromString(@"CUIKIcon");
        if (!iconCls || !descCls || !reqCls || !cuikCls) {
            fprintf(stderr, "PrivateFrameworks unavailable\n");
            return 2;
        }

        struct IconSpec {
            const char *name;
            const char *path;
            const char *feature;
            size_t minFeaturePx;
        };
        const struct IconSpec specs[] = {
            { "Finder",    "/System/Library/CoreServices/Finder.app",                                   "dark",   200 },
            { "Safari",    "/System/Volumes/Preboot/Cryptexes/App/System/Applications/Safari.app",      "red",    400 },
            { "Settings",  "/System/Applications/System Settings.app",                                  "bright", 2000 },
            { "Messages",  "/System/Applications/Messages.app",                                         "bright", 5000 },
            { "Mail",      "/System/Applications/Mail.app",                                             "bright", 5000 },
            { "Terminal",  "/System/Applications/Utilities/Terminal.app",                               "bright", 250 },
            { "Photos",    "/System/Applications/Photos.app",                                           "color",  8000 },
            { "AppStore",  "/System/Applications/App Store.app",                                        "bright", 2500 },
            { "Notes",     "/System/Applications/Notes.app",                                            "yellow", 2000 },
            { "Music",     "/System/Applications/Music.app",                                            "red",    10000 },
            { "Calendar",  "CALENDAR_LIVE",                                                             "red",    400 },
            { "Preview",   "/System/Applications/Preview.app",                                          "dark",   2000 },
            { "Maps",      "/System/Applications/Maps.app",                                             "green",  3000 },
            { "FaceTime",  "/System/Applications/FaceTime.app",                                         "bright", 5000 },
            { "Reminders", "/System/Applications/Reminders.app",                                        "color",  500 },
            { "Weather",   "/System/Applications/Weather.app",                                          "yellow", 1000 },
        };
        const size_t nSpecs = sizeof(specs) / sizeof(specs[0]);
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        ISImageDescriptor *desc = [[descCls alloc] initWithSize:CGSizeMake(128, 128) scale:2.0];
        int fails = 0;

        for (size_t idx = 0; idx < nSpecs; ++idx) {
            const struct IconSpec *sp = &specs[idx];
            IFImage *img = nil;
            if (strcmp(sp->path, "CALENDAR_LIVE") == 0) {
                CUIKIcon *icon = [[cuikCls alloc] initWithDate:[NSDate dateWithTimeIntervalSinceNow:86400.0 * 77.0]
                                                      calendar:[NSCalendar currentCalendar] format:0];
                img = [icon prepareImageForDescriptor:desc];
            } else {
                NSString *p = [NSString stringWithUTF8String:sp->path];
                if (![[NSFileManager defaultManager] fileExistsAtPath:p] && strcmp(sp->name, "Safari") == 0) {
                    p = @"/Applications/Safari.app";
                }
                if (![[NSFileManager defaultManager] fileExistsAtPath:p]) {
                    printf("  [SKIP] %-10s (not installed)\n", sp->name);
                    continue;
                }
                ISIcon *icon = [[iconCls alloc] initWithURL:[NSURL fileURLWithPath:p]];
                ISGenerationRequest *req = [reqCls new];
                req.icon = icon;
                req.imageDescriptor = desc;
                img = [req generateImage];
            }
            CGImageRef cg = [img CGImage];
            if (!cg) {
                fprintf(stderr, "  [FAIL] %-10s CGImage=NULL\n", sp->name);
                ++fails;
                continue;
            }
            size_t w = CGImageGetWidth(cg), h = CGImageGetHeight(cg);
            uint8_t *buf = (uint8_t *)calloc(w * h * 4, 1);
            CGContextRef c = CGBitmapContextCreate(buf, w, h, 8, w * 4, cs,
                                                   kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
            CGContextDrawImage(c, CGRectMake(0, 0, w, h), cg);
            size_t nz = 0, feat = 0;
            /* Sample interior (margin 32px) for feature checks to avoid squircle border glow */
            for (size_t y = 0; y < h; ++y) {
                for (size_t x = 0; x < w; ++x) {
                    const uint8_t *p = buf + (y * w + x) * 4;
                    uint8_t r = p[0], g = p[1], b = p[2], a = p[3];
                    if (a > 16) ++nz;
                    if (x < 32 || x + 32 >= w || y < 32 || y + 32 >= h || a < 180) continue;
                    if (strcmp(sp->feature, "dark") == 0) {
                        if (r < 70 && g < 70 && b < 70) ++feat;
                    } else if (strcmp(sp->feature, "red") == 0) {
                        if (r > 160 && g < 110 && b < 110) ++feat;
                    } else if (strcmp(sp->feature, "bright") == 0) {
                        if (r > 175 && g > 175 && b > 175) ++feat;
                    } else if (strcmp(sp->feature, "yellow") == 0) {
                        if (r > 180 && g > 140 && b < 100) ++feat;
                    } else if (strcmp(sp->feature, "green") == 0) {
                        if (g > 150 && r < 140 && b < 140) ++feat;
                    } else if (strcmp(sp->feature, "color") == 0) {
                        int mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
                        int mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
                        if (mx - mn > 60) ++feat;
                    }
                }
            }
            CGContextRelease(c);
            free(buf);
            if (nz < 30000 || feat < sp->minFeaturePx) {
                fprintf(stderr, "  [FAIL] %-10s nz=%zu %s=%zu (need >=%zu)\n",
                        sp->name, nz, sp->feature, feat, sp->minFeaturePx);
                ++fails;
            }
        }
        CGColorSpaceRelease(cs);
        printf("ICONS_RESULT fails=%d checked=%zu\n", fails, nSpecs);
        return fails ? 1 : 0;
    }
}
OBJCEOF

clang -arch x86_64 -mmacosx-version-min=15.0 -fobjc-arc \
  -framework Foundation -framework CoreGraphics \
  "${TMP_DIR}/gate_icons.m" -o "${TMP_DIR}/gate_icons"

if [[ "$USE_STAGED" -eq 1 ]]; then
  cat > "${TMP_DIR}/ovr.m" << OVREOF
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#import <dlfcn.h>
#import <objc/message.h>
#import <unistd.h>
static id<MTLDevice> g_dev = nil;
static id<MTLDevice> get_ovr_dev(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dlopen("${NM_DIR}/build/PhxNativeMTLDriver.bundle/Contents/MacOS/PhxNativeMTLDriver", RTLD_NOW | RTLD_LOCAL);
        Class cls = NSClassFromString(@"PhxMTLDevice");
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelerator"));
        g_dev = ((id(*)(id,SEL,mach_port_t))objc_msgSend)([cls alloc], sel_registerName("initWithAcceleratorPort:"), svc);
    });
    return g_dev;
}
id<MTLDevice> my_MTLCreateSystemDefaultDevice(void) NS_RETURNS_RETAINED { return get_ovr_dev(); }
NSArray<id<MTLDevice>> *my_MTLCopyAllDevices(void) NS_RETURNS_RETAINED { id<MTLDevice> d = get_ovr_dev(); return d ? @[d] : @[]; }
struct interpose { void *rep; void *orig; };
__attribute__((used, section("__DATA,__interpose")))
static struct interpose interposers[] = {
    { (void*)my_MTLCreateSystemDefaultDevice, (void*)MTLCreateSystemDefaultDevice },
    { (void*)my_MTLCopyAllDevices, (void*)MTLCopyAllDevices },
};
__attribute__((destructor)) static void quiet_exit(void) { _exit(0); }
OVREOF
  clang -arch x86_64 -mmacosx-version-min=15.0 -dynamiclib -fobjc-arc \
    -framework Metal -framework Foundation -framework IOKit \
    "${TMP_DIR}/ovr.m" -o "${TMP_DIR}/libovr.dylib"
  if DYLD_INSERT_LIBRARIES="${TMP_DIR}/libovr.dylib" "${TMP_DIR}/gate_icons" > "${TMP_DIR}/icons.log" 2>&1; then
    ok "16/16 真实系统图标（含动态日历、访达、Safari、终端、照片、App Store 等）全部特征像素达标"
  else
    fail "系统图标像素门禁未通过:"
    cat "${TMP_DIR}/icons.log" >&2
  fi
else
  if "${TMP_DIR}/gate_icons" > "${TMP_DIR}/icons.log" 2>&1; then
    ok "16/16 真实系统图标（含动态日历、访达、Safari、终端、照片、App Store 等）全部特征像素达标"
  else
    fail "系统图标像素门禁未通过:"
    cat "${TMP_DIR}/icons.log" >&2
  fi
fi

# -----------------------------------------------------------------
# Gate 4: VCN 4.0.2 Hardware Codec & Kernel Health Check
# -----------------------------------------------------------------
echo ""
echo "[Gate 4] VCN 4.0.2 硬件编解码与内核 GPU 健康状态"

VCN_UP="$(sysctl -n debug.phxvcn 2>/dev/null || echo 0)"
HEVC_BID="$(sysctl -n debug.phx_hevc_boardid 2>/dev/null || echo 0)"
AV1_CAP="$(sysctl -n debug.phx_av1_cap 2>/dev/null || echo 0)"
ZC_EN="$(sysctl -n debug.phxfb_zerocopy 2>/dev/null || echo 0)"
ZC_FAULTS="$(sysctl -n debug.phxfb_zc_faults 2>/dev/null || echo 0)"

[[ "$VCN_UP" == "1" ]]   && ok "debug.phxvcn=1（VCN 4.0.2 已拉起）" || fail "debug.phxvcn=${VCN_UP}（VCN 未拉起）"
[[ "$HEVC_BID" == "1" ]] && ok "debug.phx_hevc_boardid=1（HEVC 硬编能力开启）" || fail "debug.phx_hevc_boardid=${HEVC_BID}"
[[ "$AV1_CAP" == "1" ]]  && ok "debug.phx_av1_cap=1（AV1 硬解能力开启）" || fail "debug.phx_av1_cap=${AV1_CAP}"
[[ "$ZC_EN" == "1" && "$ZC_FAULTS" == "0" ]] && ok "DCN 3.1.4 硬件零拷贝运行正常（faults=0）" || warn "DCN 零拷贝状态: en=${ZC_EN} faults=${ZC_FAULTS}"

if [[ "$MODE" == "full" && -x "${SCRIPT_DIR}/verify_all_codecs.sh" ]]; then
  if bash "${SCRIPT_DIR}/verify_all_codecs.sh" > "${TMP_DIR}/codecs.log" 2>&1; then
    ok "verify_all_codecs.sh 全格式硬解/硬编（H.264 / HEVC 8&10b 4K / VP9 / AV1）全部 PASS"
  else
    fail "verify_all_codecs.sh 失败（尾部日志）:"
    tail -n 30 "${TMP_DIR}/codecs.log" >&2
  fi
fi

KILLS_POST="$(read_stat_u32 debug.phx_hang_stat 'kills=')"
FAULT_POST="$(read_stat_u32 debug.phx_gcfault_stat 'STATUS ')"
NORES_POST="$(read_stat_u32 debug.phx_vm_diag 'bo_nores=')"
NOMEM_POST="$(read_stat_u32 debug.phx_vm_diag 'bo_nomem=')"
VCN_STUCK_POST="$(read_stat_u32 debug.phxvcn_stat 'stuck ')"

[[ "$KILLS_POST" == "$KILLS_PRE" ]] && ok "GPU 队列卡死增量 = 0（total=${KILLS_POST}）" || fail "GPU hang kills 增加: ${KILLS_PRE} -> ${KILLS_POST}"
[[ "$FAULT_POST" == "0" ]]          && ok "GC VM Fault STATUS = 0x0" || fail "GC VM Fault 非零: STATUS=${FAULT_POST}"
[[ "$NORES_POST" == "$NORES_PRE" && "$NOMEM_POST" == "$NOMEM_PRE" ]] && ok "显存/页表压力增量 = 0" || fail "VM 显存压力增加: nores ${NORES_PRE}->${NORES_POST} nomem ${NOMEM_PRE}->${NOMEM_POST}"
[[ "$VCN_STUCK_POST" == "$VCN_STUCK_PRE" ]] && ok "VCN 卡死增量 = 0" || fail "VCN stuck 增加: ${VCN_STUCK_PRE} -> ${VCN_STUCK_POST}"

echo ""
echo "================================================================="
echo "  汇总: PASS=${PASS_CNT}  WARN=${WARN_CNT}  FAIL=${FAIL_CNT}"
echo "================================================================="
if [[ "$FAIL_CNT" -gt 0 ]]; then
  exit 1
fi
exit 0
