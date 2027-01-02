/*
 * ninpias0ixd.c — Clean-room zero-wakeup macOS IOKit System Power daemon for True Hardware S0i3.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 *
 * Watches /Users/Shared/ninpia/ctl/sleep-mode:
 *   s0i3    : Mode 1 (<1W True Hardware S0i3) — drains Zero-Copy, snapshots DCN globals,
 *             pauses local.hdmid, runs dmubboot edpsuspend on kIOMessageSystemWillSleep;
 *             waits for NinpiaKMD::setPowerState(1) (debug.ninpia_deep_idle_wakes) and runs
 *             edp-on.sh on kIOMessageSystemHasPoweredOn.
 *   shallow : Mode 2 (0.3s Shallow Deep Idle) — drains VMID15 zero-copy before sleep;
 *             verifies OTG0 & head0 IOP progress on wake and re-arms zero-copy cleanly.
 *   display : Mode 3 (Display-Only Sleep, disablesleep=1 managed by local.ninpiappcd).
 *
 * Build on WUJIE 14:
 *   MACOSX_DEPLOYMENT_TARGET=15.0 clang -O2 -Wall -Wextra -arch x86_64 -mmacosx-version-min=15.0 \
 *     -framework IOKit -framework CoreFoundation -lobjc -o ninpias0ixd ninpias0ixd.c
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <net/if_media.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "ninpia_s0ix_fsm.h"

extern void *objc_autoreleasePoolPush(void);
extern void objc_autoreleasePoolPop(void *pool);
extern char **environ;

#define MODE_FILE      "/Users/Shared/ninpia/ctl/sleep-mode"
#define RUN_DIR        "/Users/Shared/ninpia/.run"
#define TEST_LOCK_FILE "/Users/Shared/ninpia/.run/s0i3-test-active"
#define HDMID_LOCK_DIR "/Users/Shared/ninpia/.run/hdmid.lock"
#define HDMI_OFF_FILE  "/Users/Shared/ninpia/display/off"
#define ZEROCOPY_OFF_FILE "/Users/Shared/ninpia/zerocopy-off"
#define NINPIACTL_BIN     "/Users/Shared/ninpia/bin/ninpiactl"
#define NINPIADMUB_BIN   "/Users/Shared/ninpia/bin/ninpiadmub"
#define EDP_GLOBALS    "/Users/Shared/ninpia/display/edp_globals.txt"
#define EDP_ON_SH      "/Users/Shared/ninpia/display/ninpia_edp_on.sh"
#define USERWAKE_BIN   "/Users/Shared/ninpia/bin/ninpia_userwake"
#define LOG_FILE       "/Users/Shared/ninpia/ninpias0ixd.log"
#define NETWORKSETUP_BIN "/usr/sbin/networksetup"
#define WIFI_IFACE       "en0"

static io_connect_t gRootPort = 0;
static CFRunLoopTimerRef gDwTimer = NULL;
static NinpiaS0ixFsm gFsm;
static int gDidS0i3Sleep = 0;
static int  gHdmidPaused = 0;
static int  gPrevGpuWakes = 0;
static int  gPrevSleeps = 0;
static int  gSleepEnterSleeps = 0;
static IOPMAssertionID gPromoteAid = 0;
static int  gPromoteTicks = 0;
static int  gZcWas = 1;
static int  gShallowZcWas = 0;
static int  gMmvmWas = 1;
static char gSavedDuty[32] = "0xc0008ca0";
static uint32_t gSavedLevel = 0;
static int  gDutyValid = 0;
static int  gPmMsWas = 0;
static int  gWifiPaused = 0;
static volatile uint32_t gWifiWakeGen = 0;
static pthread_mutex_t gWifiProfLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t gLogLock = PTHREAD_MUTEX_INITIALIZER;
static id gSavedWifiProfile = nil;
static volatile sig_atomic_t gStopSig = 0;
static int gSigPipe[2] = { -1, -1 };

static int read_reg_hex(const char *reg, char *out, size_t outsz);
static int run_cmd(char *const argv[]);
static int sysctl_get_int(const char *name, int fallback);
static int64_t sysctl_get_i64(const char *name, int64_t fallback);
static int sysctl_set_int(const char *name, int val);
static int sysctl_get_str(const char *name, char *buf, size_t sz);
static void log_msg(const char *fmt, ...);
static void log_msg_sync(const char *fmt, ...);
static void recover_from_s0i3_sleep(const char *reason, int force_aborted);

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000L);
}

static unsigned long read_lid_state(void) {
    char ebuf[1024];
    if (sysctl_get_str("debug.ninpia_s0ix_ec_ram", ebuf, sizeof(ebuf)) == 0) {
        const char *pl = strstr(ebuf, "lids=");
        if (pl)
            return strtoul(pl + 5, NULL, 16);
    }
    io_service_t rd = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOPMrootDomain"));
    unsigned long lids = 1ul;
    if (rd != MACH_PORT_NULL) {
        CFTypeRef prop = IORegistryEntryCreateCFProperty(rd, CFSTR("AppleClamshellState"), kCFAllocatorDefault, 0);
        if (prop) {
            if (CFGetTypeID(prop) == CFBooleanGetTypeID() && prop == kCFBooleanTrue)
                lids = 0ul;
            CFRelease(prop);
        }
        IOObjectRelease(rd);
    }
    return lids;
}

static int read_wrangler_power_state(void) {
    io_registry_entry_t wr = IORegistryEntryFromPath(kIOMainPortDefault, "IOService:/IOResources/IODisplayWrangler");
    if (wr == MACH_PORT_NULL)
        return -1;
    int state = -1;
    CFTypeRef pm = IORegistryEntryCreateCFProperty(wr, CFSTR("IOPowerManagement"), kCFAllocatorDefault, 0);
    IOObjectRelease(wr);
    if (pm) {
        if (CFGetTypeID(pm) == CFDictionaryGetTypeID()) {
            CFTypeRef cur = CFDictionaryGetValue((CFDictionaryRef)pm, CFSTR("CurrentPowerState"));
            if (cur && CFGetTypeID(cur) == CFNumberGetTypeID()) {
                SInt32 v = -1;
                if (CFNumberGetValue((CFNumberRef)cur, kCFNumberSInt32Type, &v))
                    state = (int)v;
            }
        }
        CFRelease(pm);
    }
    return state;
}

static int gpu_is_sleeping(void) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NinpiaKMD"));
    if (svc == MACH_PORT_NULL) return 0;
    io_registry_entry_t parent = MACH_PORT_NULL;
    kern_return_t kr = IORegistryEntryGetParentEntry(svc, kIOServicePlane, &parent);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || parent == MACH_PORT_NULL) return 0;
    CFTypeRef prop = IORegistryEntryCreateCFProperty(parent, CFSTR("ninpia-gpu-sleeping"), kCFAllocatorDefault, 0);
    IOObjectRelease(parent);
    int sleeping = 0;
    if (prop) {
        if (CFGetTypeID(prop) == CFBooleanGetTypeID() && prop == kCFBooleanTrue)
            sleeping = 1;
        CFRelease(prop);
    }
    return sleeping;
}

static int wifi_is_on(void) {
    FILE *fp = popen(NETWORKSETUP_BIN " -getairportpower " WIFI_IFACE " 2>/dev/null", "r");
    if (!fp) return 0;
    char line[128];
    int on = 0;
    while (fgets(line, sizeof(line), fp)) {
        if (strstr(line, ": On") != NULL) {
            on = 1;
            break;
        }
    }
    pclose(fp);
    return on;
}

static int wifi_set_power(int on) {
    char *const argv[] = { NETWORKSETUP_BIN, "-setairportpower", WIFI_IFACE, on ? "on" : "off", NULL };
    return run_cmd(argv);
}

static int wifi_link_active(void) {
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) return 0;
    struct ifmediareq ifmr;
    memset(&ifmr, 0, sizeof(ifmr));
    strlcpy(ifmr.ifm_name, WIFI_IFACE, sizeof(ifmr.ifm_name));
    int active = 0;
    if (ioctl(sock, SIOCGIFMEDIA, &ifmr) == 0) {
        if ((ifmr.ifm_status & (IFM_AVALID | IFM_ACTIVE)) == (IFM_AVALID | IFM_ACTIVE))
            active = 1;
    }
    close(sock);
    return active;
}

static void *gCoreWifiHandle = NULL;
static pthread_once_t gCoreWifiOnce = PTHREAD_ONCE_INIT;

static void load_corewifi_once(void) {
    gCoreWifiHandle = dlopen("/System/Library/PrivateFrameworks/CoreWiFi.framework/CoreWiFi",
                             RTLD_LAZY | RTLD_LOCAL);
}

static void *load_corewifi(void) {
    pthread_once(&gCoreWifiOnce, load_corewifi_once);
    return gCoreWifiHandle;
}

/*
 * Snapshot the currently associated CWFNetworkProfile (opaque in-memory CoreWiFi object,
 * zero password/SSID logging) right before sleep so wake Attempt 1 can target the exact
 * pre-sleep network directly instead of waiting ~9s for a 38-channel full scan.
 */
