/*
 * ninpiappcd.cpp — Native zero-fork C++ event-driven unified power, CLPC, Virtual E-Core,
 *                  CPPC, DRR, Zero-Copy, AWDL, AX200 ASPM L1.2, RSMU ALIB, True S0i3,
 *                  VCN watchdog, DDC/CI & root iconservicesd latency daemon.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 *
 * Event sources on main CFRunLoop (steady-state 0 forks/min, 0.0% idle CPU):
 *   - IOPSNotificationCreateRunLoopSource : <50 ms AC <-> Battery hot-plug switching
 *   - kqueue EVFILT_VNODE on ctl/ dir     : <5 ms reaction to NinpiaBar toggles
 *   - Self-pipe SIGTERM/SIGINT source     : <10 ms clean shutdown (zero shutdown stall)
 *   - 3s CFRunLoopTimer heartbeat         : in-process sysctlbyname() telemetry, thermal
 *                                           governor, VCN/GPU auto-boost & flight recorder
 *
 * Emergency kill-switch: touch /Users/Shared/ninpia/use-legacy-ppcd to exec ninpiappcd.sh.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/ps/IOPowerSources.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <grp.h>
#include <libproc.h>
#include <net/if.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <string>
#include <vector>

#include "ninpiappcd_policy.hpp"

extern char **environ;

namespace {

using namespace ninpia::ppcd;

constexpr const char *kBaseDir         = "/Users/Shared/ninpia";
constexpr const char *kCtlDir          = "/Users/Shared/ninpia/ctl";
constexpr const char *kRunDir          = "/Users/Shared/ninpia/.run";
constexpr const char *kStateFile       = "/Users/Shared/ninpia/daemon-state";
constexpr const char *kHangLog         = "/Users/Shared/ninpia/hang-flight-recorder.log";
constexpr const char *kLegacyFlag      = "/Users/Shared/ninpia/use-legacy-ppcd";
constexpr const char *kLegacyScript    = "/Users/Shared/ninpia/bin/ninpiappcd.sh";
constexpr const char *kBootPending     = "/var/db/ninpiaboot.pending";
constexpr const char *kEdpOnActive     = "/Users/Shared/ninpia/.run/edpon.active";
constexpr const char *kS0i3TestActive  = "/Users/Shared/ninpia/.run/s0i3-test-active";
constexpr const char *kAllowRtcWake    = "/Users/Shared/ninpia/allow-rtc-wake";
constexpr const char *kZeroCopyOff     = "/Users/Shared/ninpia/zerocopy-off";
constexpr const char *kBringupBin      = "/Users/Shared/ninpia/bin/ninpiabringup";
constexpr const char *kFwDir           = "/Users/Shared/ninpia/fw";
constexpr const char *kDdcBin          = "/Users/Shared/ninpia/bin/ninpiaddc";
constexpr const char *kEdpLinkHost     = "/Users/Shared/ninpia/display/edp_link_host.txt";
constexpr const char *kVcnOffMarker    = "/Library/GPUBundles/ninpiava-off";
constexpr const char *kVcnNoEncMarker  = "/Library/GPUBundles/ninpiava-no-enc";

int gSigPipe[2] = {-1, -1};
int gKqFd = -1;
int gCtlDirFd = -1;
CFFileDescriptorRef gKqCfd = nullptr;
CFFileDescriptorRef gSigCfd = nullptr;
bool gInTick = false;

struct DaemonState {
    bool ctl_tightened = false;
    bool gpu_ready = false;
    bool s0ix_ready = false;
    bool has_s0i3_kmd = false;
    bool has_rsmu = false;
    bool pmset_init_done = false;
    bool is_ac = false;

    std::string last_awdl;
    int last_vbl = -1;
    int last_vbl_relax = -1;
    int last_csc = -1;
    int last_vcn_boost = -1;
    std::string last_drr_cfg;
    std::string last_zc;
    bool zc_auto_done = false;
    std::string last_surf_sync;
    std::string last_vcn_mode;
    std::string last_irq_fence;
    std::string last_clpc_cfg;
    std::string last_cppc_cfg;
    std::string last_boost;
    std::string last_sleep_mode;
    std::string last_ax200_aspm;
    std::string last_lpm;
    std::string last_repair;
    std::string last_state_line;

    int prev_sleeps = -1;
    int64_t prev_hang_kills = -1;
    int64_t prev_vcn_subs = -1;
    int last_therm_c = -1;
    int vcn_stuck_streak = 0;
    int64_t last_vcn_recover = 0;
    int64_t boot_sec = 0;
    int64_t last_wake_sec = 0;
    int64_t last_disablesleep_sync = 0;
    uint64_t tick = 0;
    time_t edp_link_mtime = 0;
    bool panel_vrr_ok = true;
    int panel_vrr_min_hz = 48;
    IOPMAssertionID display_sleep_aid = kIOPMNullAssertionID;

    AutoBoostState auto_boost{};
    RsmuState rsmu{};
    GpuGuardState gpu{};
} gSt;

void logLine(const char *fmt, ...) {
    time_t now = time(nullptr);
    struct tm tmv{};
    localtime_r(&now, &tmv);
    char tbuf[32];
    strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", &tmv);
    fprintf(stdout, "[%s] ", tbuf);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
    fputc('\n', stdout);
    fflush(stdout);
}

bool fileExists(const char *path) {
    struct stat st{};
    return stat(path, &st) == 0;
}

bool fileIsRegularNoSymlink(const char *path) {
    struct stat st{};
    return lstat(path, &st) == 0 && S_ISREG(st.st_mode);
}

void touchFile(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_NOFOLLOW, 0644);
    if (fd >= 0) close(fd);
}

void refreshPanelVrrCaps() {
    struct stat st{};
    if (stat(kEdpLinkHost, &st) != 0 || !S_ISREG(st.st_mode))
        return;
    if (st.st_mtime == gSt.edp_link_mtime && gSt.edp_link_mtime != 0)
        return;
    gSt.edp_link_mtime = st.st_mtime;
    FILE *fp = fopen(kEdpLinkHost, "r");
    if (!fp) return;
    bool vrr_ok = true;
    int vrr_min_hz = 48;
    char line[128];
    while (fgets(line, sizeof(line), fp)) {
        char k[64];
        unsigned v = 0;
        if (sscanf(line, "%63s %x", k, &v) == 2) {
            if (strcmp(k, "vrr_ok") == 0) {
                vrr_ok = (v != 0u);
            } else if (strcmp(k, "vrr_min_hz") == 0 && v >= 48u && v <= 120u) {
                vrr_min_hz = static_cast<int>(v);
            }
        }
    }
    fclose(fp);
    gSt.panel_vrr_ok = vrr_ok;
    gSt.panel_vrr_min_hz = vrr_min_hz;
}

bool writeAtomic(const std::string &dst, const std::string &body) {
    char tmpl[256];
    snprintf(tmpl, sizeof(tmpl), "%s/.ninpiappcd.XXXXXX", kBaseDir);
    int fd = mkstemp(tmpl);
    if (fd < 0) return false;
    std::string payload = body + "\n";
    ssize_t wr = write(fd, payload.data(), payload.size());
    fchmod(fd, 0644);
    close(fd);
    if (wr != static_cast<ssize_t>(payload.size())) {
        unlink(tmpl);
        return false;
    }
    if (rename(tmpl, dst.c_str()) != 0) {
        unlink(tmpl);
        return false;
    }
    return true;
}

std::string readCtl(const char *name, const char *defval) {
    std::string path = std::string(kCtlDir) + "/" + name;
    if (!fileIsRegularNoSymlink(path.c_str())) return defval;
    int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return defval;
    char buf[128];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return defval;
    buf[n] = '\0';
    char *nl = strchr(buf, '\n');
    if (nl) *nl = '\0';
    std::string out = trimAscii(buf);
    return out.empty() ? std::string(defval) : out;
}

bool sysctlExists(const char *name) {
    size_t sz = 0;
    return sysctlbyname(name, nullptr, &sz, nullptr, 0) == 0;
}

bool sysctlGetInt(const char *name, int &out) {
    int64_t tmp = 0;
    size_t sz = sizeof(tmp);
    if (sysctlbyname(name, &tmp, &sz, nullptr, 0) != 0) return false;
    if (sz == sizeof(int32_t)) {
        int32_t v32 = 0;
        memcpy(&v32, &tmp, sizeof(v32));
        out = v32;
        return true;
    }
    if (sz == sizeof(int64_t)) {
        out = static_cast<int>(tmp);
        return true;
    }
    return false;
}

int sysctlGetIntOr(const char *name, int fallback) {
    int v = fallback;
    return sysctlGetInt(name, v) ? v : fallback;
}

bool sysctlGetStr(const char *name, std::string &out) {
    char buf[2048];
    size_t sz = sizeof(buf) - 1;
    if (sysctlbyname(name, buf, &sz, nullptr, 0) != 0) return false;
    if (sz >= sizeof(buf)) sz = sizeof(buf) - 1;
    buf[sz] = '\0';
    while (sz > 0 && (buf[sz - 1] == '\0' || buf[sz - 1] == '\n' || buf[sz - 1] == '\r')) {
        buf[--sz] = '\0';
    }
    out.assign(buf, sz);
    return true;
}

bool sysctlSetInt(const char *name, int val) {
    return sysctlbyname(name, nullptr, nullptr, &val, sizeof(val)) == 0;
}

bool sysctlSetStr(const char *name, const char *val) {
    return sysctlbyname(name, nullptr, nullptr, const_cast<char *>(val), strlen(val) + 1) == 0;
}

int64_t queryBootEpoch() {
    struct timeval tv{};
    size_t sz = sizeof(tv);
    int mib[2] = {CTL_KERN, KERN_BOOTTIME};
    if (sysctl(mib, 2, &tv, &sz, nullptr, 0) == 0 && tv.tv_sec > 0) {
        return static_cast<int64_t>(tv.tv_sec);
    }
    return static_cast<int64_t>(time(nullptr));
}

bool queryAcPower() {
    CFTypeRef info = IOPSCopyPowerSourcesInfo();
    bool ac = false;
    if (info) {
        CFStringRef psType = IOPSGetProvidingPowerSourceType(info);
        if (psType && CFEqual(psType, CFSTR(kIOPMACPowerKey))) {
            ac = true;
        }
        CFRelease(info);
    }
    return ac;
}

/* Zero-fork read of IOPMrootDomain's live SleepDisabled boolean (returns true if unknown). */
bool querySleepDisabledLive() {
    io_service_t rd = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("IOPMrootDomain"));
    if (!rd) return true;
    bool disabled = false;
    CFTypeRef prop = IORegistryEntryCreateCFProperty(rd, CFSTR("SleepDisabled"), kCFAllocatorDefault, 0);
    if (prop) {
        if (CFGetTypeID(prop) == CFBooleanGetTypeID()) {
            disabled = CFBooleanGetValue(static_cast<CFBooleanRef>(prop));
        }
        CFRelease(prop);
    }
    IOObjectRelease(rd);
    return disabled;
}