static void save_current_wifi_profile(void) {
    if (!load_corewifi()) return;
    Class icls = objc_getClass("CWFInterface");
    if (!icls) return;

    void *pool = objc_autoreleasePoolPush();
    typedef id (*msg_id_fn)(id, SEL);
    typedef void (*msg_void_fn)(id, SEL);

    id iface = ((msg_id_fn)objc_msgSend)((id)icls, sel_registerName("alloc"));
    if (iface)
        iface = ((msg_id_fn)objc_msgSend)(iface, sel_registerName("init"));

    id prof = nil;
    if (iface) {
        ((msg_void_fn)objc_msgSend)(iface, sel_registerName("activate"));
        prof = ((msg_id_fn)objc_msgSend)(iface, sel_registerName("currentKnownNetworkProfile"));
        if (prof)
            prof = ((msg_id_fn)objc_msgSend)(prof, sel_registerName("retain"));
        ((msg_void_fn)objc_msgSend)(iface, sel_registerName("invalidate"));
        ((msg_void_fn)objc_msgSend)(iface, sel_registerName("release"));
    }
    objc_autoreleasePoolPop(pool);

    pthread_mutex_lock(&gWifiProfLock);
    id old = gSavedWifiProfile;
    gSavedWifiProfile = prof;
    pthread_mutex_unlock(&gWifiProfLock);
    if (old) {
        void *pool2 = objc_autoreleasePoolPush();
        ((msg_void_fn)objc_msgSend)(old, sel_registerName("release"));
        objc_autoreleasePoolPop(pool2);
    }
}

static id copy_saved_wifi_profile(void) {
    typedef id (*msg_id_fn)(id, SEL);
    pthread_mutex_lock(&gWifiProfLock);
    id prof = gSavedWifiProfile;
    if (prof)
        prof = ((msg_id_fn)objc_msgSend)(prof, sel_registerName("retain"));
    pthread_mutex_unlock(&gWifiProfLock);
    return prof;
}

/*
 * Trigger native airportd AutoJoin in mode=default (maxCacheAge=20000ms, trigger=power_on)
 * via CoreWiFi CWFInterface. Needed after S0i3 because ForbiddenItlwm returns kIOReturnNotReady
 * (-536870184) for ~150ms right after setairportpower en0 on, causing airportd's initial
 * power_on AutoJoin to drop into retry(ac) mode=best whose ~1.6-1.9s maxCacheAge rejects
 * ForbiddenItlwm's ~2-3s scan timestamps for deferrable networks (WPA/WPA2-Mixed, hotspots).
 * Never reads or stores any passwords or modifies the user's preferred network list.
 */
static int trigger_corewifi_autojoin(id target_profile) {
    if (!load_corewifi())
        return -1;
    Class icls = objc_getClass("CWFInterface");
    Class pcls = objc_getClass("CWFAutoJoinParameters");
    if (!icls || !pcls)
        return -2;

    void *pool = objc_autoreleasePoolPush();
    typedef id (*msg_id_fn)(id, SEL);
    typedef void (*msg_void_fn)(id, SEL);
    typedef void (*msg_set_i64_fn)(id, SEL, int64_t);
    typedef void (*msg_set_id_fn)(id, SEL, id);
    typedef signed char (*msg_autojoin_fn)(id, SEL, id, id *);

    id iface = ((msg_id_fn)objc_msgSend)((id)icls, sel_registerName("alloc"));
    if (iface)
        iface = ((msg_id_fn)objc_msgSend)(iface, sel_registerName("init"));
    id params = ((msg_id_fn)objc_msgSend)((id)pcls, sel_registerName("alloc"));
    if (params)
        params = ((msg_id_fn)objc_msgSend)(params, sel_registerName("init"));

    int rc = -3;
    if (iface && params) {
        ((msg_void_fn)objc_msgSend)(iface, sel_registerName("activate"));
        /* trigger=8 (power_on), mode=1 (default: maxCacheAge=20000ms) */
        ((msg_set_i64_fn)objc_msgSend)(params, sel_registerName("setTrigger:"), 8);
        ((msg_set_i64_fn)objc_msgSend)(params, sel_registerName("setMode:"), 1);
        if (target_profile)
            ((msg_set_id_fn)objc_msgSend)(params, sel_registerName("setTargetNetworkProfile:"), target_profile);
        id err = nil;
        signed char ok = ((msg_autojoin_fn)objc_msgSend)(
            iface, sel_registerName("performAutoJoinWithParameters:error:"), params, &err);
        rc = ok ? 0 : -4;
        ((msg_void_fn)objc_msgSend)(iface, sel_registerName("invalidate"));
    }
    if (params)
        ((msg_void_fn)objc_msgSend)(params, sel_registerName("release"));
    if (iface)
        ((msg_void_fn)objc_msgSend)(iface, sel_registerName("release"));
    objc_autoreleasePoolPop(pool);
    return rc;
}

/* Sleep up to total_ms, exiting early if link becomes active (when check_link=1) or wake generation changes. */
static int wait_for_link_or_gen(int total_ms, uint32_t gen, int check_link, int *elapsed_out) {
    int elapsed = 0;
    while (elapsed < total_ms) {
        if (__atomic_load_n(&gWifiWakeGen, __ATOMIC_ACQUIRE) != gen || __atomic_load_n(&gDidS0i3Sleep, __ATOMIC_ACQUIRE)) {
            if (elapsed_out) *elapsed_out = elapsed;
            return -1;
        }
        if (check_link && wifi_link_active()) {
            if (elapsed_out) *elapsed_out = elapsed;
            return 1;
        }
        usleep(250000);
        elapsed += 250;
    }
    if (elapsed_out) *elapsed_out = elapsed;
    if (__atomic_load_n(&gWifiWakeGen, __ATOMIC_ACQUIRE) != gen || __atomic_load_n(&gDidS0i3Sleep, __ATOMIC_ACQUIRE))
        return -1;
    return (check_link && wifi_link_active()) ? 1 : 0;
}

static void *wifi_autojoin_watchdog_thread(void *arg) {
    const uint32_t gen = (uint32_t)(uintptr_t)arg;
    typedef void (*msg_void_fn)(id, SEL);
    id saved_prof = copy_saved_wifi_profile();
    int total_ms = 0, step_ms = 0;

    /* Phase 0: let ForbiddenItlwm finish its ~150-400ms post-power-on kIOReturnNotReady window */
    int st = wait_for_link_or_gen(1500, gen, 1, &step_ms);
    total_ms += step_ms;
    if (st != 0) {
        if (st == 1)
            log_msg("wifiAutoJoin(gen=%u): %s active naturally at +%dms", gen, WIFI_IFACE, total_ms);
        goto done;
    }

    /*
     * Attempt 1 (+1.5s): if we captured the pre-sleep profile, target it directly (~5s join);
     * otherwise trigger general mode=default AutoJoin. Wait up to 8s (targeted) or 16s (general)
     * polling every 250ms so we never preempt an in-flight join.
     * Attempt 2 (+9.5s / +17.5s): general mode=default (target=nil) in case user moved locations.
     * Attempt 3 (+25.5s): final general fallback.
     */
    for (int attempt = 1; attempt <= 3; attempt++) {
        if (!wifi_is_on()) {
            log_msg("wifiAutoJoin(gen=%u): %s powered off by user, stopping", gen, WIFI_IFACE);
            goto done;
        }
        id target = (attempt == 1) ? saved_prof : nil;
        int rc = trigger_corewifi_autojoin(target);
        log_msg("wifiAutoJoin(gen=%u): nudged CoreWiFi AutoJoin(power_on/default, %s) attempt=%d at +%dms rc=%d",
                gen, target ? "target=prev" : "target=all", attempt, total_ms, rc);

        int wait_budget = (attempt == 1 && target != nil) ? 10000 : 16000;
        st = wait_for_link_or_gen(wait_budget, gen, 1, &step_ms);
        total_ms += step_ms;
        if (st == 1) {
            log_msg("wifiAutoJoin(gen=%u): %s active at +%dms (after attempt=%d)",
                    gen, WIFI_IFACE, total_ms, attempt);
            goto done;
        }
        if (st < 0)
            goto done;
    }

    log_msg("wifiAutoJoin(gen=%u): %s still inactive after %dms", gen, WIFI_IFACE, total_ms);

done:
    if (saved_prof) {
        void *pool = objc_autoreleasePoolPush();
        ((msg_void_fn)objc_msgSend)(saved_prof, sel_registerName("release"));
        objc_autoreleasePoolPop(pool);
    }
    return NULL;
}

static void start_wifi_autojoin_watchdog(void) {
    uint32_t gen = __atomic_add_fetch(&gWifiWakeGen, 1u, __ATOMIC_ACQ_REL);
    pthread_t tid;
    if (pthread_create(&tid, NULL, wifi_autojoin_watchdog_thread, (void *)(uintptr_t)gen) == 0) {
        pthread_detach(tid);
    }
}

static void *startup_wifi_restore_thread(void *arg) {
    (void)arg;
    for (int attempt = 1; attempt <= 15; attempt++) {
        if (wifi_is_on()) {
            log_msg("startup: Wi-Fi %s already on (attempt %d)", WIFI_IFACE, attempt);
            return NULL;
        }
        int rc = wifi_set_power(1);
        if (rc == 0 && wifi_is_on()) {
            log_msg("startup: restored Wi-Fi %s=on after stale S0i3 pause (attempt %d)", WIFI_IFACE, attempt);
            start_wifi_autojoin_watchdog();
            return NULL;
        }
        sleep(1);
    }
    log_msg("startup: WARN Wi-Fi %s did not report on after 15 attempts", WIFI_IFACE);
    return NULL;
}

static void restore_wake_guards(const char *why) {
    if (gPmMsWas > 0) {
        sysctl_set_int("debug.ninpia_pm_ms", gPmMsWas);
        log_msg("restoreGuards(%s): debug.ninpia_pm_ms=%d", why, gPmMsWas);
        gPmMsWas = 0;
    }
    if (gWifiPaused) {
        wifi_set_power(1);
        gWifiPaused = 0;
        log_msg("restoreGuards(%s): Wi-Fi %s=on", why, WIFI_IFACE);
        start_wifi_autojoin_watchdog();
    }
}

static uint32_t level_to_duty(uint32_t level) {
    if (level > 1024u) level = 1024u;
    uint64_t frac = ((uint64_t)level * 0x10000ull) / 1024ull;
    if (level && frac < 0x10000ull / 100ull)
        frac = 0x10000ull / 100ull;
    uint64_t prod = frac * 0x0fa0ull;
    uint64_t cnt64 = (prod >> 12) + ((prod >> 11) & 1ull);
    uint32_t cnt = (cnt64 > 0xFFFFull) ? 0xFFFFu : (uint32_t)cnt64;
    return 0xC0000000u | cnt;
}

static int read_iokit_brightness_level(uint32_t *out_level) {
    if (!out_level) return -1;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleBacklightDisplay"));
    if (svc == MACH_PORT_NULL) return -1;
    CFTypeRef params = IORegistryEntryCreateCFProperty(svc, CFSTR("IODisplayParameters"), kCFAllocatorDefault, 0);
    IOObjectRelease(svc);
    if (!params || CFGetTypeID(params) != CFDictionaryGetTypeID()) {
        if (params) CFRelease(params);
        return -1;
    }
    int rc = -1;
    // Tahoe Control Center & brightness keys update "linear-brightness" while "brightness" stays stale at boot value.
    // If "linear-brightness" exists and is 0 (display already blanked pre-sleep), do NOT fall back to stale "brightness".
    CFTypeRef bdict = CFDictionaryGetValue((CFDictionaryRef)params, CFSTR("linear-brightness"));
    if (!bdict)
        bdict = CFDictionaryGetValue((CFDictionaryRef)params, CFSTR("brightness"));
    if (bdict && CFGetTypeID(bdict) == CFDictionaryGetTypeID()) {
        CFTypeRef num = CFDictionaryGetValue((CFDictionaryRef)bdict, CFSTR("value"));
        if (num && CFGetTypeID(num) == CFNumberGetTypeID()) {
            SInt32 v = 0;
            if (CFNumberGetValue((CFNumberRef)num, kCFNumberSInt32Type, &v) && v >= 1 && v <= 1024) {
                *out_level = (uint32_t)v;
                rc = 0;
            }
        }
    }
    CFRelease(params);
    return rc;
}

static int read_nvram_backlight_level(uint32_t *out_level) {
    if (!out_level) return -1;
    io_registry_entry_t opts = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/options");
    if (opts == MACH_PORT_NULL) return -1;
    CFTypeRef prop = IORegistryEntryCreateCFProperty(opts, CFSTR("ninpia-backlight"), kCFAllocatorDefault, 0);
    IOObjectRelease(opts);
    int rc = -1;
    if (prop && CFGetTypeID(prop) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)prop) == (CFIndex)sizeof(uint32_t)) {
        uint32_t v = 0;
        CFDataGetBytes((CFDataRef)prop, CFRangeMake(0, sizeof(v)), (UInt8 *)&v);
        if (v >= 16u && v <= 1024u) {
            *out_level = v;
            rc = 0;
        }
    }
    if (prop) CFRelease(prop);
    return rc;
}

static void sync_live_duty(int allow_mmio) {
    uint32_t lvl = 0;
    if (read_iokit_brightness_level(&lvl) == 0) {
        gSavedLevel = lvl;
        snprintf(gSavedDuty, sizeof(gSavedDuty), "0x%08x", level_to_duty(lvl));
        gDutyValid = 1;
        return;
    }
    if (allow_mmio) {
        char pwr[32], duty[32];
        if (read_reg_hex("0x63d4", pwr, sizeof(pwr)) == 0 &&
            read_reg_hex("0x63d9", duty, sizeof(duty)) == 0) {
            unsigned long pv = strtoul(pwr, NULL, 16);
            unsigned long dv = strtoul(duty, NULL, 16);
            if ((pv & 1ul) != 0 && (dv & 0x80000000ul) != 0 && (dv & 0xFFFFul) >= 0x0100ul) {
                gSavedLevel = (uint32_t)(((uint64_t)(dv & 0xFFFFul) * 1024ull) / 0xFA00ull);
                snprintf(gSavedDuty, sizeof(gSavedDuty), "0x%08lx", dv);
                gDutyValid = 1;
                return;
            }
        }
    }
    if (!gDutyValid && read_nvram_backlight_level(&lvl) == 0) {
        gSavedLevel = lvl;
        snprintf(gSavedDuty, sizeof(gSavedDuty), "0x%08x", level_to_duty(lvl));
        gDutyValid = 1;
    }
}