/* Hold kIOPMAssertionTypePreventSystemSleep ONLY in ctl/sleep-mode=display so 3rd-party
 * apps resetting `pmset -a disablesleep 0` (e.g. ToDesk_XPCHelper) can never silently drop
 * a display-only machine into Idle/Clamshell Sleep, while Display Sleep still turns off the panel. */
void syncDisplaySleepAssertion(bool want_prevent) {
    if (want_prevent) {
        if (gSt.display_sleep_aid == kIOPMNullAssertionID) {
            IOPMAssertionID aid = kIOPMNullAssertionID;
            if (IOPMAssertionCreateWithName(
                    kIOPMAssertionTypePreventSystemSleep,
                    kIOPMAssertionLevelOn,
                    CFSTR("com.ninpia.ppcd.display-only-sleep"),
                    &aid) == kIOReturnSuccess) {
                gSt.display_sleep_aid = aid;
            }
        }
    } else if (gSt.display_sleep_aid != kIOPMNullAssertionID) {
        IOPMAssertionRelease(gSt.display_sleep_aid);
        gSt.display_sleep_aid = kIOPMNullAssertionID;
    }
}

int runCmdQuiet(char *const argv[]) {
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    pid_t pid = 0;
    int rc = posix_spawn(&pid, argv[0], &fa, nullptr, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) return -1;
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

int runCmdCapture(char *const argv[], std::string &out) {
    out.clear();
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addclose(&fa, pfd[0]);
    posix_spawn_file_actions_adddup2(&fa, pfd[1], STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addclose(&fa, pfd[1]);
    pid_t pid = 0;
    int rc = posix_spawn(&pid, argv[0], &fa, nullptr, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(pfd[1]);
    if (rc != 0) {
        close(pfd[0]);
        return -1;
    }
    char buf[512];
    ssize_t n;
    while ((n = read(pfd[0], buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<size_t>(n));
    }
    close(pfd[0]);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* Zero-fork interface UP/DOWN check & setter via ioctl(SIOCGIFFLAGS/SIOCSIFFLAGS). */
int ifaceGetFlags(const char *ifname) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    struct ifreq ifr{};
    strlcpy(ifr.ifr_name, ifname, sizeof(ifr.ifr_name));
    int fl = (ioctl(fd, SIOCGIFFLAGS, &ifr) == 0) ? (ifr.ifr_flags & 0xffff) : -1;
    close(fd);
    return fl;
}

bool ifaceSetUp(const char *ifname, bool up) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return false;
    struct ifreq ifr{};
    strlcpy(ifr.ifr_name, ifname, sizeof(ifr.ifr_name));
    bool ok = false;
    if (ioctl(fd, SIOCGIFFLAGS, &ifr) == 0) {
        int want = up ? (ifr.ifr_flags | IFF_UP) : (ifr.ifr_flags & ~IFF_UP);
        if (want == ifr.ifr_flags) {
            ok = true;
        } else {
            ifr.ifr_flags = static_cast<short>(want);
            ok = (ioctl(fd, SIOCSIFFLAGS, &ifr) == 0);
        }
    }
    close(fd);
    return ok;
}

void tightenCtlDir() {
    struct stat st{};
    struct group *staff = getgrnam("staff");
    gid_t staff_gid = staff ? staff->gr_gid : 20;
    if (stat("/dev/console", &st) == 0 && st.st_uid != 0) {
        struct passwd *pw = getpwuid(st.st_uid);
        if (pw && pw->pw_name && strcmp(pw->pw_name, "root") != 0 && strcmp(pw->pw_name, "loginwindow") != 0) {
            chown(kCtlDir, st.st_uid, staff_gid);
            chmod(kCtlDir, 0750);
            gSt.ctl_tightened = true;
            return;
        }
    }
    chown(kCtlDir, 0, staff_gid);
    chmod(kCtlDir, 0770);
}

/* Zero-fork root promotion of iconservices / QuickLook / ThumbnailsAgent out of PRIO_DARWIN_BG,
 * slight nice boost (-4) so icon rendering preempts background builds/indexing, and publication
 * of live PIDs into NinpiaS0ix's lock-free FG fast-path (debug.ninpia_s0ix_ui_fast_pids). */
void promoteIconServices() {
    static std::string lastFastCsv;
    if (readCtl("icon-promote", "1") == "0") {
        if (!lastFastCsv.empty()) {
            const char empty[1] = {'\0'};
            (void)sysctlbyname("debug.ninpia_s0ix_ui_fast_pids", nullptr, nullptr, const_cast<char *>(empty), 1);
            lastFastCsv.clear();
        }
        return;
    }
    int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL};
    size_t sz = 0;
    if (sysctl(mib, 3, nullptr, &sz, nullptr, 0) != 0 || sz == 0) return;
    std::vector<char> buf(sz + sz / 4);
    size_t got = buf.size();
    if (sysctl(mib, 3, buf.data(), &got, nullptr, 0) != 0) return;
    size_t count = got / sizeof(struct kinfo_proc);
    const auto *procs = reinterpret_cast<const struct kinfo_proc *>(buf.data());
    std::vector<pid_t> prioFast;
    std::vector<pid_t> thumbFast;
    std::vector<pid_t> secFast;
    for (size_t i = 0; i < count; i++) {
        pid_t pid = procs[i].kp_proc.p_pid;
        if (pid <= 1) continue;
        char full[PROC_PIDPATHINFO_MAXSIZE];
        full[0] = '\0';
        const char *nm = procs[i].kp_proc.p_comm;
        if (proc_pidpath(pid, full, sizeof(full)) > 0 && full[0] != '\0') {
            const char *slash = strrchr(full, '/');
            nm = (slash && slash[1] != '\0') ? (slash + 1) : full;
        } else if (proc_name(pid, full, sizeof(full)) > 0 && full[0] != '\0') {
            nm = full;
        }
        std::string low(nm);
        for (char &ch : low) {
            if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
        }
        const bool isCoreIcon = (low == "iconservicesagent" || low == "iconservicesd");
        const bool isThumb = (low.find("thumbnailsagent") != std::string::npos ||
                              low == "imagethumbnailextension" ||
                              low == "packagethumbnailextension" ||
                              low == "textthumbnailextension");
        const bool isQlOrLsd = (low == "quicklookuiservice" || low == "quicklookd" ||
                                low == "quicklooksatellite" || low == "lsd");
        if (!isCoreIcon && !isThumb && !isQlOrLsd) continue;

        errno = 0;
        int pr = getpriority(PRIO_DARWIN_PROCESS, static_cast<id_t>(pid));
        if (errno == 0 && pr == PRIO_DARWIN_BG) {
            if (setpriority(PRIO_DARWIN_PROCESS, static_cast<id_t>(pid), 0) == 0) {
                logLine("iconPromote: promoted %s(pid=%d) from PRIO_DARWIN_BG -> 0", nm, (int)pid);
            }
        }
        if (isCoreIcon) {
            errno = 0;
            int ni = getpriority(PRIO_PROCESS, static_cast<id_t>(pid));
            if (errno == 0 && ni >= 0) {
                (void)setpriority(PRIO_PROCESS, static_cast<id_t>(pid), -4);
            }
            prioFast.push_back(pid);
        } else if (isThumb) {
            thumbFast.push_back(pid);
        } else {
            secFast.push_back(pid);
        }
    }

    std::string csv;
    size_t added = 0;
    auto pushPid = [&](pid_t p) {
        if (added >= 8) return;
        if (!csv.empty()) csv.push_back(',');
        csv += std::to_string(static_cast<int>(p));
        added++;
    };
    for (pid_t p : prioFast) pushPid(p);
    for (pid_t p : thumbFast) pushPid(p);
    for (pid_t p : secFast) pushPid(p);

    if (csv != lastFastCsv) {
        if (sysctlbyname("debug.ninpia_s0ix_ui_fast_pids", nullptr, nullptr,
                         const_cast<char *>(csv.c_str()), csv.size() + 1) == 0) {
            lastFastCsv = csv;
            logLine("iconPromote: synced ui_fast_pids=[%s]", csv.c_str());
        }
    }
}

void killProcessesByName(const char *const names[], size_t nnames, int sig) {
    int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL};
    size_t sz = 0;
    if (sysctl(mib, 3, nullptr, &sz, nullptr, 0) != 0 || sz == 0) return;
    std::vector<char> buf(sz + sz / 4);
    size_t got = buf.size();
    if (sysctl(mib, 3, buf.data(), &got, nullptr, 0) != 0) return;
    size_t count = got / sizeof(struct kinfo_proc);
    const auto *procs = reinterpret_cast<const struct kinfo_proc *>(buf.data());
    for (size_t i = 0; i < count; i++) {
        pid_t pid = procs[i].kp_proc.p_pid;
        if (pid <= 1) continue;
        char full[256];
        full[0] = '\0';
        proc_name(pid, full, sizeof(full));
        const char *nm = full[0] ? full : procs[i].kp_proc.p_comm;
        for (size_t j = 0; j < nnames; j++) {
            if (strcmp(nm, names[j]) == 0) {
                kill(pid, sig);
                break;
            }
        }
    }
}

bool checkEdpOnBusy() {
    if (!fileExists(kEdpOnActive)) return false;
    FILE *fp = fopen(kEdpOnActive, "r");
    if (!fp) return false;
    long pid = 0;
    bool ok = (fscanf(fp, "%ld", &pid) == 1 && pid > 1);
    fclose(fp);
    if (ok && (kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM)) {
        return true;
    }
    unlink(kEdpOnActive);
    return false;
}

void recoverVcnHw() {
    if (access(kBringupBin, X_OK) != 0) return;
    int gfxoff_cur = 1;
    std::string go = readCtl("gfxoff", "1");
    if (go == "0") gfxoff_cur = 0;
    sysctlSetInt("debug.ninpia_pm_gfxoff", 0);
    sysctlSetInt("debug.ninpia_mmvm", 0);
    sysctlSetInt("debug.ninpia_vcn", 0);
    char *argv[] = {const_cast<char *>(kBringupBin), const_cast<char *>("vcn"), const_cast<char *>(kFwDir), nullptr};
    runCmdQuiet(argv);
    sysctlSetInt("debug.ninpia_vcn", 1);
    sysctlSetInt("debug.ninpia_mmvm", 1);
    sysctlSetInt("debug.ninpia_pm_gfxoff", gfxoff_cur);
}

bool vcnNeedsHwRecover() {
    int vup = sysctlGetIntOr("debug.ninpia_vcn", 0);
    std::string vst;
    sysctlGetStr("debug.ninpia_vcn_stat", vst);
    return vcnStatIndicatesStuck(vup, vst);
}

void recordHangSnapshot(int64_t kills, const std::string &hst) {
    struct stat st{};
    if (stat(kHangLog, &st) == 0 && st.st_size > 262144) {
        std::string old = std::string(kHangLog) + ".old";
        rename(kHangLog, old.c_str());
    }
    std::string irq_st = "n/a", vcn_st = "n/a", gc_st = "n/a";
    sysctlGetStr("debug.ninpia_irq_stat", irq_st);
    sysctlGetStr("debug.ninpia_vcn_stat", vcn_st);
    sysctlGetStr("debug.ninpia_gcfault_stat", gc_st);
    time_t now = time(nullptr);
    struct tm tmv{};
    localtime_r(&now, &tmv);
    char tbuf[32];
    strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", &tmv);
    int fd = open(kHangLog, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0644);
    if (fd >= 0) {
        FILE *fp = fdopen(fd, "a");
        if (fp) {
            fprintf(fp, "[%s] GPU HANG kills=%lld\n  hang    : %s\n  irq     : %s\n  vcn     : %s\n  gcfault : %s\n",
                    tbuf, (long long)kills, hst.c_str(), irq_st.c_str(), vcn_st.c_str(), gc_st.c_str());
            fflush(fp);
            fclose(fp);
        } else {
            close(fd);
        }
    }
}

void removeDirRecursive(const char *path) {
    char *argv[] = {const_cast<char *>("/bin/rm"), const_cast<char *>("-rf"), const_cast<char *>(path), nullptr};
    runCmdQuiet(argv);
}

void applyRepair(const std::string &req, bool edpon_busy, int &zc_flt) {
    time_t now = time(nullptr);
    struct tm tmv{};
    localtime_r(&now, &tmv);
    char ts[16];
    strftime(ts, sizeof(ts), "%H:%M:%S", &tmv);
    std::string status = "完成";

    if (req.rfind("repair-vcn", 0) == 0) {
        if (fileExists(kBootPending) || !gSt.gpu_ready || edpon_busy) {
            status = std::string("GPU/显示初始化中，跳过 VCN 修复 (") + ts + ")";
        } else {
            unlink(kVcnOffMarker);
            unlink(kVcnNoEncMarker);
            sysctlSetInt("debug.ninpia_hevc_boardid", 1);
            sysctlSetInt("debug.ninpia_av1_cap", 1);
            if (vcnNeedsHwRecover()) recoverVcnHw();
            const char *vt[] = {"VTDecoderXPCService", "VTEncoderXPCService"};
            killProcessesByName(vt, 2, SIGTERM);
            status = std::string("视频硬解已刷新 (") + ts + ")";
        }
    } else if (req.rfind("repair-icons", 0) == 0) {
        removeDirRecursive("/Library/Caches/com.apple.iconservices.store");
        glob_t gl{};
        if (glob("/private/var/folders/*/*/C/com.apple.iconservices", 0, nullptr, &gl) == 0) {
            for (size_t i = 0; i < gl.gl_pathc; i++) removeDirRecursive(gl.gl_pathv[i]);
            globfree(&gl);
        }
        const char *ic[] = {"iconservicesagent", "iconservicesd"};
        killProcessesByName(ic, 2, SIGKILL);
        const char *dk[] = {"Dock"};
        killProcessesByName(dk, 1, SIGTERM);
        status = std::string("图标缓存已刷新 (") + ts + ")";
    } else if (req.rfind("repair-wifi", 0) == 0) {
        char *ns[] = {const_cast<char *>("/usr/sbin/networksetup"), const_cast<char *>("-setairportpower"),
                      const_cast<char *>("en0"), const_cast<char *>("on"), nullptr};
        runCmdQuiet(ns);
        ifaceSetUp("en0", true);
        ifaceSetUp("awdl0", true);
        status = std::string("Wi-Fi/AirDrop 已恢复 (") + ts + ")";
    } else if (req.rfind("repair-all", 0) == 0) {
        if (fileExists(kBootPending) || !gSt.gpu_ready || edpon_busy) {
            status = std::string("启动或唤醒未完成，跳过修复 (") + ts + ")";
        } else {
            unlink(kVcnOffMarker);
            unlink(kVcnNoEncMarker);
            unlink(kZeroCopyOff);
            refreshPanelVrrCaps();
            RepairAllPlan rp = evalRepairAllPlan(readCtl("drr", "auto"), gSt.panel_vrr_ok, gSt.panel_vrr_min_hz,
                                                 readCtl("sleep-mode", "s0i3"), gSt.has_s0i3_kmd);
            sysctlSetInt("debug.ninpia_fb_zc_faults", 0);
            sysctlSetInt("debug.ninpia_fb_zerocopy", 1);
            sysctlSetInt("debug.ninpia_fb_drr", rp.fb_drr);
            sysctlSetInt("debug.ninpia_fb_drr_idle_hz", rp.drr_idle_hz);
            sysctlSetInt("debug.ninpia_fb_gamma", 1);
            sysctlSetInt("debug.ninpia_hevc_boardid", 1);
            sysctlSetInt("debug.ninpia_av1_cap", 1);
            sysctlSetInt("debug.ninpia_pm_dcn_s0i3", rp.dcn_s0i3);
            zc_flt = 0;
            gSt.last_zc = "1";
            gSt.zc_auto_done = true;
            /* Issue #11: invalidate cached DRR & sleep-mode policy keys so the main loop
             * re-applies full ctl-driven DRR / sleep parameters cleanly on the next tick. */
            gSt.last_drr_cfg.clear();
            gSt.last_sleep_mode.clear();
            if (vcnNeedsHwRecover()) recoverVcnHw();
            /* Keep warm /Library/Caches/com.apple.iconservices.store intact during general health
             * repair (use explicit repair-icons to wipe & rebuild); just re-promote icon daemons. */
            promoteIconServices();
            status = std::string("一键自检修复完成 (") + ts + ")";
        }
    }
    writeAtomic(std::string(kCtlDir) + "/repair-status", status);
}

void applyExtBrightness(const std::string &req) {
    const std::string dst = std::string(kCtlDir) + "/ext-brightness-state";
    if (access(kDdcBin, X_OK) != 0) {
        writeAtomic(dst, "na");
        return;
    }
    if (req == "read") {
        std::string out;
        char *argv[] = {const_cast<char *>(kDdcBin), const_cast<char *>("vcp"), const_cast<char *>("0x10"), nullptr};
        runCmdCapture(argv, out);
        size_t p = out.rfind("vcp 0x10 =");
        if (p != std::string::npos) {
            int cur = 0, mx = 0;
            if (sscanf(out.c_str() + p, "vcp 0x10 = %d max %d", &cur, &mx) == 2 && mx > 0) {
                char buf[64];
                snprintf(buf, sizeof(buf), "%d%% (%d/%d)", (cur * 100) / mx, cur, mx);
                writeAtomic(dst, buf);
                return;
            }
        }
        writeAtomic(dst, "na");
    } else {
        int pct = 0;
        if (parseUnsignedInt(req, pct)) {
            if (pct > 100) pct = 100;
            char pbuf[16];
            snprintf(pbuf, sizeof(pbuf), "%d", pct);
            char *argv[] = {const_cast<char *>(kDdcBin), const_cast<char *>("vcp"), const_cast<char *>("0x10"), pbuf, nullptr};
            if (runCmdQuiet(argv) == 0) {
                writeAtomic(dst, std::string(pbuf) + "%");
            } else {
                writeAtomic(dst, "err");
            }
        }
    }
}

void runPolicyTick(bool from_event) {
    if (gInTick) return;
    gInTick = true;

    if (!gSt.ctl_tightened && (gSt.tick % 10 == 0)) {
        tightenCtlDir();
    }

    bool woke = false;
    int busy_avg = 0;
    int soc_t = 0;
    int zc_flt = 0;
    std::string hang_stat_line;
    std::string vcn_stat_line;
    bool vcn_active = false;

    if (!gSt.s0ix_ready) {
        if (sysctlGetIntOr("debug.ninpia_s0ix_ready", 0) == 1) {
            gSt.s0ix_ready = true;
            gSt.has_rsmu = sysctlExists("debug.ninpia_s0ix_rsmu_stat");
        }
    }

    if (gSt.s0ix_ready) {
        int cur_sleeps = -1;
        if (sysctlGetInt("debug.ninpia_s0ix_sleeps", cur_sleeps)) {
            if (gSt.prev_sleeps >= 0 && cur_sleeps != gSt.prev_sleeps) {
                woke = true;
            }
            gSt.prev_sleeps = cur_sleeps;
        }
    }

    if (gSt.gpu_ready) {
        soc_t = sysctlGetIntOr("debug.ninpia_pm_soc_temp", 0);
        busy_avg = sysctlGetIntOr("debug.ninpia_pm_busy_avg", 0);
        zc_flt = sysctlGetIntOr("debug.ninpia_fb_zc_faults", 0);
        sysctlGetStr("debug.ninpia_hang_stat", hang_stat_line);
        sysctlGetStr("debug.ninpia_vcn_stat", vcn_stat_line);
        int64_t cur_vs = parseKeyedInt(vcn_stat_line, "submits=");
        if (cur_vs >= 0) {
            if (gSt.prev_vcn_subs >= 0 && cur_vs > gSt.prev_vcn_subs) {
                vcn_active = true;
            }
            gSt.prev_vcn_subs = cur_vs;
        }
    }

    // Event-driven AC/Battery source (zero fork via IOKit PowerSources)
    gSt.is_ac = queryAcPower();

    // 60-second Battery cold-boot burst window + 30-second post-S0i3 wake burst window
    int64_t now_s = static_cast<int64_t>(time(nullptr));
    if (woke) {
        gSt.last_wake_sec = now_s;
    }
    bool boot_burst = evalBootBurst(now_s, gSt.boot_sec);
    bool wake_burst = evalWakeBurst(now_s, gSt.last_wake_sec);
    bool eff_is_batt = (!gSt.is_ac && !boot_burst);

    // Probe GPU readiness once via lightweight sysctl
    if (!gSt.gpu_ready) {
        if (!fileExists(kBootPending)) {
            int iop_now = sysctlGetIntOr("debug.ninpia_disp_iop_ok", 0);
            int pm_st = sysctlGetIntOr("debug.ninpia_pm_state", 0);
            if (iop_now > 0 && pm_st >= 1) {
                gSt.gpu_ready = true;
                gSt.has_s0i3_kmd = sysctlExists("debug.ninpia_wake_flags");
            }
        }
    } else if (!gSt.has_s0i3_kmd && (gSt.tick % 30 == 0)) {
        gSt.has_s0i3_kmd = sysctlExists("debug.ninpia_wake_flags");
    }

    // NEVER touch GPU GFXOFF/DPM, VCN watchdog, DRR, or Zero-Copy while edpon.active is held!
    bool edpon_busy = checkEdpOnBusy();
    if (woke && edpon_busy) {
        gSt.gpu.wake_pending = true;
    }

    // 0. One-shot repair & external HDMI DDC/CI brightness requests from NinpiaBar
    {
        std::string rep_path = std::string(kCtlDir) + "/repair";
        if (fileIsRegularNoSymlink(rep_path.c_str())) {
            std::string rep_val = readCtl("repair", "");
            if (!rep_val.empty() && rep_val != gSt.last_repair) {
                gSt.last_repair = rep_val;
                applyRepair(rep_val, edpon_busy, zc_flt);
                unlink(rep_path.c_str());
            }
        }
        std::string eb_path = std::string(kCtlDir) + "/ext-brightness";
        if (fileIsRegularNoSymlink(eb_path.c_str())) {
            std::string eb_val = readCtl("ext-brightness", "");
            if (!eb_val.empty()) {
                applyExtBrightness(eb_val);
                unlink(eb_path.c_str());
            }
        }
    }

    // 0b. Root promotion of iconservicesd & iconservicesagent on startup and every 60s
    if (!from_event && (gSt.tick == 0 || (gSt.tick % 20 == 0) || woke)) {
        promoteIconServices();
    }

    // 1. Virtual E-Core Cluster & Race-to-Idle CLPC + 0-WRMSR Idle Invariant
    std::string clpc_mode = readCtl("clpc", "auto");
    std::string choose_mode = readCtl("choose-cpu", "auto");
    std::string ecore_sel = readCtl("ecore", "auto");
    std::string auto_boost_req = readCtl("auto-boost", "1");
    EcoreConfig ecore = parseEcoreConfig(ecore_sel, readCtl("ecore-cnt", "2"), readCtl("ecore-cap", "108"));

    int soc_tc = soc_t / 100;
    bool auto_boost_active = evalAutoBoost(
        gSt.auto_boost, eff_is_batt, gSt.gpu_ready, edpon_busy,
        auto_boost_req, clpc_mode, soc_tc, vcn_active, busy_avg);
    bool eff_boost = auto_boost_active || (eff_is_batt && wake_burst);

    std::string idle_cstate_req = readCtl("idle-cstate", "auto");
    std::string cppc_mode = readCtl("cppc-mode", "auto");
    std::string cppc_boost = readCtl("cppc-boost", "1");
    ClpcPlan clpc = evalClpcPlan(
        eff_is_batt, clpc_mode, choose_mode, idle_cstate_req, cppc_mode, ecore, eff_boost);

    std::string cur_clpc_cfg = std::string(eff_is_batt ? "batt:" : "ac:") + clpc_mode + ":" +
        std::to_string(clpc.choose_cpu) + ":" + std::to_string(clpc.ecore_cnt) + ":" +
        std::to_string(clpc.ecore_max_perf) + ":" + std::to_string(clpc.idle_cstate) + ":" +
        (eff_boost ? "1:" : "0:") + (clpc.manual_epp >= 0 ? "M" : "");

    if (gSt.s0ix_ready && (cur_clpc_cfg != gSt.last_clpc_cfg || woke)) {
        bool ok = true;
        ok &= sysctlSetInt("debug.ninpia_s0ix_clpc", clpc.clpc_val);
        ok &= sysctlSetInt("debug.ninpia_s0ix_clpc_use_task_qos", clpc.use_task_qos);
        ok &= sysctlSetInt("debug.ninpia_s0ix_clpc_rt_cstate", clpc.rt_cstate);
        ok &= sysctlSetInt("debug.ninpia_s0ix_clpc_ac", clpc.ac);
        ok &= sysctlSetInt("debug.ninpia_s0ix_clpc_idle_epp_ac", clpc.idle_epp_ac);
        ok &= sysctlSetInt("debug.ninpia_s0ix_clpc_idle_epp_dc", clpc.idle_epp_dc);
        if (eff_is_batt) {
            ok &= sysctlSetInt("debug.ninpia_s0ix_clpc_epp_rt_dc", clpc.epp_rt);
            ok &= sysctlSetInt("debug.ninpia_s0ix_clpc_epp_fg_dc", clpc.epp_fg);
            ok &= sysctlSetInt("debug.ninpia_s0ix_clpc_epp_norm_dc", clpc.epp_norm);
            ok &= sysctlSetInt("debug.ninpia_s0ix_clpc_epp_util_dc", clpc.epp_util);
            ok &= sysctlSetInt("debug.ninpia_s0ix_clpc_epp_bg_dc", clpc.epp_bg);
            ok &= sysctlSetInt("debug.ninpia_s0ix_clpc_dc_max_fg", clpc.dc_max_fg);
            ok &= sysctlSetInt("debug.ninpia_s0ix_clpc_dc_max_norm", clpc.dc_max_norm);
            ok &= sysctlSetInt("debug.ninpia_s0ix_clpc_bg_cap", clpc.bg_cap);
        } else {
            ok &= sysctlSetInt("debug.ninpia_s0ix_clpc_epp_rt_ac", clpc.epp_rt);
            ok &= sysctlSetInt("debug.ninpia_s0ix_clpc_epp_fg_ac", clpc.epp_fg);
            ok &= sysctlSetInt("debug.ninpia_s0ix_clpc_epp_norm_ac", clpc.epp_norm);
            ok &= sysctlSetInt("debug.ninpia_s0ix_clpc_epp_util_ac", clpc.epp_util);
            ok &= sysctlSetInt("debug.ninpia_s0ix_clpc_epp_bg_ac", clpc.epp_bg);
        }
        ok &= sysctlSetInt("debug.ninpia_s0ix_clpc_down_hold_us", clpc.down_hold_us);
        ok &= sysctlSetInt("debug.ninpia_s0ix_choose_cpu", clpc.choose_cpu);
        ok &= sysctlSetInt("debug.ninpia_s0ix_choose_pack", clpc.choose_pack);
        ok &= sysctlSetInt("debug.ninpia_s0ix_choose_bg_smt", clpc.choose_bg_smt);
        ok &= sysctlSetInt("debug.ninpia_s0ix_ecore_cnt", clpc.ecore_cnt);
        ok &= sysctlSetInt("debug.ninpia_s0ix_ecore_max_perf", clpc.ecore_max_perf);
        ok &= sysctlSetInt("debug.ninpia_s0ix_idle_cstate", clpc.idle_cstate);
        ok &= sysctlSetInt("debug.ninpia_s0ix_trace_awake", clpc.trace_awake);
        /* Optional v22.10+ background-only up-bounce hysteresis (ignore ENOENT on older kext) */
        (void)sysctlSetInt("debug.ninpia_s0ix_clpc_bg_up_hold_us", clpc.up_bg_hold_us);
        if (ok) gSt.last_clpc_cfg = cur_clpc_cfg;
    }

    // 1b. Manual CPPC override & Core Performance Boost from NinpiaBar
    if (gSt.s0ix_ready && (cppc_mode != gSt.last_cppc_cfg || woke)) {
        if (clpc.manual_epp >= 0) {
            if (sysctlSetInt("debug.ninpia_cppc_enable", 1) &&
                sysctlSetInt("debug.ninpia_cppc_max", 0) &&
                sysctlSetInt("debug.ninpia_cppc_min", 0) &&
                sysctlSetInt("debug.ninpia_cppc_epp", clpc.manual_epp) &&
                sysctlSetInt("debug.ninpia_cppc_apply", 1)) {
                gSt.last_cppc_cfg = cppc_mode;
            }
        } else if (cppc_mode == "auto") {
            if (sysctlSetInt("debug.ninpia_cppc_epp", -1)) {
                gSt.last_cppc_cfg = cppc_mode;
            }
        } else {
            gSt.last_cppc_cfg = cppc_mode;
        }
    }
    if (gSt.s0ix_ready && (cppc_boost != gSt.last_boost || woke)) {
        int bv = (cppc_boost == "0") ? 0 : 1;
        if (sysctlSetInt("debug.ninpia_cppc_boost", bv)) {
            gSt.last_boost = cppc_boost;
        }
    }

    // 2. True Hardware S0i3 Arming & Sleep-Mode Policy
    if (!gSt.pmset_init_done) {
        char *pm[] = {const_cast<char *>("/usr/bin/pmset"), const_cast<char *>("-a"),
                      const_cast<char *>("tcpkeepalive"), const_cast<char *>("0"),
                      const_cast<char *>("proximitywake"), const_cast<char *>("0"),
                      const_cast<char *>("womp"), const_cast<char *>("0"), nullptr};
        runCmdQuiet(pm);
        gSt.pmset_init_done = true;
    }
    SleepPlan sp = evalSleepPlan(readCtl("sleep-mode", "s0i3"), gSt.has_s0i3_kmd);
    syncDisplaySleepAssertion(sp.disable_sleep);
    if (gSt.s0ix_ready && (sp.effective_mode != gSt.last_sleep_mode || woke)) {
        /* Always arm the complete wake-source profile across ALL modes (including display!)
         * so even if a forced sleep ever occurs in display mode, keyboard/touchpad/USB/power-button
         * wake sources remain 100% functional (never leave gpe_only=1 with bare 0x4800 & gpio_wake=0). */
        sysctlSetInt("debug.ninpia_deep_idle_resume", sp.deep_idle_resume);
        sysctlSetInt("debug.ninpia_s0ix_cstate", sp.cstate);
        sysctlSetInt("debug.ninpia_s0ix_oshint", sp.oshint);
        sysctlSetInt("debug.ninpia_s0ix_hpetfix", sp.hpetfix);
        sysctlSetInt("debug.ninpia_s0ix_gpe_only", sp.gpe_only);
        sysctlSetInt("debug.ninpia_s0ix_gpe_mask", sp.gpe_mask);
        sysctlSetInt("debug.ninpia_s0ix_gpe_clear", sp.gpe_clear);
        sysctlSetInt("debug.ninpia_s0ix_ec_drain", sp.ec_drain);
        sysctlSetInt("debug.ninpia_s0ix_gpio_wake", sp.gpio_wake);
        sysctlSetInt("debug.ninpia_s0ix_gpio_pin", sp.gpio_pin);
        sysctlSetInt("debug.ninpia_s0ix_ec_mods", sp.ec_mods);
        sysctlSetInt("debug.ninpia_s0ix_trace_cmos", sp.trace_cmos);
        sysctlSetInt("debug.ninpia_s0ix_trace_awake", sp.trace_awake);
        sysctlSetInt("debug.ninpia_s0ix_d3hot", sp.d3hot);
        sysctlSetInt("debug.ninpia_s0ix_lps0", sp.lps0);
        sysctlSetInt("debug.ninpia_s0ix_pc6_en", sp.pc6_en);
        sysctlSetInt("debug.ninpia_s0ix_aspm_l12", sp.aspm_l12);
        sysctlSetInt("debug.ninpia_s0ix_acpi_ps3", sp.acpi_ps3);
        sysctlSetInt("debug.ninpia_pm_dcn_s0i3", sp.dcn_s0i3);
        sysctlSetInt("debug.ninpia_pm_vcn_s0i3", sp.vcn_s0i3);
        if (sp.effective_mode == "s0i3" && !fileExists(kS0i3TestActive) && !fileExists(kAllowRtcWake)) {
            sysctlSetInt("debug.ninpia_s0ix_no_rtc_wake", 1);
        }
        if (!sp.disable_sleep) {
            char *pm[] = {const_cast<char *>("/usr/bin/pmset"), const_cast<char *>("-a"),
                          const_cast<char *>("disablesleep"), const_cast<char *>("0"),
                          const_cast<char *>("hibernatemode"), const_cast<char *>("0"),
                          const_cast<char *>("standby"), const_cast<char *>("0"),
                          const_cast<char *>("autopoweroff"), const_cast<char *>("0"),
                          const_cast<char *>("tcpkeepalive"), const_cast<char *>("0"),
                          const_cast<char *>("proximitywake"), const_cast<char *>("0"),
                          const_cast<char *>("womp"), const_cast<char *>("0"), nullptr};
            runCmdQuiet(pm);
            gSt.last_disablesleep_sync = 0;
        } else {
            char *pm[] = {const_cast<char *>("/usr/bin/pmset"), const_cast<char *>("-a"),
                          const_cast<char *>("disablesleep"), const_cast<char *>("1"),
                          const_cast<char *>("tcpkeepalive"), const_cast<char *>("0"),
                          const_cast<char *>("proximitywake"), const_cast<char *>("0"),
                          const_cast<char *>("womp"), const_cast<char *>("0"), nullptr};
            runCmdQuiet(pm);
            gSt.last_disablesleep_sync = now_s;
        }
        gSt.last_sleep_mode = sp.effective_mode;
    } else if (sp.disable_sleep && !from_event && gSt.tick > 0 && (gSt.tick % 10 == 0)) {
        if (shouldReassertDisableSleep(true, querySleepDisabledLive(), now_s, gSt.last_disablesleep_sync)) {
            char *pm[] = {const_cast<char *>("/usr/bin/pmset"), const_cast<char *>("-a"),
                          const_cast<char *>("disablesleep"), const_cast<char *>("1"), nullptr};
            runCmdQuiet(pm);
            gSt.last_disablesleep_sync = now_s;
            logLine("sleepMode(display): re-asserted SleepDisabled=1 after external override");
        }
    }

    // 3. Runtime PCIe ASPM L1.2 for AX200 Wi-Fi (2:0.0 ASPM=2)
    if (gSt.s0ix_ready && !fileExists(kBootPending)) {
        std::string aspm_req = readCtl("ax200-aspm", "1");
        if (aspm_req == "1") {
            bool need = (gSt.last_ax200_aspm != "1" || woke);
            if (!need && !from_event && (gSt.tick % 20 == 0)) {
                std::string aspm_now;
                if (sysctlGetStr("debug.ninpia_s0ix_pcie_aspm", aspm_now) &&
                    aspm_now.find("2:0.0(8086:2723) ASPM=0") != std::string::npos) {
                    need = true;
                }
            }
            if (need) {
                sysctlSetInt("debug.ninpia_s0ix_ps3_pulse", 2048);
                sysctlSetInt("debug.ninpia_s0ix_ps3_pulse", 1024);
                gSt.last_ax200_aspm = "1";
            }
        } else if (aspm_req == "0" && gSt.last_ax200_aspm == "1") {
            sysctlSetInt("debug.ninpia_s0ix_ps3_pulse", 2048);
            gSt.last_ax200_aspm = "0";
        }
    }

    // 4. AMD RSMU ALIB Power Profile Sync (15W Battery quiet wall <-> 28W VCN/GPU/wake auto-boost;
    //    preserves pristine BIOS AC SMU when dc_dirty=0)
    if (gSt.has_rsmu && gSt.gpu_ready) {
        RsmuDecision rd = evalRsmuStep(gSt.rsmu, gSt.is_ac, woke, readCtl("rsmu-auto", "auto"), eff_boost);
        if (rd.should_send) {
            if (sysctlSetStr("debug.ninpia_s0ix_rsmu_send", rd.arg.c_str()) ||
                (!rd.fallback_arg.empty() && sysctlSetStr("debug.ninpia_s0ix_rsmu_send", rd.fallback_arg.c_str()))) {
                gSt.rsmu.last_target = rd.target_key;
                gSt.rsmu.pending = false;
            }
        }
    }

    // 4b. Native macOS Battery Low Power Mode linkage (Option A default: auto -> Battery ON, AC OFF)
    std::string want_lpm = evalLpmMode(readCtl("lpm", "auto"));
    if (want_lpm != gSt.last_lpm) {
        if (want_lpm == "on") {
            char *pm[] = {const_cast<char *>("/usr/bin/pmset"), const_cast<char *>("-a"),
                          const_cast<char *>("lowpowermode"), const_cast<char *>("1"), nullptr};
            runCmdQuiet(pm);
        } else if (want_lpm == "auto") {
            char *pm[] = {const_cast<char *>("/usr/bin/pmset"), const_cast<char *>("-b"),
                          const_cast<char *>("lowpowermode"), const_cast<char *>("1"),
                          const_cast<char *>("-c"), const_cast<char *>("lowpowermode"),
                          const_cast<char *>("0"), nullptr};
            runCmdQuiet(pm);
        } else {
            char *pm[] = {const_cast<char *>("/usr/bin/pmset"), const_cast<char *>("-a"),
                          const_cast<char *>("lowpowermode"), const_cast<char *>("0"), nullptr};
            runCmdQuiet(pm);
        }
        gSt.last_lpm = want_lpm;
    }

    // 5. GPU DPM Modes & Battery Power Guard
    std::string gpu_mode = readCtl("gpu-cap", "race");
    int gfxoff_req = (readCtl("gfxoff", "1") == "0") ? 0 : 1;
    if (gSt.gpu_ready && !edpon_busy) {
        GpuDpmPlan gp = evalGpuDpmStep(
            gSt.gpu, gpu_mode, gfxoff_req, eff_is_batt, woke, eff_boost, busy_avg, soc_tc);
        if (gp.apply_full) {
            sysctlSetInt("debug.ninpia_pm_gfx_max", gp.gfx_max);
            if (gp.set_race_fields) {
                sysctlSetInt("debug.ninpia_pm_race_idle_cap", gp.race_idle_cap);
                sysctlSetInt("debug.ninpia_pm_race_burst_subs", gp.burst_subs);
                sysctlSetInt("debug.ninpia_pm_race_burst_busy", gp.burst_busy);
            }
            if (gp.set_pm_up) sysctlSetInt("debug.ninpia_pm_up", gp.pm_up);
            sysctlSetInt("debug.ninpia_pm_mode", gp.pm_mode);
            sysctlSetInt("debug.ninpia_pm_cg", gp.pm_cg);
            sysctlSetInt("debug.ninpia_pm_gfxoff", gp.gfxoff);
            sysctlSetInt("debug.ninpia_pm_gfxoff_fast", gp.gfxoff_fast);
            sysctlSetInt("debug.ninpia_pm_gfxoff_delay_ms", gp.gfxoff_delay_ms);
            sysctlSetInt("debug.ninpia_tlb_defer", gp.tlb_defer);
        } else if (gp.apply_max_only) {
            sysctlSetInt("debug.ninpia_pm_gfx_max", gp.gfx_max);
        }
    }

    // 5a. Interrupt-driven fence toggle
    std::string irq_fence_req = readCtl("irq-fence", "1");
    if (gSt.gpu_ready && (irq_fence_req != gSt.last_irq_fence || woke)) {
        if (irq_fence_req == "0" || irq_fence_req == "1") {
            if (sysctlSetInt("debug.ninpia_irq_fence", irq_fence_req[0] - '0')) {
                gSt.last_irq_fence = irq_fence_req;
            }
        }
    }

    // 5b. Push SoC temperature (C) to NinpiaS0ix thermal governor with 2C hysteresis
    if (gSt.gpu_ready) {
        if (soc_t <= 0) soc_t = sysctlGetIntOr("debug.ninpia_pm_cur_temp", 0);
        soc_tc = soc_t / 100;
        if (shouldPushThermal(soc_tc, gSt.last_therm_c, woke)) {
            if (sysctlSetInt("debug.ninpia_s0ix_clpc_therm_c", soc_tc)) {
                gSt.last_therm_c = soc_tc;
            }
        }
    }

    // 6. DRR Idle Hold (400ms Battery / 600ms AC, hardware DPCD/EDID VRR-gated), Zero-Copy, Staged VBL & 20 Hz Idle VBL Relax
    refreshPanelVrrCaps();
    std::string drr_req = readCtl("drr", "auto");
    DrrPlan drr = evalDrrPlan(gSt.is_ac, drr_req, readCtl("drr-hz", "0"), readCtl("vbl-relax", "auto"),
                              gSt.panel_vrr_ok, gSt.panel_vrr_min_hz);
    std::string cur_drr_cfg = std::to_string(drr.drr_en) + ":" + std::to_string(drr.idle_ms) + ":" +
                              std::to_string(drr.idle_hz) + ":" + std::to_string(drr.fixed_hz);
    if (!edpon_busy && (cur_drr_cfg != gSt.last_drr_cfg || woke)) {
        if (sysctlSetInt("debug.ninpia_fb_drr", drr.drr_en) &&
            sysctlSetInt("debug.ninpia_fb_drr_idle_ms", drr.idle_ms) &&
            sysctlSetInt("debug.ninpia_fb_drr_idle_hz", drr.idle_hz) &&
            sysctlSetInt("debug.ninpia_fb_drr_hz", drr.fixed_hz)) {
            gSt.last_drr_cfg = cur_drr_cfg;
        }
    }
    if (drr.vbl_staged != gSt.last_vbl || woke) {
        if (sysctlSetInt("debug.ninpia_fb_vbl_staged", drr.vbl_staged)) {
            gSt.last_vbl = drr.vbl_staged;
        }
    }
    if (!edpon_busy && (drr.vbl_idle_relax != gSt.last_vbl_relax || woke)) {
        if (sysctlSetInt("debug.ninpia_fb_vbl_idle_relax", drr.vbl_idle_relax)) {
            gSt.last_vbl_relax = drr.vbl_idle_relax;
        }
    }
    int csc_preset = parseCscPreset(readCtl("csc", "0"));
    if (!edpon_busy && (csc_preset != gSt.last_csc || woke)) {
        if (sysctlSetInt("debug.ninpia_fb_csc", csc_preset)) {
            gSt.last_csc = csc_preset;
        }
    }

    std::string zc_req = readCtl("zerocopy", "");
    if (gSt.gpu_ready && !edpon_busy) {
        switch (evalZeroCopyAction(zc_req, gSt.last_zc, gSt.zc_auto_done, zc_flt, fileExists(kZeroCopyOff))) {
            case ZeroCopyAction::kEnableAndClearFault:
                unlink(kZeroCopyOff);
                if (sysctlSetInt("debug.ninpia_fb_zc_faults", 0) && sysctlSetInt("debug.ninpia_fb_zerocopy", 1)) {
                    zc_flt = 0;
                    gSt.last_zc = "1";
                    gSt.zc_auto_done = true;
                }
                break;
            case ZeroCopyAction::kForceOffFault:
                sysctlSetInt("debug.ninpia_fb_zerocopy", 0);
                gSt.last_zc = "0";
                gSt.zc_auto_done = true;
                break;
            case ZeroCopyAction::kDisableUser:
                touchFile(kZeroCopyOff);
                sysctlSetInt("debug.ninpia_fb_zerocopy", 0);
                gSt.last_zc = "0";
                gSt.zc_auto_done = true;
                break;
            case ZeroCopyAction::kAutoEnable:
                if (sysctlSetInt("debug.ninpia_fb_zerocopy", 1)) {
                    gSt.last_zc = "1";
                    gSt.zc_auto_done = true;
                }
                break;
            case ZeroCopyAction::kNone:
                break;
        }
    }

    // 6b. Async zero-copy flip & IOSurface GPU sync control
    std::string surf_sync_req = readCtl("surf-sync", "0");
    if (gSt.gpu_ready && (surf_sync_req != gSt.last_surf_sync || woke)) {
        if (surf_sync_req == "1") {
            if (sysctlSetInt("debug.ninpia_disp_surf_gpu_on", 0) && sysctlSetInt("debug.ninpia_fb_async_flip", 1)) {
                gSt.last_surf_sync = surf_sync_req;
            }
        } else {
            if (sysctlSetInt("debug.ninpia_disp_surf_gpu_on", 1) &&
                sysctlSetInt("debug.ninpia_fb_async_flip", 1) &&
                sysctlSetInt("debug.ninpia_disp_vsync", 1)) {
                gSt.last_surf_sync = surf_sync_req;
            }
        }
    }

    // 7. VCN 4.0.2 mode toggle, active-only VCLK/DCLK boost, stuck/down watchdog & GPU hang recorder
    std::string vcn_req = readCtl("vcn", "full");
    int want_vcn_boost = evalVcnBoostLevel(eff_is_batt, eff_boost, vcn_req);
    if (gSt.gpu_ready && !edpon_busy && (want_vcn_boost != gSt.last_vcn_boost || woke)) {
        if (sysctlSetInt("debug.ninpia_pm_vcn_boost", want_vcn_boost)) {
            gSt.last_vcn_boost = want_vcn_boost;
        }
    }
    if (vcn_req != gSt.last_vcn_mode) {
        if (vcn_req == "off") {
            touchFile(kVcnOffMarker);
            unlink(kVcnNoEncMarker);
            sysctlSetInt("debug.ninpia_av1_cap", 0);
        } else if (vcn_req == "decode") {
            unlink(kVcnOffMarker);
            touchFile(kVcnNoEncMarker);
            sysctlSetInt("debug.ninpia_av1_cap", 1);
        } else {
            unlink(kVcnOffMarker);
            unlink(kVcnNoEncMarker);
            sysctlSetInt("debug.ninpia_av1_cap", 1);
        }
        if (!gSt.last_vcn_mode.empty()) {
            const char *vt[] = {"VTDecoderXPCService", "VTEncoderXPCService"};
            killProcessesByName(vt, 2, SIGTERM);
        }
        gSt.last_vcn_mode = vcn_req;
    }
    if (gSt.gpu_ready && !edpon_busy && !from_event && (gSt.tick % 10 == 0) && vcn_req != "off") {
        if (evalVcnWatchdogTrigger(gSt.vcn_stuck_streak, gSt.last_vcn_recover, now_s, vcnNeedsHwRecover())) {
            logLine("vcnWatchdog: recovering stuck/down VCN 4.0.2");
            recoverVcnHw();
        }
    }

    // 7b. GPU hang flight recorder
    int64_t cur_kills = parseKeyedInt(hang_stat_line, "kills=");
    if (cur_kills >= 0) {
        if (gSt.prev_hang_kills >= 0 && cur_kills > gSt.prev_hang_kills) {
            recordHangSnapshot(cur_kills, hang_stat_line);
        }
        gSt.prev_hang_kills = cur_kills;
    }

    // 8. AWDL AirDrop Duty Policy (zero-fork ioctl SIOCGIFFLAGS/SIOCSIFFLAGS!)
    std::string want_awdl = evalAwdlTarget(gSt.is_ac, readCtl("awdl", "auto"));
    if (want_awdl != gSt.last_awdl || woke) {
        ifaceSetUp("awdl0", want_awdl == "up");
        gSt.last_awdl = want_awdl;
    } else if (want_awdl == "down" && !from_event && gSt.tick > 0 && (gSt.tick % 100 == 0)) {
        int fl = ifaceGetFlags("awdl0");
        if (fl >= 0 && (fl & IFF_UP)) {
            ifaceSetUp("awdl0", false);
        }
    }

    // 9. Publish atomic daemon-state ONLY when state changes (zero steady-state disk writes!)
    char sbuf[512];
    const char *boost_label = auto_boost_active ? gSt.auto_boost.reason.c_str()
                                                : ((eff_is_batt && wake_burst) ? "wake" : gSt.auto_boost.reason.c_str());
    snprintf(sbuf, sizeof(sbuf),
             "src=%s gpu=%s(%dMHz) boost=%s drr=%s(%dms) vbl_staged=%d vbl_relax=%d csc=%d vcn_boost=%d zc=%s awdl=%s aspm=%s lpm=%s rsmu=%s sleep=%s",
             gSt.is_ac ? "ac" : "batt",
             gpu_mode.c_str(), gSt.gpu.cur_max_mhz,
             boost_label,
             drr_req.c_str(), drr.idle_ms,
             drr.vbl_staged,
             drr.vbl_idle_relax,
             gSt.last_csc >= 0 ? gSt.last_csc : 0,
             gSt.last_vcn_boost >= 0 ? gSt.last_vcn_boost : 0,
             gSt.last_zc.empty() ? "0" : gSt.last_zc.c_str(),
             want_awdl.c_str(),
             gSt.last_ax200_aspm.empty() ? "0" : gSt.last_ax200_aspm.c_str(),
             gSt.last_lpm.empty() ? "auto" : gSt.last_lpm.c_str(),
             gSt.rsmu.last_target.empty() ? "auto" : gSt.rsmu.last_target.c_str(),
             sp.effective_mode.c_str());
    std::string state_line(sbuf);
    if (state_line != gSt.last_state_line) {
        if (writeAtomic(kStateFile, state_line)) {
            gSt.last_state_line = state_line;
        }
    }

    if (!from_event) gSt.tick++;
    gInTick = false;
}

void onSignal(int sig) {
    char b = static_cast<char>(sig & 0xff);
    if (gSigPipe[1] >= 0) {
        ssize_t unused = write(gSigPipe[1], &b, 1);
        (void)unused;
    }
}

void onSigPipeReady(CFFileDescriptorRef f, CFOptionFlags, void *) {
    char buf[16];
    while (read(gSigPipe[0], buf, sizeof(buf)) > 0) {}
    CFRunLoopStop(CFRunLoopGetMain());
    (void)f;
}

void onPowerSourceChanged(void *) {
    runPolicyTick(/*from_event=*/true);
}

void onKqueueReady(CFFileDescriptorRef f, CFOptionFlags, void *) {
    struct kevent evs[8];
    struct timespec z{0, 0};
    while (kevent(gKqFd, nullptr, 0, evs, 8, &z) > 0) {}
    CFFileDescriptorEnableCallBacks(f, kCFFileDescriptorReadCallBack);
    runPolicyTick(/*from_event=*/true);
}

void onHeartbeatTimer(CFRunLoopTimerRef, void *) {
    runPolicyTick(/*from_event=*/false);
}

} // namespace

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--check") == 0) {
        bool ac = queryAcPower();
        int64_t bs = queryBootEpoch();
        bool bb = evalBootBurst(static_cast<int64_t>(time(nullptr)), bs);
        printf("ninpiappcd(native-cpp): src=%s boot_burst=%d s0ix_ready=%d gpu_ready=%d\n",
               ac ? "ac" : "batt", bb ? 1 : 0,
               sysctlGetIntOr("debug.ninpia_s0ix_ready", 0),
               (sysctlGetIntOr("debug.ninpia_disp_iop_ok", 0) > 0 && sysctlGetIntOr("debug.ninpia_pm_state", 0) >= 1) ? 1 : 0);
        return 0;
    }

    // Legacy kill-switch: instant 1-file fallback to bash ninpiappcd.sh if needed
    if (fileExists(kLegacyFlag) && access(kLegacyScript, R_OK) == 0) {
        char *largv[] = {const_cast<char *>("/bin/bash"), const_cast<char *>(kLegacyScript), nullptr};
        execv("/bin/bash", largv);
    }

    mkdir(kBaseDir, 0755);
    mkdir(kCtlDir, 0755);
    mkdir(kRunDir, 0755);
    tightenCtlDir();
    gSt.boot_sec = queryBootEpoch();

    // 1. Self-pipe for <10 ms clean SIGTERM/SIGINT shutdown
    if (pipe(gSigPipe) == 0) {
        fcntl(gSigPipe[0], F_SETFL, O_NONBLOCK);
        fcntl(gSigPipe[1], F_SETFL, O_NONBLOCK);
        fcntl(gSigPipe[0], F_SETFD, FD_CLOEXEC);
        fcntl(gSigPipe[1], F_SETFD, FD_CLOEXEC);
        signal(SIGTERM, onSignal);
        signal(SIGINT, onSignal);
        signal(SIGPIPE, SIG_IGN);
        CFFileDescriptorContext sctx{};
        gSigCfd = CFFileDescriptorCreate(kCFAllocatorDefault, gSigPipe[0], false, onSigPipeReady, &sctx);
        if (gSigCfd) {
            CFFileDescriptorEnableCallBacks(gSigCfd, kCFFileDescriptorReadCallBack);
            CFRunLoopSourceRef ssrc = CFFileDescriptorCreateRunLoopSource(kCFAllocatorDefault, gSigCfd, 0);
            if (ssrc) {
                CFRunLoopAddSource(CFRunLoopGetMain(), ssrc, kCFRunLoopCommonModes);
                CFRelease(ssrc);
            }
        }
    }

    // 2. Event-driven AC <-> Battery power-source callback (<50 ms latency, 0 forks)
    CFRunLoopSourceRef psSrc = IOPSNotificationCreateRunLoopSource(onPowerSourceChanged, nullptr);
    if (psSrc) {
        CFRunLoopAddSource(CFRunLoopGetMain(), psSrc, kCFRunLoopCommonModes);
        CFRelease(psSrc);
    }

    // 3. kqueue EVFILT_VNODE watcher on /Users/Shared/ninpia/ctl (<5 ms NinpiaBar toggle latency)
    gCtlDirFd = open(kCtlDir, O_EVTONLY | O_CLOEXEC);
    gKqFd = kqueue();
    if (gCtlDirFd >= 0 && gKqFd >= 0) {
        fcntl(gKqFd, F_SETFD, FD_CLOEXEC);
        struct kevent kev{};
        EV_SET(&kev, gCtlDirFd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
               NOTE_WRITE | NOTE_RENAME | NOTE_EXTEND | NOTE_ATTRIB | NOTE_LINK, 0, nullptr);
        if (kevent(gKqFd, &kev, 1, nullptr, 0, nullptr) == 0) {
            CFFileDescriptorContext kctx{};
            gKqCfd = CFFileDescriptorCreate(kCFAllocatorDefault, gKqFd, false, onKqueueReady, &kctx);
            if (gKqCfd) {
                CFFileDescriptorEnableCallBacks(gKqCfd, kCFFileDescriptorReadCallBack);
                CFRunLoopSourceRef ksrc = CFFileDescriptorCreateRunLoopSource(kCFAllocatorDefault, gKqCfd, 0);
                if (ksrc) {
                    CFRunLoopAddSource(CFRunLoopGetMain(), ksrc, kCFRunLoopCommonModes);
                    CFRelease(ksrc);
                }
            }
        }
    }

    // 4. Initial tick immediately, then 3.0s in-process heartbeat timer (0 steady-state forks)
    logLine("ninpiappcd (native C++ zero-fork) started (pid=%d, src=%s)", (int)getpid(), queryAcPower() ? "ac" : "batt");
    runPolicyTick(/*from_event=*/false);

    CFRunLoopTimerRef timer = CFRunLoopTimerCreate(
        kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + 3.0, 3.0, 0, 0, onHeartbeatTimer, nullptr);
    if (timer) {
        CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopCommonModes);
    }

    CFRunLoopRun();

    if (timer) {
        CFRunLoopTimerInvalidate(timer);
        CFRelease(timer);
    }
    syncDisplaySleepAssertion(false);
    if (gKqCfd) { CFFileDescriptorInvalidate(gKqCfd); CFRelease(gKqCfd); }
    if (gSigCfd) { CFFileDescriptorInvalidate(gSigCfd); CFRelease(gSigCfd); }
    if (gKqFd >= 0) close(gKqFd);
    if (gCtlDirFd >= 0) close(gCtlDirFd);
    if (gSigPipe[0] >= 0) close(gSigPipe[0]);
    if (gSigPipe[1] >= 0) close(gSigPipe[1]);
    logLine("ninpiappcd exiting cleanly");
    return 0;
}