static void log_msg_impl(int do_fsync, const char *fmt, va_list ap) {
    pthread_mutex_lock(&gLogLock);
    int fd = open(LOG_FILE, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0644);
    FILE *fp = (fd >= 0) ? fdopen(fd, "a") : NULL;
    if (!fp) {
        if (fd >= 0) close(fd);
        pthread_mutex_unlock(&gLogLock);
        return;
    }
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char tbuf[32];
    strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", &tm_now);
    fprintf(fp, "[%s] ", tbuf);
    vfprintf(fp, fmt, ap);
    fputc('\n', fp);
    fflush(fp);
    if (do_fsync)
        fsync(fileno(fp));
    fclose(fp);
    pthread_mutex_unlock(&gLogLock);
}

static void log_msg(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_msg_impl(0, fmt, ap);
    va_end(ap);
}

static void log_msg_sync(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_msg_impl(1, fmt, ap);
    va_end(ap);
}

static int sysctl_get_int(const char *name, int fallback) {
    int val = fallback;
    size_t sz = sizeof(val);
    if (sysctlbyname(name, &val, &sz, NULL, 0) != 0)
        return fallback;
    return val;
}

static int64_t sysctl_get_i64(const char *name, int64_t fallback) {
    int64_t val64 = fallback;
    size_t sz = sizeof(val64);
    if (sysctlbyname(name, &val64, &sz, NULL, 0) == 0) {
        if (sz == sizeof(int64_t))
            return val64;
        if (sz == sizeof(int32_t)) {
            int32_t v32 = 0;
            memcpy(&v32, &val64, sizeof(v32));
            return (int64_t)v32;
        }
    }
    return fallback;
}

static int sysctl_set_int(const char *name, int val) {
    return sysctlbyname(name, NULL, NULL, &val, sizeof(val));
}

static int sysctl_get_str(const char *name, char *buf, size_t sz) {
    if (!buf || sz == 0) return -1;
    buf[0] = '\0';
    size_t len = sz - 1;
    if (sysctlbyname(name, buf, &len, NULL, 0) != 0)
        return -1;
    if (len >= sz) len = sz - 1;
    buf[len] = '\0';
    return 0;
}

static void darkwake_timer_cb(CFRunLoopTimerRef timer, void *info);

static void disarm_darkwake_timer(void) {
    if (gDwTimer) {
        CFRunLoopTimerInvalidate(gDwTimer);
        CFRelease(gDwTimer);
        gDwTimer = NULL;
    }
}

static void arm_darkwake_timer(void) {
    if (gDwTimer) return;
    gDwTimer = CFRunLoopTimerCreate(
        kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + 0.5, 0.5, 0, 0, darkwake_timer_cb, NULL);
    if (gDwTimer)
        CFRunLoopAddTimer(CFRunLoopGetMain(), gDwTimer, kCFRunLoopCommonModes);
}

static void release_promote_assertion(void) {
    if (gPromoteAid != 0) {
        IOPMAssertionRelease(gPromoteAid);
        gPromoteAid = 0;
    }
    gPromoteTicks = 0;
    if (!__atomic_load_n(&gDidS0i3Sleep, __ATOMIC_ACQUIRE))
        disarm_darkwake_timer();
}

static int otg0_hex_is_enabled(const char *hex) {
    if (!hex || hex[0] == '\0') return 0;
    char *endp = NULL;
    unsigned long v = strtoul(hex, &endp, 0);
    if (endp == hex || v == 0xFFFFFFFFul) return 0;
    return (v & 1ul) != 0ul;
}

static void darkwake_timer_cb(CFRunLoopTimerRef timer, void *info) {
    (void)timer;
    (void)info;

    if (gPromoteAid != 0) {
        if (--gPromoteTicks <= 0) {
            release_promote_assertion();
        }
    }

    if (!__atomic_load_n(&gDidS0i3Sleep, __ATOMIC_ACQUIRE)) {
        if (gPromoteAid == 0)
            disarm_darkwake_timer();
        return;
    }

    if (access(TEST_LOCK_FILE, F_OK) == 0)
        return;

    const uint64_t now = mono_ms();
    const int prev = gFsm.prev_sleeps;
    const int cur_sleeps = sysctl_get_int("debug.ninpia_s0ix_sleeps", prev);
    const unsigned long lids = read_lid_state();
    const int gpu_slp = gpu_is_sleeping();
    const int wr_pwr = read_wrangler_power_state();

    unsigned long w0 = 0, pm1_sts = 0, gpe0_sts = 0;
    if (cur_sleeps > prev) {
        const int cur_lid_aborts = sysctl_get_int("debug.ninpia_s0ix_lid_reopen_aborts", gFsm.prev_lid_aborts);
        ninpia_s0ix_fsm_observe_lid_aborts(&gFsm, cur_lid_aborts);
        char gbuf[2048];
        if (sysctl_get_str("debug.ninpia_s0ix_gpio_diag", gbuf, sizeof(gbuf)) == 0) {
            const char *pw0 = strstr(gbuf, " w0=0x");
            if (pw0) w0 = strtoul(pw0 + 6, NULL, 16);
        }
        char sbuf[512];
        if (sysctl_get_str("debug.ninpia_s0ix_stat", sbuf, sizeof(sbuf)) == 0) {
            const char *p1 = strstr(sbuf, "pm1_sts=0x");
            if (p1) pm1_sts = strtoul(p1 + 10, NULL, 16);
            const char *pg = strstr(sbuf, "gpe0_sts=0x");
            if (pg) gpe0_sts = strtoul(pg + 11, NULL, 16);
        }
        if (pm1_sts == 0 && gpe0_sts == 0 &&
            sysctl_get_str("debug.ninpia_s0ix_ioapic_wake", sbuf, sizeof(sbuf)) == 0) {
            const char *p1 = strstr(sbuf, "pm1_sts=0x");
            if (p1) pm1_sts = strtoul(p1 + 10, NULL, 16);
            const char *pg = strstr(sbuf, "gpe0_sts=0x");
            if (pg) gpe0_sts = strtoul(pg + 11, NULL, 16);
        }
    }

    int otg0_lit = 0;
    if (ninpia_s0ix_fsm_should_probe_otg0(&gFsm, cur_sleeps, lids, gpu_slp, wr_pwr, now)) {
        char otg0[32];
        if (read_reg_hex("0x5001", otg0, sizeof(otg0)) == 0 && otg0_hex_is_enabled(otg0))
            otg0_lit = 1;
    }

    const NinpiaS0ixAction act = ninpia_s0ix_fsm_on_poll_tick(
        &gFsm, cur_sleeps, lids, gpu_slp, wr_pwr, otg0_lit, w0, pm1_sts, gpe0_sts, now);
    gPrevSleeps = gFsm.prev_sleeps;

    if (act == NINPIA_S0IX_ACT_PROMOTE_DARKWAKE) {
        io_registry_entry_t wr = IORegistryEntryFromPath(kIOMainPortDefault, "IOService:/IOResources/IODisplayWrangler");
        kern_return_t wkr = KERN_FAILURE;
        if (wr != MACH_PORT_NULL) {
            wkr = IORegistryEntrySetCFProperty(wr, CFSTR("IORequestIdle"), kCFBooleanFalse);
            IOObjectRelease(wr);
        }
        release_promote_assertion();
        IOReturn kr = IOPMAssertionDeclareUserActivity(CFSTR("NinpiaPwrBtnFullWake"), kIOPMUserActiveLocal, &gPromoteAid);
        if (kr == kIOReturnSuccess)
            gPromoteTicks = 16;
        log_msg_sync("darkWakePromote: sleeps=%d->%d w0=0x%08lx pm1=0x%04lx gpe0=0x%08lx lids=0x%02lx wr=0x%x ua=0x%x",
                     prev, cur_sleeps, w0, pm1_sts, gpe0_sts, lids, wkr, kr);
    } else if (act == NINPIA_S0IX_ACT_STAY_DARKWAKE) {
        log_msg_sync("darkWake(stay): sleeps=%d->%d w0=0x%08lx pm1=0x%04lx gpe0=0x%08lx lids=0x%02lx -> keeping screen off",
                     prev, cur_sleeps, w0, pm1_sts, gpe0_sts, lids);
    } else if (act == NINPIA_S0IX_ACT_RECOVER_ABORTED) {
        __atomic_store_n(&gDidS0i3Sleep, 0, __ATOMIC_RELEASE);
        log_msg_sync("abortedSleepWatchdog: sleeps=%d lids=0x%02lx wr_pwr=%d gpu_slp=%d otg0_lit=%d -> recovering eDP & Wi-Fi",
                     cur_sleeps, lids, wr_pwr, gpu_slp, otg0_lit);
        io_registry_entry_t wr = IORegistryEntryFromPath(kIOMainPortDefault, "IOService:/IOResources/IODisplayWrangler");
        if (wr != MACH_PORT_NULL) {
            (void)IORegistryEntrySetCFProperty(wr, CFSTR("IORequestIdle"), kCFBooleanFalse);
            IOObjectRelease(wr);
        }
        recover_from_s0i3_sleep("aborted-watchdog", 1);
    }
}

static void read_sleep_mode(char *buf, size_t sz) {
    snprintf(buf, sz, "s0i3");
    FILE *fp = fopen(MODE_FILE, "r");
    if (!fp) return;
    char tmp[64];
    if (fgets(tmp, sizeof(tmp), fp)) {
        char *p = tmp;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        size_t n = strlen(p);
        while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '\r' || p[n - 1] == '\n'))
            p[--n] = '\0';
        if (strcmp(p, "s0i3") == 0 || strcmp(p, "shallow") == 0 || strcmp(p, "display") == 0)
            snprintf(buf, sz, "%s", p);
    }
    fclose(fp);
}

static int run_cmd_env(char *const argv[], const char *k1, const char *v1, const char *k2, const char *v2) {
    /* Use posix_spawn + explicit envp instead of fork()+setenv() to avoid deadlocking on malloc/environ locks in a multi-threaded ObjC process. */
    size_t nenv = 0;
    if (environ) {
        while (environ[nenv]) nenv++;
    }
    char **child_env = (char **)calloc(nenv + 3, sizeof(char *));
    if (!child_env) return -1;
    char *kv1 = NULL, *kv2 = NULL;
    size_t k1len = k1 ? strlen(k1) : 0;
    size_t k2len = k2 ? strlen(k2) : 0;
    size_t out = 0;
    for (size_t i = 0; i < nenv; i++) {
        const char *e = environ[i];
        if (k1 && strncmp(e, k1, k1len) == 0 && e[k1len] == '=') continue;
        if (k2 && strncmp(e, k2, k2len) == 0 && e[k2len] == '=') continue;
        child_env[out++] = (char *)e;
    }
    if (k1 && v1 && asprintf(&kv1, "%s=%s", k1, v1) >= 0) child_env[out++] = kv1;
    if (k2 && v2 && asprintf(&kv2, "%s=%s", k2, v2) >= 0) child_env[out++] = kv2;
    child_env[out] = NULL;

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, LOG_FILE, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0644);
    posix_spawn_file_actions_adddup2(&fa, STDOUT_FILENO, STDERR_FILENO);

    pid_t pid = 0;
    int sp_rc = posix_spawn(&pid, argv[0], &fa, NULL, argv, child_env);
    posix_spawn_file_actions_destroy(&fa);
    free(kv1);
    free(kv2);
    free(child_env);
    if (sp_rc != 0) return -1;

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static int run_cmd(char *const argv[]) {
    return run_cmd_env(argv, NULL, NULL, NULL, NULL);
}

static int clean_stale_hdmid_lock(void) {
    if (access(HDMID_LOCK_DIR, F_OK) != 0)
        return 0;
    char pid_path[256];
    snprintf(pid_path, sizeof(pid_path), "%s/pid", HDMID_LOCK_DIR);
    FILE *fp = fopen(pid_path, "r");
    if (fp) {
        long pid = 0;
        int ok = (fscanf(fp, "%ld", &pid) == 1 && pid > 1);
        fclose(fp);
        if (ok && (kill((pid_t)pid, 0) == 0 || errno == EPERM))
            return 1; /* Live holder */
        unlink(pid_path);
    } else {
        /* Legacy/crashed lock dir without a pid file: clean if >2s old */
        struct stat st;
        if (lstat(HDMID_LOCK_DIR, &st) == 0 && (time(NULL) - st.st_mtime) < 2)
            return 1;
    }
    if (rmdir(HDMID_LOCK_DIR) == 0) {
        log_msg("lock: removed stale %s", HDMID_LOCK_DIR);
        return 0;
    }
    return 1;
}

static void pause_ext_displays_for_s0i3(void) {
    for (int i = 0; i < 30 && clean_stale_hdmid_lock() != 0; i++)
        usleep(100000);

    int hw = sysctl_get_int("debug.ninpia_fb1_hw", 0);
    int off_any = 0;
    if (hw > 0 && (hw & 0x08) != 0) {
        log_msg("willSleep(s0i3): turning off HDMI (pipe 1, hw=%d)", hw);
        char *const argv[] = { "/bin/bash", "/Users/Shared/ninpia/display/ninpia_hdmi_off.sh", NULL };
        (void)run_cmd(argv);
        off_any = 1;
    }
    if (hw > 0 && (hw & 0x10) != 0) {
        log_msg("willSleep(s0i3): turning off USB-C #1 (pipe 2, hw=%d)", hw);
        char *const argv[] = { "/bin/bash", "/Users/Shared/ninpia/display/ninpia_dp_off.sh", NULL };
        (void)run_cmd_env(argv, "PIPE", "2", "DP_PORT", "2");
        off_any = 1;
    }
    if (hw > 0 && (hw & 0x20) != 0) {
        log_msg("willSleep(s0i3): turning off USB-C #2 (pipe 3, hw=%d)", hw);
        char *const argv[] = { "/bin/bash", "/Users/Shared/ninpia/display/ninpia_dp_off.sh", NULL };
        (void)run_cmd_env(argv, "PIPE", "3", "DP_PORT", "3");
        off_any = 1;
    }
    if (off_any)
        usleep(100000);
}

static int read_reg_hex(const char *reg, char *out, size_t outsz) {
    out[0] = '\0';
    char cmd[160];
    snprintf(cmd, sizeof(cmd), "%s regs %s 2>/dev/null", NINPIACTL_BIN, reg);
    FILE *fp = popen(cmd, "r");
    if (!fp) return -1;
    char line[128];
    int ok = -1;
    while (fgets(line, sizeof(line), fp)) {
        char addr[32], val[32];
        if (sscanf(line, "%31s %31s", addr, val) == 2 && strncmp(addr, "0x", 2) == 0 && strncmp(val, "0x", 2) == 0) {
            snprintf(out, outsz, "%s", val);
            ok = 0;
            break;
        }
    }
    pclose(fp);
    return ok;
}

static void recover_from_s0i3_sleep(const char *reason, int force_aborted) {
    int cur_sleeps_now = sysctl_get_int("debug.ninpia_s0ix_sleeps", gPrevSleeps);
    int did_kern_sleep = (cur_sleeps_now > gSleepEnterSleeps);
    gPrevSleeps = cur_sleeps_now;
    gFsm.prev_sleeps = cur_sleeps_now;
    release_promote_assertion();

    int waited_ms = 0;
    int cur_wakes = gPrevGpuWakes;
    int aborted_sleep = force_aborted ? 1 : 0;
    if (!force_aborted) {
        for (int i = 0; i < 60; i++) {
            cur_wakes = sysctl_get_int("debug.ninpia_deep_idle_wakes", 0);
            if (cur_wakes > gPrevGpuWakes)
                break;
            if (!did_kern_sleep) {
                cur_sleeps_now = sysctl_get_int("debug.ninpia_s0ix_sleeps", gPrevSleeps);
                if (cur_sleeps_now > gSleepEnterSleeps) {
                    did_kern_sleep = 1;
                    gPrevSleeps = cur_sleeps_now;
                    gFsm.prev_sleeps = cur_sleeps_now;
                }
            }
            if (i >= 6 && !did_kern_sleep && !gpu_is_sleeping()) {
                aborted_sleep = 1;
                break;
            }
            usleep(50000);
            waited_ms += 50;
        }
    }
    gSleepEnterSleeps = cur_sleeps_now;

    char zc_arg[8], mmvm_arg[8];
    snprintf(zc_arg, sizeof(zc_arg), "%d", gZcWas);
    snprintf(mmvm_arg, sizeof(mmvm_arg), "%d", gMmvmWas);
    log_msg_sync("%s(s0i3): gpu_wakes=%d->%d (waited=%dms aborted=%d) s0i3=%d last_ms=%d wf=%d stage=%d -> running edp-on.sh",
                 reason, gPrevGpuWakes, cur_wakes, waited_ms, aborted_sleep,
                 sysctl_get_int("debug.ninpia_s0ix_s0i3_status", -1),
                 sysctl_get_int("debug.ninpia_s0ix_s0i3_last_ms", 0),
                 sysctl_get_int("debug.ninpia_wake_flags", 0),
                 sysctl_get_int("debug.ninpia_wake_stage", -1));

    char *const edp_argv[] = { "/bin/bash", EDP_ON_SH, gSavedDuty, zc_arg, mmvm_arg, NULL };
    int rc = run_cmd(edp_argv);

    if (gHdmidPaused) {
        unlink(HDMI_OFF_FILE);
        gHdmidPaused = 0;
    }
    restore_wake_guards(reason);

    log_msg_sync("%s(s0i3): ninpia_edp_on.sh rc=%d vcn=%d iop_ok=%lld",
                 reason, rc, sysctl_get_int("debug.ninpia_vcn", 0),
                 (long long)sysctl_get_i64("debug.ninpia_disp_iop_ok", 0));
    if (gPromoteAid == 0)
        disarm_darkwake_timer();
}

static void power_cb(void *refCon, io_service_t service, natural_t msgType, void *msgArg) {
    (void)refCon;
    (void)service;

    switch (msgType) {
    case kIOMessageCanSystemSleep: {
        char mode[32];
        read_sleep_mode(mode, sizeof(mode));
        if (strcmp(mode, "display") == 0 && access(TEST_LOCK_FILE, F_OK) != 0) {
            log_msg("canSleep(mode=display): vetoing idle system sleep via IOCancelPowerChange");
            IOCancelPowerChange(gRootPort, (long)msgArg);
        } else {
            IOAllowPowerChange(gRootPort, (long)msgArg);
        }
        break;
    }

    case kIOMessageSystemWillNotSleep: {
        if (access(TEST_LOCK_FILE, F_OK) == 0) {
            log_msg_sync("willNotSleep: %s present, deferring to test script", TEST_LOCK_FILE);
            ninpia_s0ix_fsm_reset_sleep(&gFsm);
            __atomic_store_n(&gDidS0i3Sleep, 0, __ATOMIC_RELEASE);
            restore_wake_guards("willNotSleep-testlock");
            break;
        }
        const NinpiaS0ixAction act = ninpia_s0ix_fsm_on_will_not_sleep(&gFsm);
        if (act == NINPIA_S0IX_ACT_RECOVER_ABORTED) {
            __atomic_store_n(&gDidS0i3Sleep, 0, __ATOMIC_RELEASE);
            log_msg_sync("willNotSleep: macOS aborted sleep after edpsuspend (lids=0x%02lx wr_pwr=%d) -> recovering immediately",
                         read_lid_state(), read_wrangler_power_state());
            recover_from_s0i3_sleep("willNotSleep", 1);
        } else {
            if (gShallowZcWas == 1 && access(ZEROCOPY_OFF_FILE, F_OK) != 0) {
                sysctl_set_int("debug.ninpia_fb_zc_faults", 0);
                sysctl_set_int("debug.ninpia_fb_zerocopy", 1);
                log_msg("willNotSleep(shallow): aborted sleep -> restored zerocopy=1");
            } else {
                log_msg("willNotSleep: idle (no pending s0i3 sleep)");
            }
            gShallowZcWas = 0;
        }
        break;
    }

    case kIOMessageSystemWillSleep: {
        if (access(TEST_LOCK_FILE, F_OK) == 0) {
            log_msg_sync("willSleep: %s present, deferring to test script", TEST_LOCK_FILE);
            ninpia_s0ix_fsm_reset_sleep(&gFsm);
            __atomic_store_n(&gDidS0i3Sleep, 0, __ATOMIC_RELEASE);
            IOAllowPowerChange(gRootPort, (long)msgArg);
            break;
        }

        char mode[32];
        read_sleep_mode(mode, sizeof(mode));

        if (strcmp(mode, "s0i3") == 0 && sysctl_get_int("debug.ninpia_deep_idle_resume", 0) == 1) {
            if (__atomic_load_n(&gDidS0i3Sleep, __ATOMIC_ACQUIRE)) {
                /* Re-sleeping after a headless DarkWake while DCN is still cold/suspended:
                 * preserve gZcWas/gMmvmWas/gPmMsWas/gSavedDuty and NEVER overwrite edp_globals.txt! */
                const int cur_sleeps = sysctl_get_int("debug.ninpia_s0ix_sleeps", gPrevSleeps);
                const int cur_lid_aborts = sysctl_get_int("debug.ninpia_s0ix_lid_reopen_aborts", gFsm.prev_lid_aborts);
                const unsigned long cur_lids = read_lid_state();
                gPrevGpuWakes = sysctl_get_int("debug.ninpia_deep_idle_wakes", gPrevGpuWakes);
                gPrevSleeps = cur_sleeps;
                ninpia_s0ix_fsm_resleep(&gFsm, cur_sleeps, cur_lids, mono_ms());
                ninpia_s0ix_fsm_set_lid_aborts(&gFsm, cur_lid_aborts);
                release_promote_assertion();
                arm_darkwake_timer();
                log_msg_sync("willSleep(darkwake-resleep): keeping golden edp_globals & zc=%d mmvm=%d sleeps=%d wakes=%d lids=0x%02lx",
                             gZcWas, gMmvmWas, cur_sleeps, gPrevGpuWakes, cur_lids);
                IOAllowPowerChange(gRootPort, (long)msgArg);
                break;
            }

            gPrevGpuWakes = sysctl_get_int("debug.ninpia_deep_idle_wakes", 0);
            gPrevSleeps = sysctl_get_int("debug.ninpia_s0ix_sleeps", 0);
            const int init_lid_aborts = sysctl_get_int("debug.ninpia_s0ix_lid_reopen_aborts", gFsm.prev_lid_aborts);
            gSleepEnterSleeps = gPrevSleeps;
            const unsigned long init_lids = read_lid_state();
            release_promote_assertion();
            gZcWas = sysctl_get_int("debug.ninpia_fb_zerocopy", 1);
            gMmvmWas = sysctl_get_int("debug.ninpia_mmvm", 1);

            sync_live_duty(1);

            int cur_pm_ms = sysctl_get_int("debug.ninpia_pm_ms", 0);
            if (cur_pm_ms > 0) {
                gPmMsWas = cur_pm_ms;
                sysctl_set_int("debug.ninpia_pm_ms", 0);
            }
            if (!gWifiPaused && wifi_is_on()) {
                __atomic_fetch_add(&gWifiWakeGen, 1u, __ATOMIC_RELEASE);
                save_current_wifi_profile();
                wifi_set_power(0);
                gWifiPaused = 1;
                usleep(200000);
            }

            log_msg_sync("willSleep(s0i3): prev_wakes=%d sleeps=%d lids=0x%02lx zc=%d mmvm=%d lvl=%u/1024 duty=%s pm_ms_was=%d wifi_paused=%d",
                         gPrevGpuWakes, gPrevSleeps, init_lids, gZcWas, gMmvmWas, gSavedLevel, gSavedDuty, gPmMsWas, gWifiPaused);

            /* 1. Arm Full wake curtain FIRST so draining Zero-Copy back to VMID=0 does not
             *    trigger wasted CPU BAR0 blits right before sleep teardown. */
            sysctl_set_int("debug.ninpia_fb_wake_curtain", 1);
            sysctl_set_int("debug.ninpia_fb_zerocopy", 0);
            usleep(150000);

            /* 2. Save live DCN globals */
            char *const save_argv[] = { NINPIADMUB_BIN, "edpsave", EDP_GLOBALS, NULL };
            (void)run_cmd(save_argv);

            /* 3. Pause local.hdmid while DCN/DMUB transitions through D3 */
            int fd = open(HDMI_OFF_FILE, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW, 0644);
            if (fd >= 0) {
                const char tag[] = "ninpias0ixd\n";
                (void)write(fd, tag, sizeof(tag) - 1);
                close(fd);
                gHdmidPaused = 1;
            }

            /* 3b. Shut down any active external pipes (preserve fb online state for layout) before DMUB D3 */
            pause_ext_displays_for_s0i3();

            /* 4. Blank Pipe 0 + DP0/OTG0 off + UNIPHY_A off + DMUB D3 */
            char *const susp_argv[] = { NINPIADMUB_BIN, "edpsuspend", NULL };
            int rc = run_cmd(susp_argv);
            log_msg_sync("willSleep(s0i3): edpsuspend rc=%d, calling IOAllowPowerChange", rc);
            /* Preserve saw_lid_closed if lid was closed at EITHER willSleep entry or post-edpsuspend,
             * matching kernel gLidClosedAtSleep so reopening during edpsuspend never strands DarkWake. */
            ninpia_s0ix_fsm_enter_sleep(&gFsm, gPrevSleeps, init_lids & read_lid_state(), mono_ms());
            ninpia_s0ix_fsm_set_lid_aborts(&gFsm, init_lid_aborts);
            __atomic_store_n(&gDidS0i3Sleep, 1, __ATOMIC_RELEASE);
            arm_darkwake_timer();
        } else {
            /* Issue #8/#12: drain VMID15 zero-copy back to VMID=0 + L1 TLB=0 BEFORE shallow
             * sleep so wake never scans a stale cached slot or latches a DCN VM fault. */
            const int cur_zc = sysctl_get_int("debug.ninpia_fb_zerocopy", 0);
            if (cur_zc == 1) {
                gShallowZcWas = 1;
                sysctl_set_int("debug.ninpia_fb_zerocopy", 0);
                usleep(30000);
            } else {
                gShallowZcWas = 0;
            }
            log_msg_sync("willSleep(mode=%s): shallow drain zc=%d->0, calling IOAllowPowerChange",
                         mode, gShallowZcWas);
            ninpia_s0ix_fsm_reset_sleep(&gFsm);
            __atomic_store_n(&gDidS0i3Sleep, 0, __ATOMIC_RELEASE);
            disarm_darkwake_timer();
        }

        IOAllowPowerChange(gRootPort, (long)msgArg);
        break;
    }

    case kIOMessageSystemHasPoweredOn: {
        if (access(TEST_LOCK_FILE, F_OK) == 0) {
            log_msg_sync("poweredOn: %s present, deferring to test script", TEST_LOCK_FILE);
            ninpia_s0ix_fsm_reset_sleep(&gFsm);
            __atomic_store_n(&gDidS0i3Sleep, 0, __ATOMIC_RELEASE);
            restore_wake_guards("poweredOn-testlock");
            break;
        }

        if (ninpia_s0ix_fsm_on_powered_on(&gFsm) || __atomic_exchange_n(&gDidS0i3Sleep, 0, __ATOMIC_ACQ_REL)) {
            __atomic_store_n(&gDidS0i3Sleep, 0, __ATOMIC_RELEASE);
            recover_from_s0i3_sleep("poweredOn", 0);
        } else {
            const int want_shallow_zc = gShallowZcWas;
            gShallowZcWas = 0;
            char otg0[32];
            int iop_ok_live = 0;
            if (read_reg_hex("0x5001", otg0, sizeof(otg0)) == 0 && !otg0_hex_is_enabled(otg0)) {
                log_msg("poweredOn(shallow): OTG0=%s disabled (bit0=0), running fallback edp-on.sh (zc=%d)",
                        otg0, want_shallow_zc);
                char *const edp_argv[] = {
                    "/bin/bash", EDP_ON_SH, gSavedDuty,
                    (want_shallow_zc && access(ZEROCOPY_OFF_FILE, F_OK) != 0) ? "1" : "0", "1", NULL
                };
                (void)run_cmd(edp_argv);
            } else {
                // Issue #5/#8: Verify head0 IOP frames actually advance after shallow wake.
                // Replay s0i3 Step 9 (forceWake + NinpiaAccelerator::resumeDisplay + ninpia_userwake)
                // with a second escalation pass if head0 IOP stalls after long overnight sleep.
                const char *iop_key = "debug.ninpia_disp_iop_ok_h0";
                int64_t iop0 = sysctl_get_i64(iop_key, -1);
                if (iop0 < 0) {
                    iop_key = "debug.ninpia_disp_iop_ok";
                    iop0 = sysctl_get_i64(iop_key, -1);
                }
                int64_t iop_now = iop0;
                if (iop0 >= 0) {
                    for (int w = 0; w < 10; w++) {
                        usleep(50000);
                        iop_now = sysctl_get_i64(iop_key, iop0);
                        if (iop_now > iop0)
                            break;
                    }
                }
                if (iop0 >= 0 && iop_now <= iop0) {
                    int64_t iop_after = iop0;
                    for (int pass = 1; pass <= 2 && iop_after <= iop0; pass++) {
                        if (pass == 2)
                            usleep(250000);
                        log_msg("poweredOn(shallow): OTG0=%s ok but %s stalled at %lld -> pass %d forceWake+resumeDisplay",
                                otg0[0] ? otg0 : "?", iop_key, (long long)iop0, pass);
                        sysctl_set_int("debug.ninpia_fb_wake", 1);
                        if (pass == 2)
                            usleep(100000);
                        sysctl_set_int("debug.ninpia_disp_resume", 1);
                        if (access(USERWAKE_BIN, X_OK) == 0) {
                            char *const uw_argv[] = { USERWAKE_BIN, "15", NULL };
                            (void)run_cmd(uw_argv);
                        }
                        const int wait_iters = (pass == 1) ? 30 : 40;
                        for (int w = 0; w < wait_iters; w++) {
                            usleep(50000);
                            iop_after = sysctl_get_i64(iop_key, iop0);
                            if (iop_after > iop0)
                                break;
                        }
                    }
                    iop_ok_live = (iop_after > iop0) ? 1 : 0;
                    log_msg("poweredOn(shallow): recovery result %s %lld->%lld (%s)",
                            iop_key, (long long)iop0, (long long)iop_after,
                            iop_ok_live ? "RECOVERED" : "STILL_STALLED");
                } else {
                    iop_ok_live = 1;
                    log_msg("poweredOn(shallow): instant wake ok (OTG0=%s %s=%lld->%lld)",
                            otg0[0] ? otg0 : "?", iop_key, (long long)iop0, (long long)iop_now);
                }
                if (iop_ok_live && want_shallow_zc && access(ZEROCOPY_OFF_FILE, F_OK) != 0) {
                    /* Issue #8/#12: DisplayPipe is live on VMID=0; wait 100 ms to settle, then
                     * cleanly re-arm DCN VMID15 zero-copy with fresh CTX15 init. */
                    usleep(100000);
                    sysctl_set_int("debug.ninpia_fb_zc_faults", 0);
                    sysctl_set_int("debug.ninpia_fb_zerocopy", 1);
                    log_msg("poweredOn(shallow): re-armed zerocopy=1 (faults=%d)",
                            sysctl_get_int("debug.ninpia_fb_zc_faults", -1));
                }
            }
            if (gHdmidPaused) {
                unlink(HDMI_OFF_FILE);
                gHdmidPaused = 0;
            }
            restore_wake_guards("poweredOn-other");
            if (gPromoteAid == 0)
                disarm_darkwake_timer();
        }
        break;
    }

    default:
        break;
    }
}

/* Strictly async-signal-safe handler: records signal and pokes self-pipe to exit CFRunLoop cleanly. */
static void on_term(int sig) {
    gStopSig = sig;
    if (gSigPipe[1] >= 0) {
        char b = 1;
        (void)write(gSigPipe[1], &b, 1);
    }
}

static void sig_pipe_cb(CFFileDescriptorRef f, CFOptionFlags flags, void *info) {
    (void)f; (void)flags; (void)info;
    char drain[16];
    if (gSigPipe[0] >= 0) {
        while (read(gSigPipe[0], drain, sizeof(drain)) > 0) {}
    }
    CFRunLoopStop(CFRunLoopGetMain());
}

int main(int argc, char **argv) {
    ninpia_s0ix_fsm_init(&gFsm);
    if (argc >= 2 && strcmp(argv[1], "--check-state") == 0) {
        char mode[32];
        read_sleep_mode(mode, sizeof(mode));
        printf("mode=%s lids=0x%02lx wrangler=%d gpu_sleeping=%d wifi_on=%d wifi_active=%d sleeps=%d deep_idle_wakes=%d\n",
               mode, read_lid_state(), read_wrangler_power_state(), gpu_is_sleeping(),
               wifi_is_on(), wifi_link_active(),
               sysctl_get_int("debug.ninpia_s0ix_sleeps", -1),
               sysctl_get_int("debug.ninpia_deep_idle_wakes", -1));
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "--check-wifi") == 0) {
        printf("wifi_is_on=%d wifi_link_active=%d\n", wifi_is_on(), wifi_link_active());
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "--check-gpu-sleeping") == 0) {
        printf("gpu_is_sleeping=%d\n", gpu_is_sleeping());
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "--nudge-wifi") == 0) {
        int rc = trigger_corewifi_autojoin(nil);
        printf("trigger_corewifi_autojoin rc=%d (power=%d active=%d)\n",
               rc, wifi_is_on(), wifi_link_active());
        return (rc == 0) ? 0 : 1;
    }
    if (argc >= 2 && strcmp(argv[1], "--test-wifi-cycle") == 0) {
        save_current_wifi_profile();
        id saved = copy_saved_wifi_profile();
        printf("saved_profile=%s\n", saved ? "yes" : "no");
        wifi_set_power(0);
        sleep(1);
        wifi_set_power(1);
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        int el = 0;
        int st = wait_for_link_or_gen(1500, 0, 1, &el);
        if (st == 0) {
            int rc = trigger_corewifi_autojoin(saved);
            printf("nudged target=%s at +%dms rc=%d\n", saved ? "prev" : "all", el, rc);
            st = wait_for_link_or_gen(12000, 0, 1, &el);
            if (st == 0 && saved) {
                rc = trigger_corewifi_autojoin(nil);
                printf("fallback target=all rc=%d\n", rc);
                st = wait_for_link_or_gen(16000, 0, 1, &el);
            }
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        long ms = (t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000L;
        printf("result: active=%d elapsed=%ldms\n", wifi_link_active(), ms);
        return wifi_link_active() ? 0 : 1;
    }
    mkdir(RUN_DIR, 0755);
    chmod(RUN_DIR, 0755);
    (void)clean_stale_hdmid_lock();
    struct stat st;
    if (lstat(LOG_FILE, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 512 * 1024) {
        truncate(LOG_FILE, 0);
    }

    CFFileDescriptorRef sigFdRef = NULL;
    CFRunLoopSourceRef sigSrc = NULL;
    if (pipe(gSigPipe) == 0) {
        fcntl(gSigPipe[0], F_SETFL, O_NONBLOCK);
        fcntl(gSigPipe[1], F_SETFL, O_NONBLOCK);
        fcntl(gSigPipe[0], F_SETFD, FD_CLOEXEC);
        fcntl(gSigPipe[1], F_SETFD, FD_CLOEXEC);
        sigFdRef = CFFileDescriptorCreate(kCFAllocatorDefault, gSigPipe[0], false, sig_pipe_cb, NULL);
        if (sigFdRef) {
            CFFileDescriptorEnableCallBacks(sigFdRef, kCFFileDescriptorReadCallBack);
            sigSrc = CFFileDescriptorCreateRunLoopSource(kCFAllocatorDefault, sigFdRef, 0);
            if (sigSrc) CFRunLoopAddSource(CFRunLoopGetCurrent(), sigSrc, kCFRunLoopCommonModes);
        }
    }

    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);

    IONotificationPortRef notifyPort = NULL;
    io_object_t notifier = 0;
    gRootPort = IORegisterForSystemPower(NULL, &notifyPort, power_cb, &notifier);
    if (!gRootPort) {
        log_msg("ERROR: IORegisterForSystemPower failed");
        return 1;
    }

    CFRunLoopAddSource(CFRunLoopGetCurrent(),
                       IONotificationPortGetRunLoopSource(notifyPort),
                       kCFRunLoopCommonModes);

    /* Zero-wakeup awake policy: DarkWake poll timer is armed ONLY during S0i3 sleep / wake promotion. */
    sync_live_duty(1);
    char mode[32];
    read_sleep_mode(mode, sizeof(mode));
    log_msg("ninpias0ixd started (pid=%d, mode=%s, lvl=%u/1024, duty=%s)", (int)getpid(), mode, gSavedLevel, gSavedDuty);

    if (access(HDMI_OFF_FILE, F_OK) == 0) {
        int fd = open(HDMI_OFF_FILE, O_RDONLY);
        if (fd >= 0) {
            char buf[16] = {0};
            ssize_t nr = read(fd, buf, sizeof(buf) - 1);
            close(fd);
            if (nr >= 8 && strncmp(buf, "ninpias0ixd", 8) == 0) {
                if (unlink(HDMI_OFF_FILE) == 0) {
                    log_msg("startup: cleared stale ninpias0ixd pause file");
                    if (!wifi_is_on()) {
                        pthread_t tid;
                        if (pthread_create(&tid, NULL, startup_wifi_restore_thread, NULL) == 0) {
                            pthread_detach(tid);
                        }
                    }
                }
            }
        }
    }

    CFRunLoopRun();

    if (gStopSig) {
        log_msg("ninpias0ixd exiting on signal %d", (int)gStopSig);
        if (gHdmidPaused) {
            unlink(HDMI_OFF_FILE);
            gHdmidPaused = 0;
        }
        restore_wake_guards("term");
    }

    if (sigSrc) { CFRunLoopSourceInvalidate(sigSrc); CFRelease(sigSrc); }
    if (sigFdRef) { CFFileDescriptorInvalidate(sigFdRef); CFRelease(sigFdRef); }
    if (gSigPipe[0] >= 0) close(gSigPipe[0]);
    if (gSigPipe[1] >= 0) close(gSigPipe[1]);
    disarm_darkwake_timer();
    release_promote_assertion();
    IODeregisterForSystemPower(&notifier);
    IOServiceClose(gRootPort);
    IONotificationPortDestroy(notifyPort);
    return 0;
}
