import Cocoa
import CoreGraphics
import IOKit
import IOKit.ps
import IOKit.pwr_mgt
import Darwin

// libproc child-PID & process-list traversal for zero-subprocess Gentle Background E-Core Cage (PRIO_DARWIN_BG)
@_silgen_name("proc_listchildpids")
private func c_proc_listchildpids(_ ppid: pid_t, _ buffer: UnsafeMutableRawPointer?, _ buffersize: Int32) -> Int32

@_silgen_name("proc_listallpids")
private func c_proc_listallpids(_ buffer: UnsafeMutableRawPointer?, _ buffersize: Int32) -> Int32

@_silgen_name("proc_name")
private func c_proc_name(_ pid: pid_t, _ buffer: UnsafeMutableRawPointer?, _ buffersize: UInt32) -> Int32

@_silgen_name("proc_pidpath")
private func c_proc_pidpath(_ pid: pid_t, _ buffer: UnsafeMutableRawPointer?, _ buffersize: UInt32) -> Int32

// Darwin libnotify C bindings (works across Apple XPC sandboxes like VTDecoderXPCService!)
@_silgen_name("notify_register_check")
private func c_notify_register_check(_ name: UnsafePointer<CChar>, _ outToken: UnsafeMutablePointer<Int32>) -> UInt32

@_silgen_name("notify_get_state")
private func c_notify_get_state(_ token: Int32, _ state64: UnsafeMutablePointer<UInt64>) -> UInt32

@_silgen_name("notify_cancel")
private func c_notify_cancel(_ token: Int32) -> UInt32

// MARK: - Dynamic Hardware Identity (zero subprocess spawning)

private struct NinpiaHardwareIdentity {
    let cpuShort: String
    let gpuShort: String
    let bannerTitle: String

    static let current: NinpiaHardwareIdentity = {
        var cpuRaw = ""
        var len: size_t = 0
        if sysctlbyname("machdep.cpu.brand_string", nil, &len, nil, 0) == 0, len > 1, len < 256 {
            var buf = [CChar](repeating: 0, count: len)
            if sysctlbyname("machdep.cpu.brand_string", &buf, &len, nil, 0) == 0 {
                cpuRaw = String(cString: buf).trimmingCharacters(in: .whitespacesAndNewlines)
            }
        }
        var cpuShort = "AMD APU"
        for tok in cpuRaw.split(separator: " ") {
            let s = String(tok)
            if s.count >= 4, let first = s.first, first.isNumber {
                cpuShort = s
                break
            }
        }

        var gpuModel = "AMD Radeon 780M"
        let svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NinpiaAccelerator"))
        if svc != 0 {
            defer { IOObjectRelease(svc) }
            if let prop = IORegistryEntryCreateCFProperty(svc, "model" as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue() {
                if let d = prop as? Data, let s = String(data: d, encoding: .utf8) {
                    let clean = s.trimmingCharacters(in: CharacterSet(charactersIn: "\0 \t\r\n"))
                    if !clean.isEmpty { gpuModel = clean }
                } else if let s = prop as? String, !s.isEmpty {
                    gpuModel = s
                }
            }
        }
        let gpuShort: String = {
            if let last = gpuModel.split(separator: " ").last, last.count <= 8 {
                return String(last)
            }
            return "iGPU"
        }()

        return NinpiaHardwareIdentity(
            cpuShort: cpuShort,
            gpuShort: gpuShort,
            bannerTitle: "ninpia · AMD Phoenix (\(cpuShort) / \(gpuShort))"
        )
    }()
}

// MARK: - Low-level Telemetry Readers (zero subprocess spawning!)

struct VcnLiveMeta {
    var active: Bool = false
    var op: String = ""       // "DEC" or "ENC"
    var codec: String = ""    // "H.264", "HEVC", "VP9", "AV1"
    var width: Int = 0
    var height: Int = 0
    var bitDepth: Int = 8
    var proc: String = ""
    var ageSec: Double = 999.0

    var resTag: String {
        if width == 3840 && height == 2160 { return "4K" }
        if width == 2560 && height == 1440 { return "1440p" }
        if width == 1920 && height == 1080 { return "1080p" }
        if width == 1280 && height == 720  { return "720p" }
        if width > 0 && height > 0 { return "\(width)×\(height)" }
        return ""
    }

    var opCn: String {
        return op == "ENC" ? "硬编" : "硬解"
    }

    var shortSummary: String {
        guard !codec.isEmpty else { return "" }
        let res = resTag.isEmpty ? "" : " \(resTag)"
        return "\(codec)\(res) \(bitDepth)b"
    }

    var detailedSummary: String {
        guard !codec.isEmpty else { return "" }
        let res = (width > 0 && height > 0) ? " · \(width)×\(height)" : ""
        let procStr = proc.isEmpty ? "" : " · \(proc)"
        return "\(codec)\(res) · \(bitDepth)-bit\(procStr)"
    }
}

struct Telemetry {
    // SMU / GPU (NinpiaKMD)
    var pmState: Int = 0
    var socketMw: Int = 0
    var socketMwAvg: Int = 0
    var coreMwAvg: Int = 0
    var apuMw: Int = 0
    var socMw: Int = 0
    var gfxClk: Int = 0
    var gfxBusy: Int = 0
    var gfxTempC: Double = 0
    var socTempC: Double = 0
    var pmMode: Int = 0
    var pmGfxMax: Int = 0
    var pmErrors: Int = 0
    var hangKills: Int = 0
    var gfxoffEnabled: Int = 0
    var gfxoffState: Int = 0
    var gfxAllows: Int = 0
    var gfxWakes: Int = 0
    var cgState: Int = 0
    var iopOk: Int = 0

    // DCN 3.1.4 Hardware Zero-Copy Scanout (NinpiaFramebuffer VMID15) & eDP HW ProMotion DRR
    var zcSupported: Bool = false
    var zcEnabled: Int = 0
    var zcFlips: Int = 0
    var zcFaults: Int = 0
    var zcFlipUs: Int = 0
    var drrSupported: Bool = false
    var drrEnabled: Int = 0
    var drrModeHz: Int = 120
    var drrEffHz: Int = 120
    var drrIdleHz: Int = 48
    var drrIdleMs: Int = 400
    var drrVmin: Int = 1889
    var drrDrops: Int = 0
    var drrSnaps: Int = 0
    var drrHasDrops: Bool = false
    var gammaSupported: Bool = false
    var gammaEnabled: Int = 0
    var gammaActive: Int = 0
    var gammaBypass: Int = 1
    var gammaApplies: Int = 0
    var gammaHasApplies: Bool = false
    var cscSupported: Bool = false
    var cscPreset: Int = 0
    var cscActive: Int = 0
    var psrSupported: Bool = false
    var psrEnabled: Int = 0
    var psrActive: Int = 0
    var psrTripped: Int = 0
    var psrEnters: Int = 0
    var psrFails: Int = 0
    var vblRelaxActive: Int = 0
    var vblRelaxEnters: Int = 0
    var dsclActive: Int = 0
    var dsclWidth: Int = 0
    var dsclHeight: Int = 0

    // VCN 4.0.2 VideoToolbox HW Decode/Encode (NinpiaKMD build 47 + NinpiaVADriver)
    var vcnUp: Int = 0
    var vcnBundleInstalled: Bool = false
    var vcnAv1BundleInstalled: Bool = false
    var vcnVaOff: Bool = false
    var vcnNoEnc: Bool = false
    var vcnHevcBoardId: Int = 0
    var vcnAv1Cap: Int = 0
    var vcnSubmits: Int = 0
    var vcnStuck: Int = 0
    var vcnLostFences: Int = 0
    var vcnLongestPendingMs: Int = 0
    var mmvmFaultHex: String = "0x0"
    var mmvmHasFault: Bool = false

    // Native Metal & GPU Health Diagnostics
    var metalIsNative: Bool = false
    var metalWsNative: Bool = false
    var gcFaultHex: String = "0x0"
    var gcHasFault: Bool = false
    var vmNoMem: Int = 0
    var vmNoRes: Int = 0
    var vmWiredMb: Int = 0
    var vmUmaMb: Int = 0
    var dcnS0i3Mask: Int = 0
    var wifiUp: Bool = false
    var staleDriverProcs: [String] = []

    // Computed live VCN activity (populated by VcnRateTracker)
    var vcnRateFps: Double = 0.0
    var vcnActive: Bool = false
    var vcnMeta: VcnLiveMeta = VcnLiveMeta()
    var vcnLastMeta: VcnLiveMeta = VcnLiveMeta()

    // NinpiaS0ix Sleep Telemetry
    var s0ixReady: Int = 0
    var s0i3Status: Int = 0
    var s0i3LastUs: Int = 0
    var s0ixSleeps: Int = 0
    var bootCanaryPending: Bool = false

    // CPU CPPC (NinpiaCPPC) & Native Kernel CLPC (NinpiaS0ix v22+)
    var cppcSupported: Int = 0
    var cppcEnabled: Int = 0
    var cppcEpp: Int = -1
    var cppcBoost: Int = 1
    var clpcAvailable: Bool = false
    var clpcMode: Int = 0
    var clpcAc: Int = 1
    var clpcMaxCbNs: Int = 0
    var clpcWrites: Int = 0
    var chooseCpuAvailable: Bool = false
    var chooseCpuMode: Int = 0
    var chooseGolden: Int = 0
    var ecoreAvailable: Bool = false
    var ecoreCnt: Int = 0
    var ecorePack: Int = 0
    var raceBoosts: Int = 0
    var idleC3Pct: Int = 0
    var idleC3Adapt: Int = 0

    // Battery (AppleSmartBattery raw hardware + IOPowerSources native)
    var battPresent: Bool = false
    var battPct: Int = 0        // Real physical cell % (CurrentCapacity / MaxCapacity)
    var battSysPct: Int = 0     // macOS smoothed % (IOPowerSources)
    var battExternal: Bool = false
    var battCharging: Bool = false
    var battWatts: Double = 0
    var battWattsFresh: Bool = false
    var battUpdateEpoch: Int64 = 0
    var battTimeRemMin: Int = -1

    // Network / AirDrop
    var awdlUp: Bool = false

    // Display
    var displayWidth: Int = 0
    var displayHeight: Int = 0
    var displayPixelW: Int = 0
    var displayPixelH: Int = 0
    var displayHz: Double = 0
}

func sysctlInt(_ name: String) -> Int? {
    var val: Int32 = 0
    var size = MemoryLayout<Int32>.size
    if sysctlbyname(name, &val, &size, nil, 0) == 0 {
        return Int(val)
    }
    var val64: Int64 = 0
    var size64 = MemoryLayout<Int64>.size
    if sysctlbyname(name, &val64, &size64, nil, 0) == 0 {
        return Int(val64)
    }
    return nil
}

func sysctlString(_ name: String) -> String? {
    for _ in 0..<2 {
        var size: Int = 0
        guard sysctlbyname(name, nil, &size, nil, 0) == 0, size > 0, size <= 65536 else { return nil }
        var bufSize = size + 64
        var buf = [CChar](repeating: 0, count: bufSize + 1)
        if sysctlbyname(name, &buf, &bufSize, nil, 0) == 0 {
            buf[min(bufSize, buf.count - 1)] = 0
            return String(cString: buf)
        }
        if errno != ENOMEM { return nil }
    }
    return nil
}

func extractIntAfter(_ text: String, prefix: String) -> Int? {
    guard let r = text.range(of: prefix) else { return nil }
    let tail = text[r.upperBound...]
    var numStr = ""
    for ch in tail {
        if ch.isNumber || (numStr.isEmpty && ch == "-") {
            numStr.append(ch)
        } else {
            break
        }
    }
    return Int(numStr)
}

func extractHexAfter(_ text: String, prefix: String) -> String? {
    guard let r = text.range(of: prefix) else { return nil }
    let tail = text[r.upperBound...]
    var hex = ""
    for ch in tail {
        if ch.isHexDigit || ch == "x" || ch == "X" {
            hex.append(ch)
        } else {
            break
        }
    }
    return hex.isEmpty ? nil : hex
}

func isInterfaceUp(_ target: String) -> Bool {
    var ifaddr: UnsafeMutablePointer<ifaddrs>?
    guard getifaddrs(&ifaddr) == 0, let first = ifaddr else { return false }
    defer { freeifaddrs(ifaddr) }
    var ptr: UnsafeMutablePointer<ifaddrs>? = first
    while let cur = ptr {
        let name = String(cString: cur.pointee.ifa_name)
        if name == target {
            let flags = Int32(cur.pointee.ifa_flags)
            if (flags & IFF_UP) != 0 && (flags & IFF_RUNNING) != 0 {
                return true
            }
        }
        ptr = cur.pointee.ifa_next
    }
    return false
}

private var gLastValidBattWatts: Double = 0
private var gLastValidBattTs: TimeInterval = 0
private var gLastBattExternal: Bool? = nil
private var gLastMinBattEpoch: Int64 = 0
private var gLastBattRawMv: Int64 = 0
private var gLastBattRawInst: Int64 = 0
private var gLastBattRawAvg: Int64 = 0
private var gLastBattChangeTs: TimeInterval = 0
private var gBattRawChangedPostEvent: Bool = false

func readBattery(into t: inout Telemetry, minBattEpoch: Int64 = 0) {
    if let snapshot = IOPSCopyPowerSourcesInfo()?.takeRetainedValue(),
       let list = IOPSCopyPowerSourcesList(snapshot)?.takeRetainedValue() as? [CFTypeRef] {
        for ps in list {
            if let desc = IOPSGetPowerSourceDescription(snapshot, ps)?.takeUnretainedValue() as? [String: Any],
               (desc[kIOPSTypeKey as String] as? String) == (kIOPSInternalBatteryType as String) {
                t.battPresent = (desc[kIOPSIsPresentKey as String] as? Bool) ?? true
                if let cur = desc[kIOPSCurrentCapacityKey as String] as? Int,
                   let maxC = desc[kIOPSMaxCapacityKey as String] as? Int, maxC > 0 {
                    t.battSysPct = min(100, max(0, Int(round(Double(cur) * 100.0 / Double(maxC)))))
                }
                if let state = desc[kIOPSPowerSourceStateKey as String] as? String {
                    t.battExternal = (state == (kIOPSACPowerValue as String))
                }
                t.battCharging = (desc[kIOPSIsChargingKey as String] as? Bool) ?? false
                if !t.battExternal, let rem = desc[kIOPSTimeToEmptyKey as String] as? Int, rem > 0, rem < 65535 {
                    t.battTimeRemMin = rem
                } else if t.battCharging, let full = desc[kIOPSTimeToFullChargeKey as String] as? Int, full > 0, full < 65535 {
                    t.battTimeRemMin = full
                }
                break
            }
        }
    }

    // Drop cached battery wattage immediately on AC<->Battery switch or sleep/wake transition.
    if gLastBattExternal != t.battExternal || gLastMinBattEpoch != minBattEpoch {
        gLastBattExternal = t.battExternal
        gLastMinBattEpoch = minBattEpoch
        gLastValidBattWatts = 0
        gLastValidBattTs = 0
        gLastBattRawMv = 0
        gLastBattRawInst = 0
        gLastBattRawAvg = 0
        gLastBattChangeTs = 0
        gBattRawChangedPostEvent = false
    }

    let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"))
    guard service != 0 else {
        t.battPct = t.battSysPct
        t.battWattsFresh = false
        return
    }
    defer { IOObjectRelease(service) }
    var propsRef: Unmanaged<CFMutableDictionary>?
    guard IORegistryEntryCreateCFProperties(service, &propsRef, kCFAllocatorDefault, 0) == KERN_SUCCESS,
          let dict = propsRef?.takeRetainedValue() as? [String: Any] else {
        t.battPct = t.battSysPct
        t.battWattsFresh = false
        return
    }

    t.battPresent = (dict["BatteryInstalled"] as? Bool) ?? t.battPresent
    if let cur = dict["CurrentCapacity"] as? Int, let maxC = dict["MaxCapacity"] as? Int, maxC > 0 {
        t.battPct = min(100, max(0, Int(round(Double(cur) * 100.0 / Double(maxC)))))
    } else if let cur = dict["AppleRawCurrentCapacity"] as? Int, let maxC = dict["AppleRawMaxCapacity"] as? Int, maxC > 0 {
        t.battPct = min(100, max(0, Int(round(Double(cur) * 100.0 / Double(maxC)))))
    } else {
        t.battPct = t.battSysPct
    }

    let mv = (dict["Voltage"] as? NSNumber)?.int64Value ?? 0
    let instMa = (dict["InstantAmperage"] as? NSNumber)?.int64Value ?? 0
    let avgMa  = (dict["Amperage"] as? NSNumber)?.int64Value ?? 0
    let updEpoch = (dict["UpdateTime"] as? NSNumber)?.int64Value ?? 0
    t.battUpdateEpoch = updEpoch
    let nowEpoch = Int64(Date().timeIntervalSince1970)

    let nowTs = ProcessInfo.processInfo.systemUptime
    if mv != gLastBattRawMv || instMa != gLastBattRawInst || avgMa != gLastBattRawAvg {
        if gLastBattRawMv != 0 || gLastBattRawInst != 0 || gLastBattRawAvg != 0 {
            gBattRawChangedPostEvent = true
        }
        gLastBattRawMv = mv
        gLastBattRawInst = instMa
        gLastBattRawAvg = avgMa
        gLastBattChangeTs = nowTs
    }

    // WUJIE 14 EC updates UpdateTime once every ~60-90s (while InstantAmperage/Amperage
    // may refresh earlier):
    //  - Reject 0 or 0xF800 (-2048 mA fake ~24.9 W) glitches.
    //  - On Battery, strictly reject positive (stale AC charging) current and pre-wake /
    //    pre-unplug / wake-inrush (< +5s) samples; relax stale cutoff to 180s (or recent
    //    raw mV/mA movement) so steady-state reads never suffer a 75s cliff jump back to APU W.
    //  - On Battery discharge, prefer EC smoothed Amperage over spiky 1s InstantAmperage so
    //    short bursts never pin the menu bar at a bogus high peak for 60s.
    let ecFreshForBatt: Bool
    if t.battExternal {
        ecFreshForBatt = true
    } else if updEpoch > 0 {
        let pastEvent = (minBattEpoch == 0) || (updEpoch >= minBattEpoch + 5) ||
                        (gBattRawChangedPostEvent && (nowEpoch - minBattEpoch) >= 10)
        let recentMove = (gLastBattChangeTs > 0) && ((nowTs - gLastBattChangeTs) <= 180.0)
        let notAncient = ((nowEpoch - updEpoch) <= 180) || recentMove
        ecFreshForBatt = pastEvent && notAncient
    } else {
        ecFreshForBatt = (minBattEpoch == 0) || ((nowEpoch - minBattEpoch) >= 15)
    }

    let instBad = (instMa == 0) || (!t.battExternal && (instMa == -2048 || instMa > 0))
    let avgBad  = (avgMa  == 0) || (!t.battExternal && (avgMa  == -2048 || avgMa  > 0))
    let primaryMa: Int64?
    if t.battExternal {
        primaryMa = !instBad ? instMa : (!avgBad ? avgMa : nil)
    } else {
        primaryMa = !avgBad ? avgMa : (!instBad ? instMa : nil)
    }
    if ecFreshForBatt, let ma = primaryMa {
        t.battWatts = Double(mv) * Double(ma) / 1_000_000.0
        t.battWattsFresh = true
        gLastValidBattWatts = t.battWatts
        gLastValidBattTs = nowTs
    } else if ecFreshForBatt && !t.battExternal && gLastValidBattWatts <= -0.5 && (nowTs - gLastValidBattTs) <= 120.0 {
        t.battWatts = gLastValidBattWatts
        t.battWattsFresh = true
    } else {
        t.battWatts = 0
        t.battWattsFresh = false
    }
}

// MARK: - Gentle Background E-Core Cage (ZERO SIGSTOP, macOS-native PRIO_DARWIN_BG + NinpiaS0ix v22.7)

final class BackgroundECoreCage {
    private static let kPrioDarwinProcess: Int32 = 4     // PRIO_DARWIN_PROCESS
    private static let kPrioDarwinBg: Int32 = 0x1000     // PRIO_DARWIN_BG (PRI=4 + 10s timer coalescing + Virtual E-Core)
    private static let kGraceBackgroundSec: TimeInterval = 15.0
    private static let kGraceHiddenSec: TimeInterval = 1.5
    private static let kGraceOccludedHideSec: TimeInterval = 15.0
    private static let kOcclusionPollSec: TimeInterval = 5.0
    private static let kChildSweepSec: TimeInterval = 10.0

    // Presets for non-interactive headless background daemon/helper caging (battery-only, same UID).
    private static let cloudBgNameSubstrings: [String] = [
        "netdisk_service", "baidunetdisk", "onedrive", "dropbox", "googledrive"
    ]
    private static let headlessBgNameSubstrings: [String] = [
        "netdisk_service", "baidunetdisk", "onedrive", "dropbox", "googledrive",
        "language_server", "gh-", "mdworker"
    ]
    // Immutable critical session/system process deny list (never cage even if user enters them).
    private static let criticalSystemDenyNames: [String] = [
        "windowserver", "loginwindow", "dock", "finder", "coreaudiod",
        "launchd", "cfprefsd", "distnoted", "securityd", "trustd", "ninpiabar"
    ]

    // UI-blocking macOS icon & QuickLook agents that Apple launches in PRIO_DARWIN_BG (PRI=4 + IOPOL_THROTTLE):
    // They consume 0.0% CPU at idle, yet directly block Finder/Dock/Spotlight icon rendering under Tahoe's
    // Liquid Glass LZFSE/ARGB16F/ISIconSegmentation pipeline; promoting them to normal priority removes both
    // E-Core throttling and disk I/O throttling (empirically 2.6x-4.2x faster cold icons at 0.00 W idle cost).
    private static let uiLatencyPromoteNames: [String] = [
        "iconservicesagent", "quicklookuiservice", "quicklookd", "quicklooksatellite",
        "thumbnailsagent", "imagethumbnailextension", "textthumbnailextension"
    ]

    // Strict safety exclusions: never throttle or auto-hide VPN/proxy, input methods, desktop helpers,
    // or video-editing / 3D rendering / creative apps (so background exports never get slowed down!).
    private static let excludedBundleSubstrings: [String] = [
        "shadowrocket", "clash", "surge", "mihomo", "v2ray", "sing-box", "singbox",
        "tailscale", "wireguard", "zerotier", "openvpn", "tunnelblick", "proxifier",
        "karabiner", "betterdisplay", "macmousefix", "linearmouse", "raycast", "alfred",
        "inputmethod", "rime", "squirrel", "sogou", "ninpiabar",
        "finalcut", "imovie", "compressor", "davinci", "resolve", "premiere",
        "aftereffects", "capcut", "jianying", "videofusion", "blender",
        "handbrake", "obs", "logic", "xcode"
    ]

    private let myPid: pid_t = getpid()
    private let myUid: uid_t = getuid()
    private var enabled: Bool = false
    private var autoHideEnabled: Bool = false
    private var onBattery: Bool = false
    private var daemonPreset: String = "standard" // off | cloud | standard | custom
    private var customCageNames: [String] = []
    private var customExcludeNames: [String] = []
    private var lastFrontPid: pid_t = 0
    // Tracked caged root apps: rootPid -> (appName, set of all caged PIDs including helpers)
    private var cagedApps: [pid_t: (name: String, pids: Set<pid_t>)] = [:]
    private var cagedWorkers: [pid_t: String] = [:]
    private var cagedWebKitPids: Set<pid_t> = []
    private var promotedUiPids: Set<pid_t> = []
    private var pendingTimers: [pid_t: Timer] = [:]
    private var occludedSince: [pid_t: Date] = [:]
    private var autoHiddenApps: [pid_t: String] = [:]
    private var occlusionTimer: Timer?
    private var childSweepTimer: Timer?
    private var observers: [NSObjectProtocol] = []

    var onStateChanged: (() -> Void)?

    var isEnabled: Bool { enabled }
    var isAutoHideEnabled: Bool { autoHideEnabled }
    var isActiveOnBattery: Bool { enabled && onBattery }
    var isAutoHideActiveOnBattery: Bool { autoHideEnabled && onBattery }
    var cagedAppCount: Int { cagedApps.count }
    var cagedWorkerCount: Int { cagedWorkers.count + cagedWebKitPids.count }
    var cagedWebKitCount: Int { cagedWebKitPids.count }
    var cagedWorkerNames: [String] { Array(Set(cagedWorkers.values)).sorted() }
    var cagedProcessCount: Int { cagedApps.values.reduce(0) { $0 + $1.pids.count } + cagedWorkers.count + cagedWebKitPids.count }
    var cagedAppNames: [String] { cagedApps.values.map { $0.name }.sorted() }
    var autoHiddenAppNames: [String] { autoHiddenApps.values.sorted() }

    static func sanitizeNameTokens(_ raw: [String]) -> [String] {
        var out: [String] = []
        var seen: Set<String> = []
        for item in raw {
            let tok = item.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
            guard tok.count >= 3, !seen.contains(tok) else { continue }
            seen.insert(tok)
            out.append(tok)
        }
        return out
    }

    private func activeWorkerPatterns() -> (patterns: [String], allowWebKit: Bool) {
        switch daemonPreset {
        case "off":
            return ([], false)
        case "cloud":
            return (Self.cloudBgNameSubstrings, false)
        case "custom":
            return (Self.headlessBgNameSubstrings + customCageNames, true)
        default:
            return (Self.headlessBgNameSubstrings, true)
        }
    }

    private func isWorkerNameExcluded(_ lowerName: String) -> Bool {
        for crit in Self.criticalSystemDenyNames where lowerName.contains(crit) { return true }
        for promo in Self.uiLatencyPromoteNames where lowerName.contains(promo) { return true }
        for ex in Self.excludedBundleSubstrings where lowerName.contains(ex) { return true }
        for ex in customExcludeNames where lowerName.contains(ex) { return true }
        return false
    }

    func updateDaemonRules(preset: String, customCage: [String], customExclude: [String]) {
        daemonPreset = preset
        customCageNames = Self.sanitizeNameTokens(customCage)
        customExcludeNames = Self.sanitizeNameTokens(customExclude)
        let rule = activeWorkerPatterns()
        var changed = false
        if !rule.allowWebKit && !cagedWebKitPids.isEmpty {
            restoreWebKitWorkers()
            changed = true
        }
        for (pid, nm) in Array(cagedWorkers) {
            let low = nm.lowercased()
            let stillMatch = rule.patterns.contains(where: { low.contains($0) }) && !isWorkerNameExcluded(low)
            if !stillMatch {
                cagedWorkers.removeValue(forKey: pid)
                _ = setpriority(Self.kPrioDarwinProcess, id_t(pid), 0)
                changed = true
            }
        }
        // Also release any GUI app matching newly added custom exclusions
        if !customExcludeNames.isEmpty {
            for (rootPid, entry) in Array(cagedApps) {
                let low = entry.name.lowercased()
                if customExcludeNames.contains(where: { low.contains($0) }) {
                    uncageApp(rootPid: rootPid)
                    changed = true
                }
            }
        }
        if enabled && onBattery {
            sweepBackgroundSubtreesAndWorkers()
        } else if changed {
            onStateChanged?()
        }
    }

    init(initialEnabled: Bool, initialAutoHide: Bool = true) {
        self.enabled = initialEnabled
        self.autoHideEnabled = initialAutoHide
        self.lastFrontPid = NSWorkspace.shared.frontmostApplication?.processIdentifier ?? 0
        installObservers()
        promoteUiLatencyServicesNow()
    }

    deinit {
        stopOcclusionTimer()
        stopChildSweepTimer()
        restoreAll()
        let nc = NSWorkspace.shared.notificationCenter
        for obs in observers { nc.removeObserver(obs) }
    }

    func setEnabled(_ want: Bool) {
        guard want != enabled else { return }
        enabled = want
        if !enabled {
            stopChildSweepTimer()
            restoreAll()
        } else if onBattery {
            scanExistingBackgroundApps()
            startChildSweepTimer()
        }
        onStateChanged?()
    }

    func setAutoHideEnabled(_ want: Bool) {
        guard want != autoHideEnabled else { return }
        autoHideEnabled = want
        if autoHideEnabled && onBattery {
            startOcclusionTimer()
            pollOccludedApps()
        } else {
            stopOcclusionTimer()
            occludedSince.removeAll()
        }
        onStateChanged?()
    }

    func updatePowerSource(isExternal: Bool, battPresent: Bool) {
        let nowBatt = battPresent && !isExternal
        guard nowBatt != onBattery else { return }
        onBattery = nowBatt
        if !onBattery {
            // Plugged into AC: immediately restore all apps to full uncapped P-Core performance (<1 ms),
            // and stop occlusion/subtree polling (do not forcibly unhide apps to avoid stealing focus).
            stopOcclusionTimer()
            stopChildSweepTimer()
            occludedSince.removeAll()
            restoreAll()
        } else {
            if enabled {
                scanExistingBackgroundApps()
                startChildSweepTimer()
            }
            if autoHideEnabled {
                startOcclusionTimer()
                pollOccludedApps()
            }
        }
        onStateChanged?()
    }

    private func startOcclusionTimer() {
        guard occlusionTimer == nil else { return }
        let t = Timer(timeInterval: Self.kOcclusionPollSec, repeats: true) { [weak self] _ in
            self?.pollOccludedApps()
        }
        t.tolerance = 2.0
        RunLoop.main.add(t, forMode: .common)
        occlusionTimer = t
    }

    private func stopOcclusionTimer() {
        occlusionTimer?.invalidate()
        occlusionTimer = nil
    }

    private func startChildSweepTimer() {
        guard childSweepTimer == nil else { return }
        let t = Timer(timeInterval: Self.kChildSweepSec, repeats: true) { [weak self] _ in
            self?.sweepBackgroundSubtreesAndWorkers()
        }
        t.tolerance = 3.0
        RunLoop.main.add(t, forMode: .common)
        childSweepTimer = t
    }

    private func stopChildSweepTimer() {
        childSweepTimer?.invalidate()
        childSweepTimer = nil
    }

    private func procNameString(_ pid: pid_t) -> String {
        var buf = [CChar](repeating: 0, count: 128)
        let n = c_proc_name(pid, &buf, UInt32(buf.count))
        guard n > 0 else { return "" }
        return String(cString: buf)
    }

    private func procPathString(_ pid: pid_t) -> String {
        var buf = [CChar](repeating: 0, count: 1024)
        let n = c_proc_pidpath(pid, &buf, UInt32(buf.count))
        guard n > 0 else { return "" }
        return String(cString: buf)
    }

    private func restoreWebKitWorkers() {
        guard !cagedWebKitPids.isEmpty else { return }
        for pid in cagedWebKitPids {
            _ = setpriority(Self.kPrioDarwinProcess, id_t(pid), 0)
        }
        cagedWebKitPids.removeAll()
    }

    private func promoteUiLatencyServicesNow() {
        let byteCap = c_proc_listallpids(nil, 0)
        guard byteCap > 0 else { return }
        let maxPids = max(Int(byteCap) / MemoryLayout<pid_t>.size + 64, 512)
        var allPids = [pid_t](repeating: 0, count: maxPids)
        let gotBytes = c_proc_listallpids(&allPids, Int32(maxPids * MemoryLayout<pid_t>.size))
        let count = max(0, min(maxPids, Int(gotBytes) / MemoryLayout<pid_t>.size))
        var liveSet: Set<pid_t> = []
        liveSet.reserveCapacity(count)
        for i in 0..<count {
            let pid = allPids[i]
            if pid > 1 { liveSet.insert(pid) }
        }
        promoteUiLatencyServices(allPids: allPids, count: count, liveSet: liveSet)
    }

    private func promoteUiLatencyServices(allPids: [pid_t], count: Int, liveSet: Set<pid_t>) {
        for pid in Array(promotedUiPids) where !liveSet.contains(pid) {
            promotedUiPids.remove(pid)
        }
        for i in 0..<count {
            let pid = allPids[i]
            if pid <= 1 || pid == myPid || promotedUiPids.contains(pid) { continue }
            let nm = procNameString(pid).lowercased()
            if nm.isEmpty { continue }
            var wantPromote = false
            for sub in Self.uiLatencyPromoteNames {
                if nm == sub || nm.contains(sub) { wantPromote = true; break }
            }
            if !wantPromote { continue }
            var kinfo = kinfo_proc()
            var sz = MemoryLayout<kinfo_proc>.size
            var mib: [Int32] = [CTL_KERN, KERN_PROC, KERN_PROC_PID, pid]
            if sysctl(&mib, 4, &kinfo, &sz, nil, 0) == 0 && kinfo.kp_eproc.e_ucred.cr_uid == myUid {
                if setpriority(Self.kPrioDarwinProcess, id_t(pid), 0) == 0 {
                    promotedUiPids.insert(pid)
                }
            }
        }
    }

    private func sweepBackgroundSubtreesAndWorkers() {
        guard onBattery && enabled else { return }
        let frontApp = NSWorkspace.shared.frontmostApplication
        let frontPid = frontApp?.processIdentifier ?? 0
        let frontBid = (frontApp?.bundleIdentifier ?? "").lowercased()
        let safariIsFront = (frontBid == "com.apple.safari")
        let frontTree: Set<pid_t> = (frontPid > 1) ? collectSameUidDescendants(rootPid: frontPid) : []
        let activeAsserts = pidsHoldingActiveMediaOrSleepAssertion()
        var changed = false

        // If Safari just became frontmost or any Safari app holds a media/sleep assertion, release WebKit XPCs immediately
        let safariHasAssert = NSRunningApplication.runningApplications(withBundleIdentifier: "com.apple.Safari")
            .contains { activeAsserts.contains($0.processIdentifier) }
        if safariIsFront || safariHasAssert {
            if !cagedWebKitPids.isEmpty {
                restoreWebKitWorkers()
                changed = true
            }
        }

        // 1. Catch newly spawned child processes under already-caged background GUI apps,
        //    and immediately release any app that acquired an active media/call/display assertion.
        for rootPid in Array(cagedApps.keys) {
            if rootPid == frontPid {
                uncageApp(rootPid: rootPid)
                continue
            }
            guard let liveApp = NSRunningApplication(processIdentifier: rootPid),
                  !liveApp.isTerminated, !liveApp.isActive else {
                uncageApp(rootPid: rootPid)
                continue
            }
            let pids = collectSameUidDescendants(rootPid: rootPid)
            if !pids.isDisjoint(with: activeAsserts) {
                uncageApp(rootPid: rootPid)
                continue
            }
            if var entry = cagedApps[rootPid] {
                for pid in pids where !entry.pids.contains(pid) {
                    if setpriority(Self.kPrioDarwinProcess, id_t(pid), Self.kPrioDarwinBg) == 0 {
                        entry.pids.insert(pid)
                        changed = true
                    }
                }
                cagedApps[rootPid] = entry
            }
        }

        // 2. Gently cage detached same-UID heavy background workers (outside the frontmost app tree)
        let byteCap = c_proc_listallpids(nil, 0)
        guard byteCap > 0 else {
            if changed { onStateChanged?() }
            return
        }
        let maxPids = max(Int(byteCap) / MemoryLayout<pid_t>.size + 64, 512)
        var allPids = [pid_t](repeating: 0, count: maxPids)
        let gotBytes = c_proc_listallpids(&allPids, Int32(maxPids * MemoryLayout<pid_t>.size))
        let count = max(0, min(maxPids, Int(gotBytes) / MemoryLayout<pid_t>.size))
        var liveSet: Set<pid_t> = []
        liveSet.reserveCapacity(count)
        let alreadyInApps: Set<pid_t> = cagedApps.values.reduce(into: Set<pid_t>()) { $0.formUnion($1.pids) }

        var webKitHasMediaAssert = false
        for i in 0..<count {
            let pid = allPids[i]
            if pid <= 1 || pid == myPid { continue }
            liveSet.insert(pid)
            if activeAsserts.contains(pid) {
                let nmChk = procNameString(pid).lowercased()
                if nmChk.contains("com.apple.webkit") {
                    webKitHasMediaAssert = true
                }
            }
        }
        if webKitHasMediaAssert && !cagedWebKitPids.isEmpty {
            restoreWebKitWorkers()
            changed = true
        }
        promoteUiLatencyServices(allPids: allPids, count: count, liveSet: liveSet)
        let canCageWebKit = (!safariIsFront && !safariHasAssert && !webKitHasMediaAssert)

        for i in 0..<count {
            let pid = allPids[i]
            if pid <= 1 || pid == myPid { continue }
            if frontTree.contains(pid) || alreadyInApps.contains(pid) || activeAsserts.contains(pid) {
                if cagedWorkers.removeValue(forKey: pid) != nil {
                    _ = setpriority(Self.kPrioDarwinProcess, id_t(pid), 0)
                    changed = true
                }
                if cagedWebKitPids.remove(pid) != nil {
                    _ = setpriority(Self.kPrioDarwinProcess, id_t(pid), 0)
                    changed = true
                }
                continue
            }
            if cagedWorkers[pid] != nil || cagedWebKitPids.contains(pid) { continue }
            let rawNm = procNameString(pid)
            let nm = rawNm.lowercased()
            if nm.isEmpty { continue }
            let rule = activeWorkerPatterns()
            var isBgWebKit = false
            if rule.allowWebKit && canCageWebKit &&
               (nm.contains("com.apple.webkit.webcontent") || nm.contains("com.apple.webkit.gpu")) {
                // Strictly cage Safari's own WebKit XPC helpers, never another foreground app's WKWebView
                let pth = procPathString(pid).lowercased()
                isBgWebKit = pth.contains("/safari/webkit.framework/")
            }
            var matched = isBgWebKit
            if !matched {
                for sub in rule.patterns {
                    if nm.contains(sub) { matched = true; break }
                }
            }
            if !matched { continue }
            if !isBgWebKit && isWorkerNameExcluded(nm) { continue }
            var kinfo = kinfo_proc()
            var sz = MemoryLayout<kinfo_proc>.size
            var mib: [Int32] = [CTL_KERN, KERN_PROC, KERN_PROC_PID, pid]
            if sysctl(&mib, 4, &kinfo, &sz, nil, 0) == 0 && kinfo.kp_eproc.e_ucred.cr_uid == myUid {
                if setpriority(Self.kPrioDarwinProcess, id_t(pid), Self.kPrioDarwinBg) == 0 {
                    if isBgWebKit {
                        cagedWebKitPids.insert(pid)
                    } else {
                        cagedWorkers[pid] = rawNm
                    }
                    changed = true
                }
            }
        }
        // Prune terminated workers
        for pid in Array(cagedWorkers.keys) where !liveSet.contains(pid) {
            cagedWorkers.removeValue(forKey: pid)
            changed = true
        }
        for pid in Array(cagedWebKitPids) where !liveSet.contains(pid) {
            cagedWebKitPids.remove(pid)
            changed = true
        }
        if changed {
            onStateChanged?()
        }
    }

    // Pure geometric 100%-occlusion check: returns true iff target rect is completely covered
    // by one or more higher-Z opaque windows (never hides split-screen or peeking windows).
    static func isRectFullyCovered(_ target: CGRect, by occluders: [CGRect]) -> Bool {
        guard !occluders.isEmpty, target.width >= 50.0, target.height >= 50.0 else { return false }
        // Fast O(N) path: single stacked/maximized window covers target (4pt tolerance for shadows/borders)
        for o in occluders {
            if o.insetBy(dx: -4.0, dy: -4.0).contains(target) {
                return true
            }
        }
        // Multi-window union path: 8x8 interior grid (inset 4pt from edges) must be 100% covered
        let insetX = min(4.0, target.width * 0.1)
        let insetY = min(4.0, target.height * 0.1)
        let x0 = target.minX + insetX
        let y0 = target.minY + insetY
        let spanX = max(1.0, target.width - 2.0 * insetX)
        let spanY = max(1.0, target.height - 2.0 * insetY)
        let expanded = occluders.map { $0.insetBy(dx: -2.0, dy: -2.0) }
        for gy in 0..<8 {
            let py = y0 + spanY * (Double(gy) / 7.0)
            for gx in 0..<8 {
                let px = x0 + spanX * (Double(gx) / 7.0)
                let pt = CGPoint(x: px, y: py)
                var covered = false
                for o in expanded {
                    if o.contains(pt) {
                        covered = true
                        break
                    }
                }
                if !covered { return false }
            }
        }
        return true
    }

    private func pollOccludedApps() {
        guard onBattery && autoHideEnabled else { return }
        guard let list = CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements], kCGNullWindowID) as? [[String: Any]] else {
            return
        }
        // Build ordered (front-to-back) list of normal layer-0 onscreen windows
        var ordered: [(pid: pid_t, alpha: Double, rect: CGRect)] = []
        ordered.reserveCapacity(list.count)
        for w in list {
            let layer = w[kCGWindowLayer as String] as? Int ?? 0
            if layer != 0 { continue }
            let alpha = w[kCGWindowAlpha as String] as? Double ?? 0.0
            if alpha < 0.01 { continue }
            guard let pidNum = w[kCGWindowOwnerPID as String] as? Int,
                  let b = w[kCGWindowBounds as String] as? [String: Any] else { continue }
            let x = (b["X"] as? NSNumber)?.doubleValue ?? 0.0
            let y = (b["Y"] as? NSNumber)?.doubleValue ?? 0.0
            let wi = (b["Width"] as? NSNumber)?.doubleValue ?? 0.0
            let hi = (b["Height"] as? NSNumber)?.doubleValue ?? 0.0
            if wi < 50.0 || hi < 50.0 { continue }
            ordered.append((pid: pid_t(pidNum), alpha: alpha, rect: CGRect(x: x, y: y, width: wi, height: hi)))
        }

        let now = Date()
        let frontPid = NSWorkspace.shared.frontmostApplication?.processIdentifier ?? 0
        var seenEligible: Set<pid_t> = []
        var activeAsserts: Set<pid_t>? = nil
        var stateChanged = false

        for app in NSWorkspace.shared.runningApplications {
            let pid = app.processIdentifier
            if pid == frontPid || app.isHidden || app.isTerminated {
                if autoHiddenApps[pid] != nil && (!app.isHidden || app.isTerminated) {
                    autoHiddenApps.removeValue(forKey: pid)
                    stateChanged = true
                }
                occludedSince.removeValue(forKey: pid)
                continue
            }
            guard isEligibleForGentleCage(app) else {
                occludedSince.removeValue(forKey: pid)
                continue
            }
            seenEligible.insert(pid)

            // Find all onscreen layer-0 windows owned by this app (empty => other Space or minimized -> skip!)
            var appWindowIndices: [Int] = []
            for idx in 0..<ordered.count {
                if ordered[idx].pid == pid {
                    appWindowIndices.append(idx)
                }
            }
            if appWindowIndices.isEmpty {
                occludedSince.removeValue(forKey: pid)
                continue
            }

            var allCovered = true
            for wIdx in appWindowIndices {
                let targetRect = ordered[wIdx].rect
                var occluders: [CGRect] = []
                for above in 0..<wIdx {
                    if ordered[above].pid != pid && ordered[above].alpha >= 0.95 {
                        occluders.append(ordered[above].rect)
                    }
                }
                if !Self.isRectFullyCovered(targetRect, by: occluders) {
                    allCovered = false
                    break
                }
            }
            if !allCovered {
                occludedSince.removeValue(forKey: pid)
                continue
            }

            // Never auto-hide apps holding active audio/video/screen/call/display-sleep assertions.
            if activeAsserts == nil {
                activeAsserts = pidsHoldingActiveMediaOrSleepAssertion()
            }
            let pids = collectSameUidDescendants(rootPid: pid)
            if let busy = activeAsserts, !pids.isDisjoint(with: busy) {
                occludedSince.removeValue(forKey: pid)
                continue
            }

            if let since = occludedSince[pid] {
                if now.timeIntervalSince(since) >= Self.kGraceOccludedHideSec {
                    if app.hide() {
                        occludedSince.removeValue(forKey: pid)
                        autoHiddenApps[pid] = app.localizedName ?? app.bundleIdentifier ?? "PID \(pid)"
                        stateChanged = true
                    }
                }
            } else {
                occludedSince[pid] = now
            }
        }

        // Prune stale tracking entries for terminated/unlisted apps
        for pid in Array(occludedSince.keys) where !seenEligible.contains(pid) {
            occludedSince.removeValue(forKey: pid)
        }
        if stateChanged {
            onStateChanged?()
        }
    }

    func restoreAll() {
        for (_, t) in pendingTimers { t.invalidate() }
        pendingTimers.removeAll()
        for (_, entry) in cagedApps {
            for pid in entry.pids {
                _ = setpriority(Self.kPrioDarwinProcess, id_t(pid), 0)
            }
        }
        cagedApps.removeAll()
        for pid in cagedWorkers.keys {
            _ = setpriority(Self.kPrioDarwinProcess, id_t(pid), 0)
        }
        cagedWorkers.removeAll()
        restoreWebKitWorkers()
    }

    private func installObservers() {
        let nc = NSWorkspace.shared.notificationCenter
        observers.append(nc.addObserver(forName: NSWorkspace.didActivateApplicationNotification, object: nil, queue: .main) { [weak self] note in
            guard let self = self else { return }
            let newApp = note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication
            let newPid = newApp?.processIdentifier ?? 0
            if (newApp?.bundleIdentifier ?? "").lowercased() == "com.apple.safari" {
                let hadWk = !self.cagedWebKitPids.isEmpty
                self.restoreWebKitWorkers()
                if hadWk { self.onStateChanged?() }
            }
            if newPid > 0 {
                self.occludedSince.removeValue(forKey: newPid)
                if self.autoHiddenApps.removeValue(forKey: newPid) != nil {
                    self.onStateChanged?()
                }
                self.uncageApp(rootPid: newPid)
            }
            let prevPid = self.lastFrontPid
            self.lastFrontPid = newPid
            if self.enabled && self.onBattery && prevPid > 0 && prevPid != newPid {
                if let prevApp = NSRunningApplication(processIdentifier: prevPid) {
                    self.scheduleCage(app: prevApp, delay: Self.kGraceBackgroundSec)
                }
            }
        })
        observers.append(nc.addObserver(forName: NSWorkspace.didHideApplicationNotification, object: nil, queue: .main) { [weak self] note in
            guard let self = self, self.enabled, self.onBattery else { return }
            if let app = note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication {
                self.scheduleCage(app: app, delay: Self.kGraceHiddenSec)
            }
        })
        observers.append(nc.addObserver(forName: NSWorkspace.didUnhideApplicationNotification, object: nil, queue: .main) { [weak self] note in
            guard let self = self else { return }
            if let app = note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication {
                let pid = app.processIdentifier
                self.occludedSince.removeValue(forKey: pid)
                if self.autoHiddenApps.removeValue(forKey: pid) != nil {
                    self.onStateChanged?()
                }
                self.uncageApp(rootPid: pid)
            }
        })
        observers.append(nc.addObserver(forName: NSWorkspace.didTerminateApplicationNotification, object: nil, queue: .main) { [weak self] note in
            guard let self = self else { return }
            if let app = note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication {
                let pid = app.processIdentifier
                self.pendingTimers.removeValue(forKey: pid)?.invalidate()
                self.occludedSince.removeValue(forKey: pid)
                let hidChanged = (self.autoHiddenApps.removeValue(forKey: pid) != nil)
                let cageChanged = (self.cagedApps.removeValue(forKey: pid) != nil)
                if hidChanged || cageChanged {
                    self.onStateChanged?()
                }
            }
        })
    }

    private func scanExistingBackgroundApps() {
        guard enabled && onBattery else { return }
        let frontPid = NSWorkspace.shared.frontmostApplication?.processIdentifier ?? 0
        lastFrontPid = frontPid
        for app in NSWorkspace.shared.runningApplications {
            guard app.processIdentifier != frontPid else { continue }
            guard isEligibleForGentleCage(app) else { continue }
            let delay = app.isHidden ? Self.kGraceHiddenSec : Self.kGraceBackgroundSec
            scheduleCage(app: app, delay: delay)
        }
    }

    private func isEligibleForGentleCage(_ app: NSRunningApplication) -> Bool {
        let pid = app.processIdentifier
        if pid <= 1 || pid == myPid || app.isTerminated { return false }
        // Only regular GUI apps (never background menu-bar daemons/agents/XPC services)
        if app.activationPolicy != .regular { return false }
        if app.isActive { return false }
        let bid = (app.bundleIdentifier ?? "").lowercased()
        let appNm = (app.localizedName ?? "").lowercased()
        // Never touch Apple system apps (Finder, Dock, Terminal, Safari already has native App Nap, etc.)
        if bid.hasPrefix("com.apple.") { return false }
        for ex in Self.excludedBundleSubstrings {
            if bid.contains(ex) || appNm.contains(ex) { return false }
        }
        for ex in customExcludeNames {
            if bid.contains(ex) || appNm.contains(ex) { return false }
        }
        return true
    }

    private func scheduleCage(app: NSRunningApplication, delay: TimeInterval) {
        guard enabled && onBattery && isEligibleForGentleCage(app) else { return }
        let pid = app.processIdentifier
        if cagedApps[pid] != nil { return }
        pendingTimers[pid]?.invalidate()
        let t = Timer(timeInterval: delay, repeats: false) { [weak self] _ in
            guard let self = self else { return }
            self.pendingTimers.removeValue(forKey: pid)
            guard self.enabled && self.onBattery else { return }
            guard let liveApp = NSRunningApplication(processIdentifier: pid),
                  self.isEligibleForGentleCage(liveApp) else { return }
            self.cageApp(liveApp)
        }
        t.tolerance = min(1.0, delay * 0.2)
        RunLoop.main.add(t, forMode: .common)
        pendingTimers[pid] = t
    }

    private func collectSameUidDescendants(rootPid: pid_t) -> Set<pid_t> {
        var result: Set<pid_t> = [rootPid]
        var queue: [pid_t] = [rootPid]
        var depth = 0
        while !queue.isEmpty && depth < 6 && result.count < 128 {
            let batch = queue
            queue.removeAll()
            depth += 1
            for parent in batch {
                let cap = 64
                var buf = [pid_t](repeating: 0, count: cap)
                let bytes = c_proc_listchildpids(parent, &buf, Int32(cap * MemoryLayout<pid_t>.size))
                if bytes <= 0 { continue }
                let cnt = min(cap, Int(bytes) / MemoryLayout<pid_t>.size)
                for i in 0..<cnt {
                    let child = buf[i]
                    if child > 1 && child != myPid && !result.contains(child) {
                        var kinfo = kinfo_proc()
                        var sz = MemoryLayout<kinfo_proc>.size
                        var mib: [Int32] = [CTL_KERN, KERN_PROC, KERN_PROC_PID, child]
                        if sysctl(&mib, 4, &kinfo, &sz, nil, 0) == 0 && kinfo.kp_eproc.e_ucred.cr_uid == myUid {
                            result.insert(child)
                            queue.append(child)
                        }
                    }
                }
            }
        }
        return result
    }

    private func pidsHoldingActiveMediaOrSleepAssertion() -> Set<pid_t> {
        var busy: Set<pid_t> = []
        var ref: Unmanaged<CFDictionary>?
        guard IOPMCopyAssertionsByProcess(&ref) == kIOReturnSuccess,
              let dict = ref?.takeRetainedValue() as? [NSNumber: [[String: Any]]] else {
            return busy
        }
        for (pidNum, assertions) in dict {
            for a in assertions {
                let typ = (a[kIOPMAssertionTypeKey as String] as? String) ?? ""
                let name = ((a[kIOPMAssertionNameKey as String] as? String) ?? "").lowercased()
                if typ == kIOPMAssertionTypePreventUserIdleDisplaySleep as String ||
                   typ == kIOPMAssertionTypeNoDisplaySleep as String ||
                   name.contains("audio") || name.contains("playback") ||
                   name.contains("video") || name.contains("screen") || name.contains("call") {
                    busy.insert(pid_t(pidNum.int32Value))
                    break
                }
            }
        }
        return busy
    }

    private func cageApp(_ app: NSRunningApplication) {
        let rootPid = app.processIdentifier
        let pids = collectSameUidDescendants(rootPid: rootPid)
        // Never gently throttle an app currently playing audio/video or presenting/calling!
        let activeAsserts = pidsHoldingActiveMediaOrSleepAssertion()
        if !pids.isDisjoint(with: activeAsserts) { return }

        var applied: Set<pid_t> = []
        for pid in pids {
            if setpriority(Self.kPrioDarwinProcess, id_t(pid), Self.kPrioDarwinBg) == 0 {
                applied.insert(pid)
            }
        }
        if !applied.isEmpty {
            let name = app.localizedName ?? app.bundleIdentifier ?? "PID \(rootPid)"
            cagedApps[rootPid] = (name: name, pids: applied)
            onStateChanged?()
        }
    }

    private func uncageApp(rootPid: pid_t) {
        pendingTimers.removeValue(forKey: rootPid)?.invalidate()
        var restored = false
        if let entry = cagedApps.removeValue(forKey: rootPid) {
            for pid in entry.pids {
                _ = setpriority(Self.kPrioDarwinProcess, id_t(pid), 0)
            }
            restored = true
        }
        // Also clear rootPid & any newly spawned helpers defensively in <1 ms.
        for pid in collectSameUidDescendants(rootPid: rootPid) {
            if cagedWorkers.removeValue(forKey: pid) != nil { restored = true }
            _ = setpriority(Self.kPrioDarwinProcess, id_t(pid), 0)
        }
        if restored {
            onStateChanged?()
        }
    }
}

func readDisplay(into t: inout Telemetry) {
    let did = CGMainDisplayID()
    if let mode = CGDisplayCopyDisplayMode(did) {
        t.displayWidth = mode.width
        t.displayHeight = mode.height
        t.displayPixelW = mode.pixelWidth
        t.displayPixelH = mode.pixelHeight
        t.displayHz = mode.refreshRate
    }
}

// MARK: - Live VCN 4.0.2 Rate & Codec Tracker (Darwin libnotify + Kernel sysctl)

final class VcnMonitor {
    private var notifyToken: Int32 = -1
    private var prevSubmits: Int = -1
    private var prevTime: Double = 0
    private(set) var history: [Double] = Array(repeating: 0.0, count: 36)
    private(set) var lastSeenMeta = VcnLiveMeta()
    private(set) var lastActiveTimestamp: Double = 0

    init() {
        var tok: Int32 = -1
        let rc = "com.ninpia.vcn.live".withCString { c_notify_register_check($0, &tok) }
        if rc == 0 {
            notifyToken = tok
        }
    }

    deinit {
        if notifyToken != -1 {
            _ = c_notify_cancel(notifyToken)
        }
    }

    private func readNotifyMeta(nowMs: UInt64) -> VcnLiveMeta? {
        guard notifyToken != -1 else { return nil }
        var raw: UInt64 = 0
        guard c_notify_get_state(notifyToken, &raw) == 0, raw != 0 else { return nil }
        let opId = raw & 0xF
        let cId  = (raw >> 4) & 0xF
        let bd   = Int((raw >> 8) & 0xF)
        let w    = Int((raw >> 12) & 0x3FFF)
        let h    = Int((raw >> 26) & 0x3FFF)
        let ticks250 = (raw >> 40) & 0xFFFFFF

        let nowTicks = (nowMs / 250) & 0xFFFFFF
        let diffTicks = (nowTicks &- ticks250) & 0xFFFFFF
        // Guard against wraparound / stale ticks
        let ageSec = diffTicks < 0x800000 ? Double(diffTicks) * 0.25 : 999.0

        var m = VcnLiveMeta()
        m.op = (opId == 2) ? "ENC" : "DEC"
        switch cId {
        case 1: m.codec = "H.264"
        case 2: m.codec = "HEVC"
        case 3: m.codec = "VP9"
        case 4: m.codec = "AV1"
        default: m.codec = "VCN"
        }
        m.bitDepth = (bd >= 10) ? 10 : 8
        m.width = w
        m.height = h
        m.ageSec = ageSec
        m.active = ageSec <= 2.75
        return m
    }

    private func readFileMeta(nowMs: UInt64) -> VcnLiveMeta? {
        let fd = open("/Users/Shared/ninpia/ctl/vcn-live", O_RDONLY | O_NOFOLLOW)
        guard fd >= 0 else { return nil }
        defer { close(fd) }
        var buf = [UInt8](repeating: 0, count: 512)
        let n = read(fd, &buf, buf.count)
        guard n > 0 else { return nil }
        guard let str = String(bytes: buf[0..<n], encoding: .utf8) else { return nil }
        let line = str.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !line.isEmpty else { return nil }
        var kv: [String: String] = [:]
        for part in line.split(separator: " ") {
            let pair = part.split(separator: "=", maxSplits: 1)
            if pair.count == 2 {
                kv[String(pair[0])] = String(pair[1])
            }
        }
        guard let ts = UInt64(kv["ts_ms"] ?? "") else { return nil }
        let ageSec = nowMs >= ts ? Double(nowMs - ts) / 1000.0 : 0.0
        var m = VcnLiveMeta()
        m.op = kv["op"] ?? "DEC"
        m.codec = kv["codec"] ?? "VCN"
        m.width = Int(kv["w"] ?? "0") ?? 0
        m.height = Int(kv["h"] ?? "0") ?? 0
        m.bitDepth = Int(kv["bd"] ?? "8") ?? 8
        m.proc = kv["proc"] ?? ""
        m.ageSec = ageSec
        m.active = ageSec <= 2.75
        return m
    }

    func update(into t: inout Telemetry) {
        let now = CFAbsoluteTimeGetCurrent()
        let nowMs = UInt64(Date().timeIntervalSince1970 * 1000.0)

        var rate: Double = 0.0
        if prevSubmits >= 0 && now > prevTime {
            let dt = now - prevTime
            let dSub = max(0, t.vcnSubmits - prevSubmits)
            if dt >= 0.2 {
                rate = Double(dSub) / dt
            }
        }
        prevSubmits = t.vcnSubmits
        prevTime = now

        // Merge Darwin notify state (sandbox-proof) & file state (includes proc name when unsandboxed)
        let nMeta = readNotifyMeta(nowMs: nowMs)
        let fMeta = readFileMeta(nowMs: nowMs)
        var chosen = VcnLiveMeta()
        if let nm = nMeta, let fm = fMeta {
            chosen = (nm.ageSec <= fm.ageSec + 0.35) ? nm : fm
            if chosen.proc.isEmpty && fm.ageSec <= nm.ageSec + 0.5 && fm.codec == chosen.codec {
                chosen.proc = fm.proc
            }
        } else if let nm = nMeta {
            chosen = nm
        } else if let fm = fMeta {
            chosen = fm
        }

        if !chosen.codec.isEmpty && chosen.ageSec < 3600 {
            lastSeenMeta = chosen
        }

        let isActive = (rate >= 0.4) || chosen.active
        if isActive {
            lastActiveTimestamp = now
        }

        t.vcnRateFps = rate
        t.vcnActive = isActive
        t.vcnMeta = chosen
        t.vcnLastMeta = lastSeenMeta

        history.append(rate)
        if history.count > 36 {
            history.removeFirst(history.count - 36)
        }
    }
}

final class StaleDriverScanner {
    private var lastScanTime: Double = 0
    private var cachedStale: [String] = []
    private var cachedGcFaultValid: Bool = false
    private var cachedGcHasFault: Bool = false
    private var cachedGcFaultHex: String = "0x0"

    func readGcFault(gfxoffState: Int, force: Bool) -> (hasFault: Bool, hex: String) {
        // Avoid waking GPU out of GFXOFF every 2s via NinpiaKMD::gcFaultStat() GfxGuard on Build <=73.
        if !force && cachedGcFaultValid && gfxoffState == 1 {
            return (cachedGcHasFault, cachedGcFaultHex)
        }
        if let gcStat = sysctlString("debug.ninpia_gcfault_stat"),
           let fHex = extractHexAfter(gcStat, prefix: "STATUS ") {
            let stripped = fHex.lowercased().hasPrefix("0x") ? String(fHex.dropFirst(2)) : fHex
            if let cleanVal = UInt64(stripped, radix: 16) {
                cachedGcHasFault = (cleanVal != 0)
                cachedGcFaultHex = cleanVal == 0 ? "0x0" : fHex
            } else {
                cachedGcHasFault = true
                cachedGcFaultHex = fHex
            }
            cachedGcFaultValid = true
        }
        return (cachedGcHasFault, cachedGcFaultHex)
    }

    func scan(force: Bool) -> [String] {
        // Never spawn pgrep+lsof fork storms in background on idle/Battery:
        // run once on initial launch, and thereafter only when the user opens the menu (force=true).
        if !force && lastScanTime > 0 {
            return cachedStale
        }
        lastScanTime = Date().timeIntervalSinceReferenceDate
        let targets = ["com.apple.WebKit.GPU", "VTDecoderXPCService", "VTEncoderXPCService", "iconservicesagent"]
        var found: [String] = []
        for name in targets {
            let pg = Process()
            pg.executableURL = URL(fileURLWithPath: "/usr/bin/pgrep")
            pg.arguments = ["-x", name]
            let pipe = Pipe()
            pg.standardOutput = pipe
            pg.standardError = FileHandle.nullDevice
            guard (try? pg.run()) != nil else { continue }
            let data = pipe.fileHandleForReading.readDataToEndOfFile()
            pg.waitUntilExit()
            guard let out = String(data: data, encoding: .utf8) else { continue }
            let pids = out.split(whereSeparator: { $0.isNewline }).map(String.init)
            for pid in pids {
                let ls = Process()
                ls.executableURL = URL(fileURLWithPath: "/usr/sbin/lsof")
                ls.arguments = ["-F", "n", "-p", pid]
                let lpipe = Pipe()
                ls.standardOutput = lpipe
                ls.standardError = FileHandle.nullDevice
                guard (try? ls.run()) != nil else { continue }
                let ldata = lpipe.fileHandleForReading.readDataToEndOfFile()
                ls.waitUntilExit()
                if let lout = String(data: ldata, encoding: .utf8),
                   lout.contains("NinpiaMTLDriver.bundle.old.") {
                    let shortName = name == "com.apple.WebKit.GPU" ? "Safari解码" :
                                    name == "iconservicesagent" ? "系统图标服务" : name
                    if !found.contains(shortName) {
                        found.append(shortName)
                    }
                }
            }
        }
        cachedStale = found
        return found
    }
}

struct HealthCheckItem {
    enum Level: Int { case ok = 0, warn = 1, error = 2 }
    var level: Level
    var text: String
}

struct HealthReport {
    var items: [HealthCheckItem]
    var worstLevel: HealthCheckItem.Level
    var issueCount: Int
    var summary: String
}

func evaluateHealth(_ t: Telemetry, inWakeGrace: Bool = false, inPowerSwitchGrace: Bool = false) -> HealthReport {
    var items: [HealthCheckItem] = []

    // 1. Metal driver + stale process consistency
    let modeLabel = t.metalIsNative
        ? (t.metalWsNative ? "NinpiaMTLDriver 全原生（零 Vulkan）" : "NinpiaMTLDriver（App 模式）")
        : "NinpiaMTLDriver 未就绪"
    if !t.metalIsNative {
        items.append(HealthCheckItem(level: .error, text: "🔴 Metal 驱动：未检测到 /Library/GPUBundles/NinpiaMTLDriver.bundle"))
    } else if !t.staleDriverProcs.isEmpty {
        let who = t.staleDriverProcs.joined(separator: "、")
        items.append(HealthCheckItem(level: .warn, text: "🟡 Metal 驱动：\(modeLabel) · \(who) 仍挂载旧版（点下方一键修复）"))
    } else {
        items.append(HealthCheckItem(level: .ok, text: "🟢 Metal 驱动：\(modeLabel) · 全部进程版本一致"))
    }

    // 2. VCN 4.0.2 VideoToolbox HW Decode/Encode
    if t.vcnUp == 0 && inWakeGrace {
        items.append(HealthCheckItem(level: .ok, text: "🟢 视频硬解 (VCN)：唤醒恢复中…"))
    } else if t.vcnUp == 0 {
        items.append(HealthCheckItem(level: .error, text: "🔴 视频硬解 (VCN)：硬件引擎未拉起（点下方一键修复）"))
    } else if !t.vcnBundleInstalled || !t.vcnAv1BundleInstalled {
        items.append(HealthCheckItem(level: .error, text: "🔴 视频硬解 (VCN)：插件包缺失（NinpiaVADriver/NinpiaAV1）"))
    } else if t.vcnVaOff {
        items.append(HealthCheckItem(level: .warn, text: "🟡 视频硬解 (VCN)：已手动暂停（当前为软解）"))
    } else if t.vcnStuck > 0 || t.mmvmHasFault {
        items.append(HealthCheckItem(level: .error, text: "🔴 视频硬解 (VCN)：异常卡死=\(t.vcnStuck) MMHUB=\(t.mmvmFaultHex)"))
    } else if t.vcnHevcBoardId == 0 || t.vcnAv1Cap == 0 {
        items.append(HealthCheckItem(level: .warn, text: "🟡 视频硬解 (VCN)：HEVC/AV1 能力开关未完全开启（点下方一键修复）"))
    } else {
        items.append(HealthCheckItem(level: .ok, text: "🟢 视频硬解 (VCN)：H.264 / HEVC / AV1 硬解编就绪"))
    }

    // 3. DCN 3.1.4 Hardware Zero-Copy
    if !t.zcSupported {
        items.append(HealthCheckItem(level: .warn, text: "🟡 零拷贝送显 (DCN)：内核未上报支持"))
    } else if t.zcFaults > 0 {
        items.append(HealthCheckItem(level: .error, text: "🔴 零拷贝送显 (DCN)：检测到 \(t.zcFaults) 次页表异常，已回退 SSE"))
    } else if t.zcEnabled == 0 && (t.bootCanaryPending || inWakeGrace) {
        items.append(HealthCheckItem(level: .ok, text: "🟢 零拷贝送显 (DCN)：\(inWakeGrace ? "唤醒恢复中" : "开机初始化中")（稍后自动开启）"))
    } else if t.zcEnabled == 0 {
        items.append(HealthCheckItem(level: .warn, text: "🟡 零拷贝送显 (DCN)：当前已关闭（可点一键修复重新开启）"))
    } else {
        items.append(HealthCheckItem(level: .ok, text: "🟢 零拷贝送显 (DCN)：VMID15 硬件直扫正常（\(t.zcFlipUs) µs · 0 故障）"))
    }

    // 4. GPU Kernel Stability
    if t.hangKills > 0 || t.gcHasFault || t.vmNoMem > 0 || t.vmNoRes > 0 {
        var parts: [String] = []
        if t.hangKills > 0 { parts.append("队列恢复 \(t.hangKills)") }
        if t.gcHasFault { parts.append("VM Fault \(t.gcFaultHex)") }
        let vmErrs = t.vmNoMem + t.vmNoRes
        if vmErrs > 0 { parts.append("显存不足 \(vmErrs)") }
        items.append(HealthCheckItem(level: .error, text: "🔴 GPU 内核稳定：\(parts.joined(separator: " · "))"))
    } else {
        items.append(HealthCheckItem(level: .ok, text: "🟢 GPU 内核稳定：0 卡死 · 0 VM Fault · 显存页表健康"))
    }

    // 5. Sleep (NinpiaS0ix)
    let curSleepMode = ControlBridge.read("sleep-mode") ?? "s0i3"
    if t.bootCanaryPending && (t.s0ixReady == 0 || (curSleepMode == "s0i3" && t.dcnS0i3Mask != 127)) {
        items.append(HealthCheckItem(level: .ok, text: "🟢 深度睡眠 (S0i3)：开机 90s 保护期（稍后自动武装）"))
    } else if t.s0ixReady == 0 {
        items.append(HealthCheckItem(level: .warn, text: "🟡 深度睡眠 (S0i3)：NinpiaS0ix 未就绪"))
    } else if curSleepMode == "s0i3" && t.dcnS0i3Mask != 127 {
        items.append(HealthCheckItem(level: .warn, text: "🟡 深度睡眠 (S0i3)：dcn_s0i3=\(t.dcnS0i3Mask)（应为 127）"))
    } else {
        items.append(HealthCheckItem(level: .ok, text: "🟢 深度睡眠 (S0i3)：就绪（累计 \(t.s0ixSleeps) 次）"))
    }

    // 6. Wi-Fi & AirDrop
    let awdlMode = ControlBridge.read("awdl") ?? "auto"
    if !t.wifiUp && inWakeGrace {
        items.append(HealthCheckItem(level: .ok, text: "🟢 网络与隔空投送：唤醒重连 Wi-Fi 中…"))
    } else if !t.wifiUp {
        items.append(HealthCheckItem(level: .warn, text: "🟡 网络与隔空投送：Wi-Fi (en0) 未开启"))
    } else if !t.awdlUp && awdlMode == "auto" && !t.battExternal {
        items.append(HealthCheckItem(level: .ok, text: "🟢 网络与隔空投送：Wi-Fi 正常 · AirDrop 电池省电待机（插电自动恢复）"))
    } else if !t.awdlUp && awdlMode != "off" && (inWakeGrace || inPowerSwitchGrace) {
        items.append(HealthCheckItem(level: .ok, text: "🟢 网络与隔空投送：Wi-Fi 正常 · AirDrop 恢复中…"))
    } else if !t.awdlUp && awdlMode != "off" {
        items.append(HealthCheckItem(level: .warn, text: "🟡 网络与隔空投送：Wi-Fi 正常 · AirDrop (awdl0) 未激活"))
    } else {
        let airTag = t.awdlUp ? "AirDrop 就绪" : "AirDrop 已按设置关闭"
        items.append(HealthCheckItem(level: .ok, text: "🟢 网络与隔空投送：Wi-Fi 正常 · \(airTag)"))
    }

    var worst = HealthCheckItem.Level.ok
    var issues = 0
    for it in items {
        if it.level != .ok { issues += 1 }
        if it.level.rawValue > worst.rawValue { worst = it.level }
    }
    let summary: String
    switch worst {
    case .ok:
        summary = "🟢 系统驱动体检：全部正常（6/6 绿灯）"
    case .warn:
        summary = "🟡 系统驱动体检：发现 \(issues) 项提示（点此查看 / 一键修复）"
    case .error:
        summary = "🔴 系统驱动体检：发现 \(issues) 项异常（点此查看 / 一键修复）"
    }
    return HealthReport(items: items, worstLevel: worst, issueCount: issues, summary: summary)
}

func collectTelemetry(vcnMonitor: VcnMonitor, staleScanner: StaleDriverScanner, forceStaleScan: Bool, detailed: Bool = true, previous: Telemetry? = nil, minBattEpoch: Int64 = 0) -> Telemetry {
    var t = previous ?? Telemetry()
    t.pmState = sysctlInt("debug.ninpia_pm_state") ?? 0
    t.socketMw = sysctlInt("debug.ninpia_pm_socket_mw") ?? 0
    t.apuMw = sysctlInt("debug.ninpia_pm_apu_mw") ?? 0
    t.gfxClk = sysctlInt("debug.ninpia_pm_gfxclk") ?? 0
    t.gfxTempC = Double(sysctlInt("debug.ninpia_pm_gfx_temp") ?? 0) / 100.0
    t.socTempC = Double(sysctlInt("debug.ninpia_pm_soc_temp") ?? 0) / 100.0
    readBattery(into: &t, minBattEpoch: minBattEpoch)

    // Fast path when menu & VCN HUD are closed: skip ~35 menu-only sysctls/IOKit/display calls
    // so NinpiaBar costs near-zero CPU/wakeups while keeping menu bar power/temp/VCN badge accurate.
    if !detailed && previous != nil {
        t.vcnUp = sysctlInt("debug.ninpia_vcn") ?? t.vcnUp
        if let vcnStat = sysctlString("debug.ninpia_vcn_stat") {
            t.vcnSubmits = extractIntAfter(vcnStat, prefix: "submits=")
                ?? extractIntAfter(vcnStat, prefix: "submits ") ?? 0
            t.vcnStuck = extractIntAfter(vcnStat, prefix: "stuck=")
                ?? extractIntAfter(vcnStat, prefix: "stuck ") ?? 0
        }
        vcnMonitor.update(into: &t)
        if let hangStat = sysctlString("debug.ninpia_hang_stat"),
           let k = extractIntAfter(hangStat, prefix: "kills=") {
            t.hangKills = k
        }
        return t
    }

    t.socketMwAvg = sysctlInt("debug.ninpia_pm_sock_avg_mw") ?? t.socketMw
    t.coreMwAvg = sysctlInt("debug.ninpia_pm_core_mw") ?? 0
    t.socMw = sysctlInt("debug.ninpia_pm_soc_mw") ?? 0
    t.gfxBusy = sysctlInt("debug.ninpia_pm_busy") ?? 0
    t.pmMode = sysctlInt("debug.ninpia_pm_mode") ?? 0
    t.pmGfxMax = sysctlInt("debug.ninpia_pm_gfx_max") ?? 0
    t.pmErrors = sysctlInt("debug.ninpia_pm_errors") ?? 0
    if let hangStat = sysctlString("debug.ninpia_hang_stat"),
       let k = extractIntAfter(hangStat, prefix: "kills=") {
        t.hangKills = k
    } else {
        t.hangKills = 0
    }
    t.gfxoffEnabled = sysctlInt("debug.ninpia_pm_gfxoff") ?? 0
    t.gfxoffState = sysctlInt("debug.ninpia_pm_gfxoff_state") ?? 0
    let gcFault = staleScanner.readGcFault(gfxoffState: t.gfxoffState, force: forceStaleScan)
    t.gcHasFault = gcFault.hasFault
    t.gcFaultHex = gcFault.hex
    if let vmDiag = sysctlString("debug.ninpia_vm_diag") {
        t.vmNoMem = extractIntAfter(vmDiag, prefix: "bo_nomem=") ?? 0
        t.vmNoRes = extractIntAfter(vmDiag, prefix: "bo_nores=") ?? 0
        t.vmWiredMb = extractIntAfter(vmDiag, prefix: "wired_mb=") ?? 0
        t.vmUmaMb = extractIntAfter(vmDiag, prefix: "uma_mb=") ?? 0
    }
    t.gfxAllows = sysctlInt("debug.ninpia_pm_gfx_allows") ?? 0
    t.gfxWakes = sysctlInt("debug.ninpia_pm_gfx_wakes") ?? 0
    t.cgState = sysctlInt("debug.ninpia_pm_cg") ?? sysctlInt("debug.ninpia_pm_cg_state") ?? 0
    t.iopOk = sysctlInt("debug.ninpia_disp_iop_ok") ?? 0

    if let zc = sysctlInt("debug.ninpia_fb_zerocopy") {
        t.zcSupported = true
        t.zcEnabled = zc
        t.zcFlips = sysctlInt("debug.ninpia_fb_zc_flips") ?? 0
        t.zcFaults = sysctlInt("debug.ninpia_fb_zc_faults") ?? 0
        t.zcFlipUs = sysctlInt("debug.ninpia_fb_zc_flip_us") ?? 0
    }
    if let drrStat = sysctlString("debug.ninpia_fb_drr_stat") {
        t.drrSupported = true
        t.drrEnabled = extractIntAfter(drrStat, prefix: "en=") ?? 0
        let modeMhz = extractIntAfter(drrStat, prefix: "mode_mhz=") ?? 120000
        let effMhz = extractIntAfter(drrStat, prefix: "eff_mhz=") ?? modeMhz
        t.drrModeHz = max(1, (modeMhz + 500) / 1000)
        t.drrEffHz = max(1, (effMhz + 500) / 1000)
        t.drrIdleHz = extractIntAfter(drrStat, prefix: "idle_hz=") ?? 48
        t.drrIdleMs = extractIntAfter(drrStat, prefix: "idle_ms=") ?? 400
        t.drrVmin = extractIntAfter(drrStat, prefix: "vmin=") ?? 1889
        if let vrRange = drrStat.range(of: "vbl_relax=") {
            let tail = String(drrStat[vrRange.upperBound...])
            let parts = tail.split(separator: " ").first.map(String.init) ?? ""
            if parts.contains("/1(") { t.vblRelaxActive = 1 } else { t.vblRelaxActive = 0 }
            if let lParen = parts.firstIndex(of: "("), let slash = parts[lParen...].firstIndex(of: "/") {
                t.vblRelaxEnters = Int(parts[parts.index(after: lParen)..<slash]) ?? 0
            }
        }
        if let dr = extractIntAfter(drrStat, prefix: "drops=") {
            t.drrDrops = dr
            t.drrHasDrops = true
        } else {
            t.drrHasDrops = false
        }
        t.drrSnaps = extractIntAfter(drrStat, prefix: "snaps=") ?? 0
        if t.zcFlips == 0, let zcCnt = extractIntAfter(drrStat, prefix: "zc=") {
            t.zcFlips = zcCnt
        }
        if t.zcFlipUs == 0, let lus = extractIntAfter(drrStat, prefix: "last_us=") {
            t.zcFlipUs = lus
        }
        if t.zcFaults == 0, let flt = extractIntAfter(drrStat, prefix: "flt=") {
            t.zcFaults = flt
        }
        if let sclRange = drrStat.range(of: "scl=") {
            let tail = String(drrStat[sclRange.upperBound...])
            let tok = tail.split(separator: " ").first.map(String.init) ?? ""
            t.dsclActive = tok.hasPrefix("1(") ? 1 : 0
            if let lPar = tok.firstIndex(of: "("),
               let xIdx = tok[lPar...].firstIndex(of: "x"),
               let rPar = tok[xIdx...].firstIndex(of: ")") {
                t.dsclWidth = Int(tok[tok.index(after: lPar)..<xIdx]) ?? 0
                t.dsclHeight = Int(tok[tok.index(after: xIdx)..<rPar]) ?? 0
            }
        }
    }
    if let gammaStat = sysctlString("debug.ninpia_fb_gamma_stat") {
        t.gammaSupported = true
        t.gammaEnabled = extractIntAfter(gammaStat, prefix: "en=") ?? 0
        if let ovHex = extractHexAfter(gammaStat, prefix: "rgb_ov=") {
            let stripped = ovHex.lowercased().hasPrefix("0x") ? String(ovHex.dropFirst(2)) : ovHex
            let ovVal = UInt64(stripped, radix: 16) ?? 0
            t.gammaActive = (ovVal != 0) ? 1 : (extractIntAfter(gammaStat, prefix: "active=") ?? 0)
            t.gammaBypass = (ovVal != 0) ? 0 : (extractIntAfter(gammaStat, prefix: "bypass=") ?? 1)
        } else {
            t.gammaActive = extractIntAfter(gammaStat, prefix: "active=") ?? 0
            t.gammaBypass = extractIntAfter(gammaStat, prefix: "bypass=") ?? 1
        }
        if let app = extractIntAfter(gammaStat, prefix: "applies=") {
            t.gammaApplies = app
            t.gammaHasApplies = true
        } else {
            t.gammaHasApplies = false
        }
    }
    if let cscStat = sysctlString("debug.ninpia_fb_csc_stat") {
        t.cscSupported = true
        t.cscPreset = extractIntAfter(cscStat, prefix: "preset=") ?? 0
        t.cscActive = extractIntAfter(cscStat, prefix: "active=") ?? 0
    }
    if let psrStat = sysctlString("debug.ninpia_fb_psr_stat") {
        t.psrSupported = true
        t.psrEnabled = extractIntAfter(psrStat, prefix: "en=") ?? 0
        t.psrActive = extractIntAfter(psrStat, prefix: "active=") ?? 0
        t.psrTripped = extractIntAfter(psrStat, prefix: "tripped=") ?? 0
        t.psrEnters = extractIntAfter(psrStat, prefix: "enters=") ?? 0
        t.psrFails = extractIntAfter(psrStat, prefix: "fails=") ?? 0
    }

    t.vcnUp = sysctlInt("debug.ninpia_vcn") ?? 0
    t.vcnHevcBoardId = sysctlInt("debug.ninpia_hevc_boardid") ?? 0
    t.vcnAv1Cap = sysctlInt("debug.ninpia_av1_cap") ?? 0
    let fm = FileManager.default
    t.vcnBundleInstalled = fm.fileExists(atPath: "/Library/GPUBundles/NinpiaVADriver.bundle")
    t.vcnAv1BundleInstalled = fm.fileExists(atPath: "/Library/Video/Plug-Ins/NinpiaAV1VideoDecoder.bundle")
    t.vcnVaOff = fm.fileExists(atPath: "/Library/GPUBundles/ninpiava-off")
    t.vcnNoEnc = fm.fileExists(atPath: "/Library/GPUBundles/ninpiava-no-enc")
    if let dst = try? fm.destinationOfSymbolicLink(atPath: "/Library/GPUBundles/NinpiaMTLDriver.bundle") {
        t.metalIsNative = dst.contains("/NinpiaGPU/NinpiaMTLDriver.bundle")
    } else {
        t.metalIsNative = fm.fileExists(atPath: "/Library/GPUBundles/NinpiaMTLDriver.bundle")
    }
    t.metalWsNative = t.metalIsNative && (fm.fileExists(atPath: "/Users/Shared/ninpia/boot-m2") || t.iopOk > 0)
    t.dcnS0i3Mask = sysctlInt("debug.ninpia_pm_dcn_s0i3") ?? 0
    t.staleDriverProcs = staleScanner.scan(force: forceStaleScan)

    t.mmvmHasFault = false
    t.mmvmFaultHex = "0x0"
    if let vcnStat = sysctlString("debug.ninpia_vcn_stat") {
        t.vcnSubmits = extractIntAfter(vcnStat, prefix: "submits=")
            ?? extractIntAfter(vcnStat, prefix: "submits ") ?? 0
        t.vcnStuck = extractIntAfter(vcnStat, prefix: "stuck=")
            ?? extractIntAfter(vcnStat, prefix: "stuck ") ?? 0
        t.vcnLostFences = extractIntAfter(vcnStat, prefix: "lost fences ") ?? 0
        t.vcnLongestPendingMs = extractIntAfter(vcnStat, prefix: "longest pending ") ?? 0
        if let fHex = extractHexAfter(vcnStat, prefix: "mm_fault=") {
            let stripped = fHex.lowercased().hasPrefix("0x") ? String(fHex.dropFirst(2)) : fHex
            if let cleanVal = UInt64(stripped, radix: 16) {
                t.mmvmHasFault = (cleanVal != 0)
                t.mmvmFaultHex = cleanVal == 0 ? "0x0" : fHex
            } else {
                t.mmvmHasFault = true
                t.mmvmFaultHex = fHex
            }
        }
    }
    vcnMonitor.update(into: &t)

    t.s0ixReady = sysctlInt("debug.ninpia_s0ix_ready") ?? 0
    t.s0i3Status = sysctlInt("debug.ninpia_s0ix_s0i3_status") ?? 0
    t.s0i3LastUs = sysctlInt("debug.ninpia_s0ix_s0i3_last_us") ?? 0
    t.s0ixSleeps = sysctlInt("debug.ninpia_s0ix_sleeps") ?? 0
    t.bootCanaryPending = fm.fileExists(atPath: "/var/db/ninpiaboot.pending")

    t.cppcSupported = sysctlInt("debug.ninpia_cppc_supported") ?? 0
    t.cppcEnabled = sysctlInt("debug.ninpia_cppc_enable") ?? 0
    t.cppcEpp = sysctlInt("debug.ninpia_cppc_epp") ?? -1
    t.cppcBoost = sysctlInt("debug.ninpia_cppc_boost") ?? 1
    /* NOTE: Never poll debug.ninpia_cppc_stat here — it issues all-core cli IPIs
     * (mp_rendezvous_no_intrs) and stalls keyboard/HID interrupts. */
    if let cm = sysctlInt("debug.ninpia_s0ix_clpc") {
        t.clpcAvailable = true
        t.clpcMode = cm
        t.clpcAc = sysctlInt("debug.ninpia_s0ix_clpc_ac") ?? 1
        if let st = sysctlString("debug.ninpia_s0ix_clpc_stat") {
            t.clpcMaxCbNs = extractIntAfter(st, prefix: "max_cb_ns=") ?? 0
            t.clpcWrites = extractIntAfter(st, prefix: "wr=") ?? 0
            t.chooseGolden = extractIntAfter(st, prefix: "golden=") ?? 0
            t.ecorePack = extractIntAfter(st, prefix: "ecorepack=") ?? 0
        }
    }
    if let ch = sysctlInt("debug.ninpia_s0ix_choose_cpu") {
        t.chooseCpuAvailable = true
        t.chooseCpuMode = ch
    }
    if let ec = sysctlInt("debug.ninpia_s0ix_ecore_cnt") {
        t.ecoreAvailable = true
        t.ecoreCnt = ec
    }
    if let ist = sysctlString("debug.ninpia_s0ix_idle_stat") {
        t.idleC3Pct = extractIntAfter(ist, prefix: "c3_pct=") ?? 0
        t.idleC3Adapt = extractIntAfter(ist, prefix: "adapt=") ?? 0
    }

    t.wifiUp = isInterfaceUp("en0")
    t.awdlUp = isInterfaceUp("awdl0")
    readDisplay(into: &t)
    return t
}

// MARK: - Refresh Rate Switcher (CoreGraphics, preserves exact current HiDPI resolution on any display!)

struct ExtDisplayRefreshInfo {
    let displayID: CGDirectDisplayID
    let label: String
    let currentHz: Double
    let rates: [Double]
}

func setDisplayRefreshRate(displayID: CGDirectDisplayID, targetHz: Double) -> Bool {
    guard let cur = CGDisplayCopyDisplayMode(displayID) else { return false }
    let opts: CFDictionary = [kCGDisplayShowDuplicateLowResolutionModes as String: kCFBooleanTrue!] as CFDictionary
    guard let modes = CGDisplayCopyAllDisplayModes(displayID, opts) as? [CGDisplayMode] else { return false }

    var best: CGDisplayMode?
    var bestDiff = Double.greatestFiniteMagnitude
    for m in modes {
        if m.width == cur.width && m.height == cur.height &&
           m.pixelWidth == cur.pixelWidth && m.pixelHeight == cur.pixelHeight {
            let diff = abs(m.refreshRate - targetHz)
            if diff < bestDiff && diff < 2.0 {
                bestDiff = diff
                best = m
            }
        }
    }
    guard let chosen = best else { return false }
    var config: CGDisplayConfigRef?
    guard CGBeginDisplayConfiguration(&config) == .success, let cfg = config else { return false }
    guard CGConfigureDisplayWithDisplayMode(cfg, displayID, chosen, nil) == .success else {
        CGCancelDisplayConfiguration(cfg)
        return false
    }
    if CGCompleteDisplayConfiguration(cfg, .permanently) != .success {
        CGCancelDisplayConfiguration(cfg)
        return false
    }
    return true
}

func setRefreshRate(targetHz: Double) -> Bool {
    return setDisplayRefreshRate(displayID: CGMainDisplayID(), targetHz: targetHz)
}

func listExternalDisplayRefreshInfo() -> [ExtDisplayRefreshInfo] {
    var ids = [CGDirectDisplayID](repeating: 0, count: 8)
    var count: UInt32 = 0
    guard CGGetActiveDisplayList(8, &ids, &count) == .success, count > 1 else { return [] }
    let mainID = CGMainDisplayID()
    let opts: CFDictionary = [kCGDisplayShowDuplicateLowResolutionModes as String: kCFBooleanTrue!] as CFDictionary
    var out: [ExtDisplayRefreshInfo] = []
    var extIdx = 0
    for i in 0..<Int(count) {
        let did = ids[i]
        if did == mainID { continue }
        extIdx += 1
        guard let cur = CGDisplayCopyDisplayMode(did),
              let modes = CGDisplayCopyAllDisplayModes(did, opts) as? [CGDisplayMode] else { continue }
        var uniqueHz: [Double] = []
        for m in modes {
            if m.width == cur.width && m.height == cur.height &&
               m.pixelWidth == cur.pixelWidth && m.pixelHeight == cur.pixelHeight &&
               m.refreshRate > 1.0 {
                if !uniqueHz.contains(where: { abs($0 - m.refreshRate) < 1.5 }) {
                    uniqueHz.append(m.refreshRate)
                }
            }
        }
        uniqueHz.sort(by: >)
        let label = "外接屏 #\(extIdx) (\(cur.width)×\(cur.height))"
        out.append(ExtDisplayRefreshInfo(displayID: did, label: label, currentHz: cur.refreshRate, rates: uniqueHz))
    }
    return out
}

// MARK: - Root Control Bridge (/Users/Shared/ninpia/ctl/)

enum ControlBridge {
    static let ctlDir = "/Users/Shared/ninpia/ctl"

    static func write(_ file: String, _ content: String) {
        let path = "\(ctlDir)/\(file)"
        try? FileManager.default.createDirectory(atPath: ctlDir, withIntermediateDirectories: true)
        try? (content + "\n").write(toFile: path, atomically: true, encoding: .utf8)
    }

    static func read(_ file: String) -> String? {
        let path = "\(ctlDir)/\(file)"
        return (try? String(contentsOfFile: path, encoding: .utf8))?.trimmingCharacters(in: .whitespacesAndNewlines)
    }
}

// MARK: - Real-time Sparkline View for VCN Floating HUD

final class VcnSparklineView: NSView {
    private var samples: [Double] = Array(repeating: 0, count: 36)
    private var accentColor: NSColor = .systemGreen

    func update(samples: [Double], isEncode: Bool, isActive: Bool) {
        self.samples = samples
        if !isActive {
            self.accentColor = .secondaryLabelColor
        } else {
            self.accentColor = isEncode ? .systemPurple : .systemGreen
        }
        needsDisplay = true
    }

    override func draw(_ dirtyRect: NSRect) {
        super.draw(dirtyRect)
        let b = bounds.insetBy(dx: 1, dy: 2)
        guard b.width > 8, b.height > 8 else { return }

        // Subtle rounded background box
        let bg = NSBezierPath(roundedRect: b, xRadius: 6, yRadius: 6)
        NSColor.labelColor.withAlphaComponent(0.055).setFill()
        bg.fill()

        // Horizontal reference lines (50% and 100%)
        let grid = NSBezierPath()
        grid.move(to: NSPoint(x: b.minX + 4, y: b.midY))
        grid.line(to: NSPoint(x: b.maxX - 4, y: b.midY))
        grid.lineWidth = 0.5
        NSColor.separatorColor.withAlphaComponent(0.45).setStroke()
        grid.stroke()

        let rawMax = samples.max() ?? 0
        let ceilVal: Double
        if rawMax <= 30 { ceilVal = 30 }
        else if rawMax <= 60 { ceilVal = 60 }
        else if rawMax <= 120 { ceilVal = 120 }
        else if rawMax <= 240 { ceilVal = 240 }
        else { ceilVal = ceil(rawMax / 60.0) * 60.0 }

        // Ceiling label in top-right
        let ceilStr = String(format: "%.0f f/s", ceilVal) as NSString
        let attrs: [NSAttributedString.Key: Any] = [
            .font: NSFont.monospacedDigitSystemFont(ofSize: 9, weight: .regular),
            .foregroundColor: NSColor.tertiaryLabelColor,
        ]
        let sz = ceilStr.size(withAttributes: attrs)
        ceilStr.draw(at: NSPoint(x: b.maxX - sz.width - 5, y: b.maxY - sz.height - 2), withAttributes: attrs)

        guard samples.count >= 2 else { return }
        let padX: CGFloat = 5
        let padY: CGFloat = 4
        let plotW = b.width - padX * 2
        let plotH = b.height - padY * 2
        let stepX = plotW / CGFloat(samples.count - 1)

        let linePath = NSBezierPath()
        let fillPath = NSBezierPath()

        for (i, val) in samples.enumerated() {
            let x = b.minX + padX + CGFloat(i) * stepX
            let norm = min(1.0, max(0.0, val / ceilVal))
            let y = b.minY + padY + CGFloat(norm) * plotH
            let pt = NSPoint(x: x, y: y)
            if i == 0 {
                linePath.move(to: pt)
                fillPath.move(to: NSPoint(x: x, y: b.minY + padY))
                fillPath.line(to: pt)
            } else {
                linePath.line(to: pt)
                fillPath.line(to: pt)
            }
            if i == samples.count - 1 {
                fillPath.line(to: NSPoint(x: x, y: b.minY + padY))
                fillPath.close()
            }
        }

        accentColor.withAlphaComponent(0.20).setFill()
        fillPath.fill()

        accentColor.withAlphaComponent(0.92).setStroke()
        linePath.lineWidth = 1.6
        linePath.lineJoinStyle = .round
        linePath.lineCapStyle = .round
        linePath.stroke()
    }
}

// MARK: - Always-On-Top Floating VCN 4.0.2 Hardware Monitor HUD

final class VcnHudController: NSObject, NSWindowDelegate {
    private let panel: NSPanel
    private let statusPill = NSTextField(labelWithString: "⚪ 待机")
    private let fpsLabel = NSTextField(labelWithString: "0.0 f/s")
    private let streamLabel = NSTextField(labelWithString: "等待硬件视频流…")
    private let sparkline = VcnSparklineView(frame: .zero)
    private let statsLine1 = NSTextField(labelWithString: "")
    private let statsLine2 = NSTextField(labelWithString: "")
    var onVisibilityChanged: ((Bool) -> Void)?

    var isVisible: Bool { panel.isVisible }

    override init() {
        let rect = NSRect(x: 0, y: 0, width: 320, height: 158)
        let p = NSPanel(
            contentRect: rect,
            styleMask: [.nonactivatingPanel, .borderless],
            backing: .buffered,
            defer: false
        )
        p.level = .floating
        p.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary]
        p.isOpaque = false
        p.backgroundColor = .clear
        p.hasShadow = true
        p.isMovableByWindowBackground = true
        p.hidesOnDeactivate = false
        self.panel = p
        super.init()
        p.delegate = self
        setupUI()
        restorePosition()
    }

    private func setupUI() {
        let vfx = NSVisualEffectView(frame: panel.contentView!.bounds)
        vfx.autoresizingMask = [.width, .height]
        vfx.material = .hudWindow
        vfx.blendingMode = .behindWindow
        vfx.state = .active
        vfx.wantsLayer = true
        vfx.layer?.cornerRadius = 14
        vfx.layer?.masksToBounds = true
        vfx.layer?.borderWidth = 0.75
        vfx.layer?.borderColor = NSColor.separatorColor.withAlphaComponent(0.55).cgColor
        panel.contentView = vfx

        let title = NSTextField(labelWithString: "VCN 4.0.2 硬解观察")
        title.font = NSFont.systemFont(ofSize: 12, weight: .semibold)
        title.textColor = .labelColor

        statusPill.font = NSFont.systemFont(ofSize: 11, weight: .semibold)
        statusPill.alignment = .right

        let closeBtn = NSButton(title: "✕", target: self, action: #selector(hideHud))
        closeBtn.isBordered = false
        closeBtn.font = NSFont.systemFont(ofSize: 11.5, weight: .medium)
        closeBtn.contentTintColor = .secondaryLabelColor
        closeBtn.setContentHuggingPriority(.required, for: .horizontal)

        let topRow = NSStackView(views: [title, statusPill, closeBtn])
        topRow.orientation = .horizontal
        topRow.alignment = .centerY
        topRow.spacing = 6

        fpsLabel.font = NSFont.monospacedDigitSystemFont(ofSize: 22, weight: .bold)
        fpsLabel.textColor = .labelColor
        fpsLabel.setContentHuggingPriority(.required, for: .horizontal)

        streamLabel.font = NSFont.monospacedDigitSystemFont(ofSize: 11.5, weight: .medium)
        streamLabel.textColor = .secondaryLabelColor
        streamLabel.lineBreakMode = .byTruncatingTail
        streamLabel.alignment = .right

        let midRow = NSStackView(views: [fpsLabel, streamLabel])
        midRow.orientation = .horizontal
        midRow.alignment = .firstBaseline
        midRow.spacing = 8

        sparkline.translatesAutoresizingMaskIntoConstraints = false
        sparkline.heightAnchor.constraint(equalToConstant: 46).isActive = true

        statsLine1.font = NSFont.monospacedDigitSystemFont(ofSize: 10.5, weight: .regular)
        statsLine1.textColor = .secondaryLabelColor
        statsLine1.lineBreakMode = .byTruncatingTail

        statsLine2.font = NSFont.monospacedDigitSystemFont(ofSize: 10.5, weight: .regular)
        statsLine2.textColor = .secondaryLabelColor
        statsLine2.lineBreakMode = .byTruncatingTail

        let stack = NSStackView(views: [topRow, midRow, sparkline, statsLine1, statsLine2])
        stack.orientation = .vertical
        stack.alignment = .leading
        stack.spacing = 5
        stack.translatesAutoresizingMaskIntoConstraints = false
        vfx.addSubview(stack)

        NSLayoutConstraint.activate([
            stack.leadingAnchor.constraint(equalTo: vfx.leadingAnchor, constant: 13),
            stack.trailingAnchor.constraint(equalTo: vfx.trailingAnchor, constant: -13),
            stack.topAnchor.constraint(equalTo: vfx.topAnchor, constant: 10),
            stack.bottomAnchor.constraint(equalTo: vfx.bottomAnchor, constant: -10),
            topRow.widthAnchor.constraint(equalTo: stack.widthAnchor),
            midRow.widthAnchor.constraint(equalTo: stack.widthAnchor),
            sparkline.widthAnchor.constraint(equalTo: stack.widthAnchor),
            statsLine1.widthAnchor.constraint(equalTo: stack.widthAnchor),
            statsLine2.widthAnchor.constraint(equalTo: stack.widthAnchor),
        ])
    }

    private func restorePosition() {
        let ud = UserDefaults.standard
        let sz = panel.frame.size
        if ud.object(forKey: "vcnHudX") != nil, ud.object(forKey: "vcnHudY") != nil {
            let candidate = NSRect(
                x: ud.double(forKey: "vcnHudX"),
                y: ud.double(forKey: "vcnHudY"),
                width: sz.width,
                height: sz.height
            )
            let onSomeScreen = NSScreen.screens.contains { scr in
                scr.visibleFrame.intersects(candidate.insetBy(dx: 24, dy: 24))
            }
            if onSomeScreen {
                panel.setFrameOrigin(candidate.origin)
                return
            }
        }
        if let scr = NSScreen.main?.visibleFrame {
            let x = scr.maxX - sz.width - 20
            let y = scr.maxY - sz.height - 20
            panel.setFrameOrigin(NSPoint(x: x, y: y))
        }
    }

    func windowDidMove(_ notification: Notification) {
        let o = panel.frame.origin
        UserDefaults.standard.set(Double(o.x), forKey: "vcnHudX")
        UserDefaults.standard.set(Double(o.y), forKey: "vcnHudY")
    }

    func toggle() {
        if panel.isVisible {
            hideHud()
        } else {
            panel.orderFrontRegardless()
            onVisibilityChanged?(true)
        }
    }

    @objc func hideHud() {
        panel.orderOut(nil)
        onVisibilityChanged?(false)
    }

    func update(with t: Telemetry, history: [Double]) {
        guard panel.isVisible else { return }

        let isEnc = t.vcnMeta.active && t.vcnMeta.op == "ENC"
        if t.vcnUp == 0 {
            statusPill.stringValue = "🔴 VCN 未启动"
            statusPill.textColor = .systemRed
        } else if t.vcnVaOff {
            statusPill.stringValue = "⏸ 已暂停（软解）"
            statusPill.textColor = .systemOrange
        } else if t.vcnActive {
            statusPill.stringValue = isEnc ? "🟣 硬件编码中" : "🟢 硬件解码中"
            statusPill.textColor = isEnc ? .systemPurple : .systemGreen
        } else {
            statusPill.stringValue = "⚪ 待机"
            statusPill.textColor = .secondaryLabelColor
        }

        fpsLabel.stringValue = String(format: "%.1f f/s", t.vcnRateFps)
        if t.vcnActive {
            if !t.vcnMeta.detailedSummary.isEmpty {
                streamLabel.stringValue = t.vcnMeta.detailedSummary
            } else {
                streamLabel.stringValue = "VCN 硬件引擎运行中"
            }
            streamLabel.textColor = .labelColor
        } else if !t.vcnLastMeta.shortSummary.isEmpty {
            streamLabel.stringValue = "上次: \(t.vcnLastMeta.opCn) \(t.vcnLastMeta.shortSummary)"
            streamLabel.textColor = .secondaryLabelColor
        } else {
            streamLabel.stringValue = "H.264 · HEVC · VP9 · AV1 就绪"
            streamLabel.textColor = .secondaryLabelColor
        }

        sparkline.update(samples: history, isEncode: isEnc, isActive: t.vcnActive)

        let healthOk = (t.vcnStuck == 0 && t.vcnLostFences == 0 && !t.mmvmHasFault)
        statsLine1.stringValue = String(
            format: "累计 %d 次 · 卡死 %d · 丢围栏 %d · MMHUB %@",
            t.vcnSubmits, t.vcnStuck, t.vcnLostFences, t.mmvmFaultHex
        )
        statsLine1.textColor = healthOk ? .secondaryLabelColor : .systemRed

        let apuW = Double(t.apuMw > 0 ? t.apuMw : t.socketMw) / 1000.0
        let tempC = t.gfxTempC > 0 ? t.gfxTempC : t.socTempC
        let zcStr = (t.zcSupported && t.zcEnabled == 1) ? "零拷贝 \(t.zcFlipUs)µs" : "SSE"
        statsLine2.stringValue = String(
            format: "%@ %dMHz (%d%%) · %.0f°C · 整芯 %.1fW · %@",
            NinpiaHardwareIdentity.current.gpuShort, t.gfxClk, t.gfxBusy, tempC, apuW, zcStr
        )
    }
}

// MARK: - Crisp Native Telemetry Header View (adapts to Dark/Light Mode)

final class TelemetryCardView: NSView {
    private let titleLabel = NSTextField(labelWithString: NinpiaHardwareIdentity.current.bannerTitle)
    private let subtitleLabel = NSTextField(labelWithString: "")
    private let gridLabels: [[NSTextField]]
    private let statusFooter = NSTextField(labelWithString: "")

    override init(frame frameRect: NSRect) {
        var rows: [[NSTextField]] = []
        for _ in 0..<5 {
            let k = NSTextField(labelWithString: "")
            let v = NSTextField(labelWithString: "")
            k.font = NSFont.systemFont(ofSize: 11.5, weight: .regular)
            k.textColor = .secondaryLabelColor
            v.font = NSFont.monospacedDigitSystemFont(ofSize: 12, weight: .medium)
            v.textColor = .labelColor
            v.alignment = .right
            rows.append([k, v])
        }
        self.gridLabels = rows
        super.init(frame: frameRect)
        setup()
    }

    required init?(coder: NSCoder) { fatalError() }

    private func setup() {
        titleLabel.font = NSFont.systemFont(ofSize: 12.5, weight: .semibold)
        titleLabel.textColor = .labelColor
        subtitleLabel.font = NSFont.monospacedDigitSystemFont(ofSize: 11, weight: .regular)
        subtitleLabel.textColor = .secondaryLabelColor
        statusFooter.font = NSFont.systemFont(ofSize: 11, weight: .regular)
        statusFooter.textColor = .secondaryLabelColor
        statusFooter.lineBreakMode = .byTruncatingTail

        let mainStack = NSStackView()
        mainStack.orientation = .vertical
        mainStack.alignment = .leading
        mainStack.spacing = 4
        mainStack.translatesAutoresizingMaskIntoConstraints = false
        addSubview(mainStack)

        NSLayoutConstraint.activate([
            mainStack.leadingAnchor.constraint(equalTo: leadingAnchor, constant: 14),
            mainStack.trailingAnchor.constraint(equalTo: trailingAnchor, constant: -14),
            mainStack.topAnchor.constraint(equalTo: topAnchor, constant: 8),
            mainStack.bottomAnchor.constraint(equalTo: bottomAnchor, constant: -8),
        ])

        mainStack.addArrangedSubview(titleLabel)
        mainStack.addArrangedSubview(subtitleLabel)

        let sep = NSBox()
        sep.boxType = .separator
        sep.translatesAutoresizingMaskIntoConstraints = false
        mainStack.addArrangedSubview(sep)
        sep.widthAnchor.constraint(equalTo: mainStack.widthAnchor).isActive = true

        let keys = ["整芯 / 核心功耗", "\(NinpiaHardwareIdentity.current.gpuShort) 核显 / 显存", "VCN 硬解观察", "电池 / 实时功率", "显示 / CPPC"]
        for (idx, pair) in gridLabels.enumerated() {
            pair[0].stringValue = keys[idx]
            let row = NSStackView(views: [pair[0], pair[1]])
            row.orientation = .horizontal
            row.distribution = .fill
            row.translatesAutoresizingMaskIntoConstraints = false
            pair[0].setContentHuggingPriority(.defaultHigh, for: .horizontal)
            pair[1].setContentHuggingPriority(.defaultLow, for: .horizontal)
            mainStack.addArrangedSubview(row)
            row.widthAnchor.constraint(equalTo: mainStack.widthAnchor).isActive = true
        }

        let sep2 = NSBox()
        sep2.boxType = .separator
        sep2.translatesAutoresizingMaskIntoConstraints = false
        mainStack.addArrangedSubview(sep2)
        sep2.widthAnchor.constraint(equalTo: mainStack.widthAnchor).isActive = true

        mainStack.addArrangedSubview(statusFooter)
        statusFooter.widthAnchor.constraint(equalTo: mainStack.widthAnchor).isActive = true
    }

    func update(with t: Telemetry) {
        let apuW = Double(t.apuMw > 0 ? t.apuMw : t.socketMw) / 1000.0
        let coreW = Double(t.coreMwAvg) / 1000.0
        let socW = Double(t.socMw) / 1000.0
        let tempC = t.gfxTempC > 0 ? t.gfxTempC : t.socTempC

        let zcBadge: String
        if t.zcSupported && t.zcEnabled == 1 {
            zcBadge = String(format: "零拷贝 %dµs", t.zcFlipUs)
        } else {
            zcBadge = "SSE拷贝"
        }
        let totalErrs = t.pmErrors + t.hangKills + t.zcFaults + t.vcnStuck + t.vcnLostFences + (t.gcHasFault ? 1 : 0) + (t.mmvmHasFault ? 1 : 0)
        let mtlTag = t.metalIsNative ? "原生 Metal 3" : "Metal 异常"
        subtitleLabel.stringValue = String(format: "%@ · GFXOFF=%@ · %@ · 错 %d",
                                           mtlTag,
                                           t.gfxoffEnabled == 1 ? (t.gfxoffState == 1 ? "休眠" : "启") : "关",
                                           zcBadge,
                                           totalErrs)

        gridLabels[0][1].stringValue = String(format: "%.1fW  (核 %.1fW · SoC %.1fW)", apuW, coreW, socW)
        if t.vmUmaMb > 0 {
            let wiredGb = Double(t.vmWiredMb) / 1024.0
            let umaGb = Double(t.vmUmaMb) / 1024.0
            gridLabels[1][1].stringValue = String(format: "%dMHz(%d%%) · %.0f°C · %.1f/%.0fG", t.gfxClk, t.gfxBusy, tempC, wiredGb, umaGb)
        } else {
            gridLabels[1][1].stringValue = String(format: "%d MHz (%d%%) · %.0f°C", t.gfxClk, t.gfxBusy, tempC)
        }

        // Row 2: Live VCN 4.0.2 Hardware Decode/Encode Monitor
        let vcnVal = gridLabels[2][1]
        if t.vcnUp == 0 {
            vcnVal.stringValue = "🔴 VCN 未启用"
            vcnVal.textColor = .systemRed
        } else if t.vcnVaOff {
            vcnVal.stringValue = "⏸ 已暂停（软解回退）"
            vcnVal.textColor = .systemOrange
        } else if t.vcnActive {
            let isEnc = (t.vcnMeta.op == "ENC")
            let dot = isEnc ? "🟣" : "🟢"
            if !t.vcnMeta.shortSummary.isEmpty {
                vcnVal.stringValue = String(format: "%@ %@ %@ · %.0f f/s", dot, t.vcnMeta.opCn, t.vcnMeta.shortSummary, t.vcnRateFps)
            } else {
                vcnVal.stringValue = String(format: "🟢 硬件活跃 · %.0f f/s", t.vcnRateFps)
            }
            vcnVal.textColor = isEnc ? .systemPurple : .systemGreen
        } else {
            let lastHint = t.vcnLastMeta.shortSummary.isEmpty ? "" : " · 上次 \(t.vcnLastMeta.shortSummary)"
            vcnVal.stringValue = "⚪ 待机 · 累计 \(t.vcnSubmits)\(lastHint)"
            vcnVal.textColor = .labelColor
        }

        var battStr = "无电池"
        if t.battPresent {
            let stateIcon = t.battExternal ? (t.battCharging ? "⚡" : "🔌") : "🔋"
            let wStr: String
            if t.battExternal {
                wStr = (t.battCharging && t.battWatts >= 0.2) ? String(format: " +%.1fW 充电", t.battWatts) : ""
            } else if t.battWattsFresh && t.battWatts <= -0.5 {
                wStr = String(format: " %.1fW 整机", t.battWatts)
            } else {
                wStr = String(format: " (EC校准中·芯%.1fW)", apuW)
            }
            var remStr = ""
            if t.battTimeRemMin > 0 {
                let h = t.battTimeRemMin / 60
                let m = t.battTimeRemMin % 60
                remStr = String(format: " (%d:%02d)", h, m)
            }
            let sysDiff = (t.battSysPct > 0 && t.battSysPct != t.battPct) ? " (系\(t.battSysPct)%)" : ""
            battStr = "\(stateIcon) \(t.battPct)%\(sysDiff)\(wStr)\(remStr)"
        }
        gridLabels[3][1].stringValue = battStr

        let eppText: String
        if t.clpcAvailable && t.clpcMode == 2 && t.cppcEpp >= 0 {
            eppText = "CLPC \(t.cppcEpp)"
        } else if t.cppcEnabled == 1 && t.cppcEpp >= 0 {
            eppText = "EPP \(t.cppcEpp)"
        } else if t.clpcAvailable && t.clpcMode == 2 {
            eppText = "CLPC开"
        } else {
            eppText = "CPPC关"
        }
        let boostText = t.cppcBoost == 1 ? "睿频开" : "睿频关"
        let hzInt = Int(round(t.displayHz))
        let sclTag = (t.dsclActive == 1) ? " DSCL0" : ""
        gridLabels[4][1].stringValue = "\(t.displayWidth)×\(t.displayHeight)\(sclTag) @ \(hzInt)Hz · \(eppText) \(boostText)"

        let awdlMode = ControlBridge.read("awdl") ?? "auto"
        let airStr: String
        if t.awdlUp {
            airStr = "AirDrop ✓"
        } else if awdlMode == "off" {
            airStr = "AirDrop 关"
        } else if awdlMode == "auto" && !t.battExternal {
            airStr = "AirDrop 省电"
        } else {
            airStr = "AirDrop ✗"
        }
        let cgStr = t.cgState == 1 ? "门控 ✓" : "门控 ✗"
        let vcnStr: String
        if t.vcnUp == 1 && t.vcnBundleInstalled && !t.vcnVaOff {
            vcnStr = t.vcnNoEnc ? "VCN 仅硬解 ✓" : "H264/HEVC/AV1 ✓"
        } else if t.vcnUp == 1 && t.vcnVaOff {
            vcnStr = "VCN 已暂停"
        } else {
            vcnStr = "VCN ✗"
        }
        statusFooter.stringValue = "\(airStr)  ·  \(cgStr)  ·  \(vcnStr)"
    }
}

// MARK: - Crisp Vector Menu Bar Template Icon (∞ + Bolt, adapts to Dark/Light Mode)

func makeNinpiaMenuBarIcon() -> NSImage {
    let size = NSSize(width: 18, height: 16)
    let img = NSImage(size: size, flipped: false) { _ in
        NSColor.black.setStroke()
        NSColor.black.setFill()

        let loop = NSBezierPath()
        loop.lineWidth = 1.65
        loop.lineCapStyle = .round
        loop.lineJoinStyle = .round

        loop.move(to: NSPoint(x: 9.0, y: 8.0))
        loop.curve(to: NSPoint(x: 4.5, y: 12.2), controlPoint1: NSPoint(x: 7.4, y: 10.8), controlPoint2: NSPoint(x: 6.2, y: 12.2))
        loop.curve(to: NSPoint(x: 1.5, y: 8.0),  controlPoint1: NSPoint(x: 2.5, y: 12.2), controlPoint2: NSPoint(x: 1.5, y: 10.3))
        loop.curve(to: NSPoint(x: 4.5, y: 3.8),  controlPoint1: NSPoint(x: 1.5, y: 5.7),  controlPoint2: NSPoint(x: 2.5, y: 3.8))
        loop.curve(to: NSPoint(x: 9.0, y: 8.0),  controlPoint1: NSPoint(x: 6.2, y: 3.8),  controlPoint2: NSPoint(x: 7.4, y: 5.2))
        loop.curve(to: NSPoint(x: 13.5, y: 12.2), controlPoint1: NSPoint(x: 10.6, y: 10.8), controlPoint2: NSPoint(x: 11.8, y: 12.2))
        loop.curve(to: NSPoint(x: 16.5, y: 8.0),  controlPoint1: NSPoint(x: 15.5, y: 12.2), controlPoint2: NSPoint(x: 16.5, y: 10.3))
        loop.curve(to: NSPoint(x: 13.5, y: 3.8),  controlPoint1: NSPoint(x: 16.5, y: 5.7),  controlPoint2: NSPoint(x: 15.5, y: 3.8))
        loop.curve(to: NSPoint(x: 9.0, y: 8.0),   controlPoint1: NSPoint(x: 11.8, y: 3.8),  controlPoint2: NSPoint(x: 10.6, y: 5.2))
        loop.stroke()

        let spark = NSBezierPath()
        spark.move(to: NSPoint(x: 9.0, y: 10.2))
        spark.line(to: NSPoint(x: 10.3, y: 8.0))
        spark.line(to: NSPoint(x: 9.0, y: 5.8))
        spark.line(to: NSPoint(x: 7.7, y: 8.0))
        spark.close()
        spark.fill()

        return true
    }
    img.isTemplate = true
    return img
}

// MARK: - App Delegate

enum TitleStyle: Int {
    case powerAndBattery = 0
    case powerAndTemp = 1
    case powerAndGpu = 2
    case powerOnly = 3
    case iconOnly = 4
    case powerAndVcn = 5
}

final class AppDelegate: NSObject, NSApplicationDelegate, NSMenuDelegate {
    private var statusItem: NSStatusItem!
    private let menu = NSMenu()
    private let cardView = TelemetryCardView(frame: NSRect(x: 0, y: 0, width: 364, height: 172))
    private let vcnMonitor = VcnMonitor()
    private let staleScanner = StaleDriverScanner()
    private let telemetryQueue = DispatchQueue(label: "com.ninpia.ninpiabar.telemetry", qos: .utility)
    private var telemetryInFlight = false
    private lazy var vcnHud = VcnHudController()
    private var timer: Timer?
    private var currentInterval: TimeInterval = 2.0
    private var menuIsOpen = false
    private var latest = Telemetry()

    // Health monitor & one-click repair items
    private var healthParentItem: NSMenuItem!
    private var healthCheckItems: [NSMenuItem] = []
    private var repairStatusItem: NSMenuItem!

    // Dynamic menu items for live checkmarks
    private var presetEcoItem: NSMenuItem!
    private var presetBalItem: NSMenuItem!
    private var presetPerfItem: NSMenuItem!

    private var clpcStatusItem: NSMenuItem!
    private var clpcItems: [String: NSMenuItem] = [:]
    private var chooseCpuItems: [String: NSMenuItem] = [:]
    private var ecoreItems: [String: NSMenuItem] = [:]
    private var bgCageItem: NSMenuItem!
    private var bgCageDetailItem: NSMenuItem!
    private var bgDaemonPresetItems: [String: NSMenuItem] = [:]
    private var bgDaemonCustomInfoItem: NSMenuItem!
    private var bgAutoHideItem: NSMenuItem!
    private var autoBoostItem: NSMenuItem!
    private var lpmAutoItem: NSMenuItem!
    private var rsmuEcoItem: NSMenuItem!
    private var bgCage: BackgroundECoreCage!

    private var cppcItems: [String: NSMenuItem] = [:]
    private var boostItem: NSMenuItem!

    private var gfxoffItem: NSMenuItem!
    private var gpuCapItems: [String: NSMenuItem] = [:]

    private var hz120Item: NSMenuItem!
    private var hz60Item: NSMenuItem!
    private var autoRefreshItem: NSMenuItem!
    private var proMotionItem: NSMenuItem!
    private var proMotionTimer: Timer?
    private var lastProMotionHz: Double = 0
    private var extRefreshSub: NSMenu!
    private var extRefreshParent: NSMenuItem!
    private var extBrightSub: NSMenu!
    private var extBrightStatusItem: NSMenuItem!
    private var zeroCopyItem: NSMenuItem!
    private var hwDrrItem: NSMenuItem!
    private var vblRelaxItem: NSMenuItem!
    private var hwGammaItem: NSMenuItem!
    private var cscItems: [Int: NSMenuItem] = [:]
    private var cscParentItem: NSMenuItem!
    private var psrStatusItem: NSMenuItem!
    private var lastDisplayedStatusW: Double = -999.0
    private var lastAutoRefreshAc: Bool? = nil
    private var lastObservedAc: Bool? = nil
    private var lastWakeUptime: TimeInterval = -1000
    private var lastWakeEpoch: Int64 = 0
    private var lastPowerChangeUptime: TimeInterval = -1000
    private var lastPowerChangeEpoch: Int64 = 0
    private var pendingRefreshWork: DispatchWorkItem? = nil
    private var workspaceObservers: [NSObjectProtocol] = []

    private var vcnLiveStatusItem: NSMenuItem!
    private var vcnKernelHealthItem: NSMenuItem!
    private var vcnCodecMatrixItem: NSMenuItem!
    private var vcnHudMenuItem: NSMenuItem!
    private var vcnHudTopItem: NSMenuItem!
    private var vcnItems: [String: NSMenuItem] = [:]
    private var sleepStatusItem: NSMenuItem!
    private var sleepItems: [String: NSMenuItem] = [:]

    private var styleItems: [TitleStyle: NSMenuItem] = [:]
    private var barPowerApuItem: NSMenuItem!
    private var vcnBadgeItem: NSMenuItem!
    private var loginItem: NSMenuItem!

    private var titleStyle: TitleStyle {
        get { TitleStyle(rawValue: UserDefaults.standard.integer(forKey: "titleStyleV2")) ?? .powerAndBattery }
        set { UserDefaults.standard.set(newValue.rawValue, forKey: "titleStyleV2") }
    }

    private var preferApuPowerInBar: Bool {
        get { UserDefaults.standard.bool(forKey: "preferApuPowerInBarV1") }
        set { UserDefaults.standard.set(newValue, forKey: "preferApuPowerInBarV1") }
    }

    private var showVcnBadge: Bool {
        get {
            if UserDefaults.standard.object(forKey: "showVcnBadgeV1") == nil { return true }
            return UserDefaults.standard.bool(forKey: "showVcnBadgeV1")
        }
        set { UserDefaults.standard.set(newValue, forKey: "showVcnBadgeV1") }
    }

    private var autoRefreshOnBattery: Bool {
        get {
            /* Option A default: 60 Hz on Battery, 120 Hz on AC (auto-switches on plug/unplug). */
            if UserDefaults.standard.object(forKey: "autoRefreshOnBatteryV2") == nil { return true }
            return UserDefaults.standard.bool(forKey: "autoRefreshOnBatteryV2")
        }
        set { UserDefaults.standard.set(newValue, forKey: "autoRefreshOnBatteryV2") }
    }

    private var proMotionEnabled: Bool {
        get { UserDefaults.standard.bool(forKey: "proMotionAutoV1") }
        set { UserDefaults.standard.set(newValue, forKey: "proMotionAutoV1") }
    }

    private var bgCageEnabled: Bool {
        get {
            if UserDefaults.standard.object(forKey: "bgECoreCageV1") == nil { return true }
            return UserDefaults.standard.bool(forKey: "bgECoreCageV1")
        }
        set { UserDefaults.standard.set(newValue, forKey: "bgECoreCageV1") }
    }

    private var bgAutoHideEnabled: Bool {
        get {
            if UserDefaults.standard.object(forKey: "bgAutoHideOccludedV1") == nil { return true }
            return UserDefaults.standard.bool(forKey: "bgAutoHideOccludedV1")
        }
        set { UserDefaults.standard.set(newValue, forKey: "bgAutoHideOccludedV1") }
    }

    private var bgDaemonPreset: String {
        get { UserDefaults.standard.string(forKey: "bgDaemonCagePresetV1") ?? "standard" }
        set { UserDefaults.standard.set(newValue, forKey: "bgDaemonCagePresetV1") }
    }

    private var bgCustomCageNames: [String] {
        get { UserDefaults.standard.stringArray(forKey: "bgCustomCageNamesV1") ?? [] }
        set { UserDefaults.standard.set(BackgroundECoreCage.sanitizeNameTokens(newValue), forKey: "bgCustomCageNamesV1") }
    }

    private var bgCustomExcludeNames: [String] {
        get { UserDefaults.standard.stringArray(forKey: "bgCustomExcludeNamesV1") ?? [] }
        set { UserDefaults.standard.set(BackgroundECoreCage.sanitizeNameTokens(newValue), forKey: "bgCustomExcludeNamesV1") }
    }

    private let launchAgentPath = (NSHomeDirectory() as NSString).appendingPathComponent("Library/LaunchAgents/com.ninpia.ninpiabar.plist")

    func applicationDidFinishLaunching(_ notification: Notification) {
        statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        if let btn = statusItem.button {
            btn.image = makeNinpiaMenuBarIcon()
            btn.imagePosition = .imageLeading
            btn.font = NSFont.monospacedDigitSystemFont(ofSize: 12, weight: .medium)
            btn.title = " --W --%"
        }

        vcnHud.onVisibilityChanged = { [weak self] _ in
            self?.updateTimerCadence()
            self?.updateCheckmarks()
        }

        bgCage = BackgroundECoreCage(initialEnabled: bgCageEnabled, initialAutoHide: bgAutoHideEnabled)
        bgCage.updateDaemonRules(preset: bgDaemonPreset, customCage: bgCustomCageNames, customExclude: bgCustomExcludeNames)
        bgCage.onStateChanged = { [weak self] in
            guard let self = self, self.menuIsOpen else { return }
            self.updateCheckmarks()
        }

        buildMenu()
        menu.delegate = self
        statusItem.menu = menu

        let wsnc = NSWorkspace.shared.notificationCenter
        workspaceObservers.append(wsnc.addObserver(forName: NSWorkspace.willSleepNotification, object: nil, queue: .main) { [weak self] _ in
            guard let self = self else { return }
            self.pendingRefreshWork?.cancel()
            self.pendingRefreshWork = nil
        })
        workspaceObservers.append(wsnc.addObserver(forName: NSWorkspace.didWakeNotification, object: nil, queue: .main) { [weak self] _ in
            guard let self = self else { return }
            self.lastWakeUptime = ProcessInfo.processInfo.systemUptime
            self.lastWakeEpoch = Int64(Date().timeIntervalSince1970)
            // Schedule crisp post-wake detailed refreshes so recovered Wi-Fi/Zero-Copy/VCN clear immediately.
            for delay in [2.5, 9.0, 16.0, 23.0] {
                DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
                    self?.refreshNow(forceMenuUpdate: true)
                }
            }
        })

        refreshNow(forceMenuUpdate: true)
        rescheduleTimer(interval: 3.0)
        updateProMotionTimer()

        // One-shot AC-only App Icon cache pre-warm (0% battery cost): eliminates cold Tahoe Liquid Glass
        // ISIconSegmentation icon pop-in when opening /Applications or Launchpad.
        DispatchQueue.main.asyncAfter(deadline: .now() + 20.0) { [weak self] in
            guard let self = self else { return }
            if self.latest.battExternal && !self.iconPrewarmInFlight {
                self.prewarmAppIcons(manual: false)
            }
        }
    }

    private var iconPrewarmInFlight = false
    private var prewarmIconsItem: NSMenuItem?
    private var exportDiagItem: NSMenuItem?
    private var exportDiagInFlight = false

    private func updateProMotionTimer() {
        proMotionTimer?.invalidate()
        proMotionTimer = nil
        lastProMotionHz = 0
        guard proMotionEnabled else { return }
        let t = Timer(timeInterval: 0.5, repeats: true) { [weak self] _ in
            self?.proMotionTick()
        }
        t.tolerance = 0.15
        RunLoop.main.add(t, forMode: .common)
        proMotionTimer = t
    }

    private func proMotionTick() {
        guard proMotionEnabled else { return }
        guard let anyEvent = CGEventType(rawValue: UInt32.max) else { return }
        let idleSec = CGEventSource.secondsSinceLastEventType(.combinedSessionState, eventType: anyEvent)
        guard idleSec >= 0 && idleSec < 86400 else { return }
        // Hysteresis: < 2.0s active HID input -> 120 Hz; >= 2.5s calm reading/video -> 60 Hz.
        if idleSec < 2.0 {
            if lastProMotionHz != 120.0 {
                if setRefreshRate(targetHz: 120.0) {
                    lastProMotionHz = 120.0
                }
            }
        } else if idleSec >= 2.5 {
            if lastProMotionHz != 60.0 {
                if setRefreshRate(targetHz: 60.0) {
                    lastProMotionHz = 60.0
                }
            }
        }
    }

    private func rescheduleTimer(interval: TimeInterval) {
        if timer != nil && abs(currentInterval - interval) < 0.05 { return }
        timer?.invalidate()
        currentInterval = interval
        let t = Timer(timeInterval: interval, repeats: true) { [weak self] _ in
            self?.refreshNow()
        }
        // Enable macOS XNU timer coalescing so NinpiaBar wakeups merge with OS ticks (preserves Zen 4 CC6).
        t.tolerance = min(1.5, interval * 0.3)
        RunLoop.main.add(t, forMode: .common)
        self.timer = t
    }

    private func updateTimerCadence() {
        let fast = menuIsOpen || vcnHud.isVisible
        let closedInterval: TimeInterval = (latest.battPresent && !latest.battExternal) ? 5.0 : 3.0
        rescheduleTimer(interval: fast ? 1.0 : closedInterval)
    }

    private func buildMenu() {
        // 1. Live Telemetry Card
        let cardItem = NSMenuItem()
        cardItem.view = cardView
        menu.addItem(cardItem)
        menu.addItem(.separator())

        // 1b. System Driver Health Monitor & One-Click Repair (Zero Silent Fallback!)
        let healthSub = NSMenu()
        healthCheckItems = []
        for _ in 0..<6 {
            let item = NSMenuItem(title: "检测中…", action: nil, keyEquivalent: "")
            item.isEnabled = false
            healthSub.addItem(item)
            healthCheckItems.append(item)
        }
        repairStatusItem = NSMenuItem(title: "上次修复：无", action: nil, keyEquivalent: "")
        repairStatusItem.isEnabled = false
        healthSub.addItem(repairStatusItem)
        healthSub.addItem(.separator())

        let repairAllItem = NSMenuItem(title: "🔧 一键修复所有异常（免输密码）", action: #selector(repairAll), keyEquivalent: "")
        repairAllItem.target = self
        healthSub.addItem(repairAllItem)

        let repairVcnItem = NSMenuItem(title: "🔄 刷新 Safari 硬解与视频解码进程（不关网页）", action: #selector(repairVideoHelpers), keyEquivalent: "")
        repairVcnItem.target = self
        healthSub.addItem(repairVcnItem)

        let prewarmItem = NSMenuItem(title: "⚡️ 预热应用图标缓存（秒开不逐个弹）", action: #selector(triggerPrewarmIcons), keyEquivalent: "")
        prewarmItem.target = self
        prewarmIconsItem = prewarmItem
        healthSub.addItem(prewarmItem)

        let repairIconsItem = NSMenuItem(title: "🎨 重建程序坞与系统图标缓存", action: #selector(repairIcons), keyEquivalent: "")
        repairIconsItem.target = self
        healthSub.addItem(repairIconsItem)

        let repairWifiItem = NSMenuItem(title: "📶 恢复 Wi-Fi 与 AirDrop", action: #selector(repairWifi), keyEquivalent: "")
        repairWifiItem.target = self
        healthSub.addItem(repairWifiItem)

        healthSub.addItem(.separator())
        let fullCheckItem = NSMenuItem(title: "🧪 在终端运行完整硬件自检报告", action: #selector(openReleaseGateCheck), keyEquivalent: "")
        fullCheckItem.target = self
        healthSub.addItem(fullCheckItem)

        let diagExportItem = NSMenuItem(title: "📦 一键导出诊断日志包（提 Issue 专用）", action: #selector(exportDiagnosticsReport), keyEquivalent: "")
        diagExportItem.target = self
        exportDiagItem = diagExportItem
        healthSub.addItem(diagExportItem)

        healthParentItem = NSMenuItem(title: "🟢 系统驱动体检：检测中…", action: nil, keyEquivalent: "")
        healthParentItem.submenu = healthSub
        menu.addItem(healthParentItem)
        menu.addItem(.separator())

        // 2. Quick Presets
        let presetHeader = NSMenuItem(title: "一键场景切换（免输密码）", action: nil, keyEquivalent: "")
        presetHeader.isEnabled = false
        menu.addItem(presetHeader)

        presetEcoItem = NSMenuItem(title: "🍃 白苹果续航（4P+4E + 15W静音墙 + 低电量模式 + 60Hz）", action: #selector(applyPresetEco), keyEquivalent: "")
        presetEcoItem.target = self
        menu.addItem(presetEcoItem)

        presetBalItem = NSMenuItem(title: "⚖️ 智能白苹果均衡（电池15W甜点+60Hz+LPM / 剪辑与插电自动满血）", action: #selector(applyPresetBalanced), keyEquivalent: "")
        presetBalItem.target = self
        menu.addItem(presetBalItem)

        presetPerfItem = NSMenuItem(title: "🚀 满血性能（性能EPP 0 + 睿频 + 120Hz）", action: #selector(applyPresetPerf), keyEquivalent: "")
        presetPerfItem.target = self
        menu.addItem(presetPerfItem)

        menu.addItem(.separator())

        // 2b. Native Apple-Style Kernel Scheduling Submenu (NinpiaCLPC + pmChooseCPU)
        let clpcSub = NSMenu()
        clpcStatusItem = NSMenuItem(title: "状态：检测中…", action: nil, keyEquivalent: "")
        clpcStatusItem.isEnabled = false
        clpcSub.addItem(clpcStatusItem)
        clpcSub.addItem(.separator())

        let clpcModes: [(String, String)] = [
            ("auto", "🍏 自动平衡（苹果 XCPM 黄金档，推荐）"),
            ("sprint", "🚀 极速冲刺（电池突发 +42%，零后台抖动）"),
            ("eco", "🍃 极致省电（后台 + Utility 双封顶）"),
            ("1", "📊 仅遥测（退回传统全局 CPPC）"),
            ("0", "⏸ 关闭内核调度"),
        ]
        for (key, title) in clpcModes {
            let item = NSMenuItem(title: title, action: #selector(selectClpcMode(_:)), keyEquivalent: "")
            item.target = self
            item.representedObject = key
            clpcSub.addItem(item)
            clpcItems[key] = item
        }
        clpcSub.addItem(.separator())
        let chooseHeader = NSMenuItem(title: "黄金优选核定向调度（NinpiaS0ix v22.1+）", action: nil, keyEquivalent: "")
        chooseHeader.isEnabled = false
        clpcSub.addItem(chooseHeader)
        let chooseModes: [(String, String)] = [
            ("auto", "🎯 开启优选核 + SMT 避碰（232 黄金核优先）"),
            ("1", "🔍 仅优选核遥测（不干预选核）"),
            ("0", "⏸ 关闭优选核调度"),
        ]
        for (key, title) in chooseModes {
            let item = NSMenuItem(title: title, action: #selector(selectChooseCpuMode(_:)), keyEquivalent: "")
            item.target = self
            item.representedObject = key
            clpcSub.addItem(item)
            chooseCpuItems[key] = item
        }
        clpcSub.addItem(.separator())
        let ecoreHeader = NSMenuItem(title: "软件定义虚拟 E-Core 簇（NinpiaS0ix v22.7+ 电池后台隔离）", action: nil, keyEquivalent: "")
        ecoreHeader.isEnabled = false
        clpcSub.addItem(ecoreHeader)
        let ecoreModes: [(String, String)] = [
            ("auto", "🔋 6P + 2E 虚拟大小核（推荐：后台关进 Core5+Core0，6 颗大核深睡 CC6）"),
            ("4-eco", "🍃 4P + 4E 白苹果续航大小核（4 颗低压 E 核 2.4 GHz，轻中载最省电）"),
            ("1", "⚡ 7P + 1E 虚拟大小核（单 E 核 Core5 隔离，7 颗大核待命）"),
            ("2-eco", "🌿 6P + 2E 极省电（E 核低压 2.2 GHz 封顶，前台大核仍满血）"),
            ("0", "⏸ 关闭虚拟 E-Core 隔离"),
        ]
        for (key, title) in ecoreModes {
            let item = NSMenuItem(title: title, action: #selector(selectEcoreMode(_:)), keyEquivalent: "")
            item.target = self
            item.representedObject = key
            clpcSub.addItem(item)
            ecoreItems[key] = item
        }
        clpcSub.addItem(.separator())
        bgCageItem = NSMenuItem(title: "🛡 后台 E-Core 节能笼（温和模式 PRIO_DARWIN_BG · 零断网零卡死）", action: #selector(toggleBgCage), keyEquivalent: "")
        bgCageItem.target = self
        clpcSub.addItem(bgCageItem)
        let daemonSub = NSMenu()
        let daemonPresets: [(String, String)] = [
            ("standard", "⚖️ 标准（推荐：网盘同步 + language_server + 后台 Safari WebKit）"),
            ("cloud", "☁️ 仅网盘同步（百度网盘 / OneDrive / Dropbox / GoogleDrive）"),
            ("custom", "🧩 标准 + 自定义进程名列表"),
            ("off", "⏸ 仅笼入后台 GUI App（不碰无头服务）"),
        ]
        for (key, title) in daemonPresets {
            let item = NSMenuItem(title: title, action: #selector(selectBgDaemonPreset(_:)), keyEquivalent: "")
            item.target = self
            item.representedObject = key
            daemonSub.addItem(item)
            bgDaemonPresetItems[key] = item
        }
        daemonSub.addItem(.separator())
        let editRulesItem = NSMenuItem(title: "✏️ 编辑自定义笼入 / 永不笼入白名单…", action: #selector(editBgDaemonCustomRules), keyEquivalent: "")
        editRulesItem.target = self
        daemonSub.addItem(editRulesItem)
        bgDaemonCustomInfoItem = NSMenuItem(title: "    自定义规则：无（系统关键进程/VPN/剪辑软件始终受保护）", action: nil, keyEquivalent: "")
        bgDaemonCustomInfoItem.isEnabled = false
        daemonSub.addItem(bgDaemonCustomInfoItem)
        let daemonParent = NSMenuItem(title: "🎛 后台服务笼规则（无头守护 / 自定义名单）", action: nil, keyEquivalent: "")
        daemonParent.submenu = daemonSub
        clpcSub.addItem(daemonParent)
        bgAutoHideItem = NSMenuItem(title: "👁 电池自动隐藏被完全遮挡后台 App（等同 Cmd+H · 彻底停帧省电）", action: #selector(toggleBgAutoHide), keyEquivalent: "")
        bgAutoHideItem.target = self
        clpcSub.addItem(bgAutoHideItem)
        bgCageDetailItem = NSMenuItem(title: "    状态：待机（仅电池态生效，切回前景 <1ms 秒醒）", action: nil, keyEquivalent: "")
        bgCageDetailItem.isEnabled = false
        clpcSub.addItem(bgCageDetailItem)
        clpcSub.addItem(.separator())
        autoBoostItem = NSMenuItem(title: "🎬 剪辑/重载自动满血（电池态 VCN/重渲染自动解锁 2200MHz+4.9GHz）", action: #selector(toggleAutoBoost), keyEquivalent: "")
        autoBoostItem.target = self
        clpcSub.addItem(autoBoostItem)
        lpmAutoItem = NSMenuItem(title: "🔋 电池自动联动 macOS 原生低电量模式（仅极致续航建议开启）", action: #selector(toggleBatteryLpm), keyEquivalent: "")
        lpmAutoItem.target = self
        clpcSub.addItem(lpmAutoItem)
        rsmuEcoItem = NSMenuItem(title: "🤫 电池 15W 白苹果静音功耗墙（RSMU ALIB · 插电自动恢复 54W）", action: #selector(toggleRsmuEco), keyEquivalent: "")
        rsmuEcoItem.target = self
        clpcSub.addItem(rsmuEcoItem)

        let clpcParent = NSMenuItem(title: "⚡ 白苹果内核调度（NinpiaCLPC / 虚拟 E 核）", action: nil, keyEquivalent: "")
        clpcParent.submenu = clpcSub
        menu.addItem(clpcParent)

        // 3. CPU CPPC Submenu
        let cpuSub = NSMenu()
        let cpuModes: [(String, String)] = [
            ("auto", "自动切换（插电 128 / 电池 208）"),
            ("epp 0", "极致性能（EPP 0）"),
            ("epp 128", "均衡性能（EPP 128）"),
            ("epp 192", "节能省电（EPP 192）"),
            ("epp 224", "深度省电（EPP 224）"),
            ("epp 255", "超级续航（EPP 255）"),
        ]
        for (key, title) in cpuModes {
            let item = NSMenuItem(title: title, action: #selector(selectCppcMode(_:)), keyEquivalent: "")
            item.target = self
            item.representedObject = key
            cpuSub.addItem(item)
            cppcItems[key] = item
        }
        cpuSub.addItem(.separator())
        boostItem = NSMenuItem(title: "允许 CPU 睿频（Core Performance Boost）", action: #selector(toggleBoost), keyEquivalent: "")
        boostItem.target = self
        cpuSub.addItem(boostItem)

        let cpuParent = NSMenuItem(title: "CPU 调频（AMD CPPC）", action: nil, keyEquivalent: "")
        cpuParent.submenu = cpuSub
        menu.addItem(cpuParent)

        // 4. GPU Power Submenu
        let gpuSub = NSMenu()
        gfxoffItem = NSMenuItem(title: "GFXOFF 空闲断电 + 时钟门控", action: #selector(toggleGfxoff), keyEquivalent: "")
        gfxoffItem.target = self
        gpuSub.addItem(gfxoffItem)
        gpuSub.addItem(.separator())

        let gpuCaps: [(String, String)] = [
            ("auto", "原厂自动（插电 2700 / 电池 1200 MHz）"),
            ("race", "🏎 Race-to-Idle（待机 1200 / 突发满血 2700 + 延迟TLB + 10ms GFXOFF）"),
            ("eco", "动态省电封顶（≤ 1200 MHz）"),
            ("silent", "静音续航锁定（800 MHz）"),
            ("max", "解除封顶（满血 2700 MHz）"),
        ]
        for (key, title) in gpuCaps {
            let item = NSMenuItem(title: title, action: #selector(selectGpuCap(_:)), keyEquivalent: "")
            item.target = self
            item.representedObject = key
            gpuSub.addItem(item)
            gpuCapItems[key] = item
        }
        let gpuParent = NSMenuItem(title: "\(NinpiaHardwareIdentity.current.gpuShort) 核显电源与频率", action: nil, keyEquivalent: "")
        gpuParent.submenu = gpuSub
        menu.addItem(gpuParent)

        // 5. Display Refresh Rate & DCN Zero-Copy Submenu
        let dispSub = NSMenu()
        hz120Item = NSMenuItem(title: "120 Hz（高刷流畅）", action: #selector(set120Hz), keyEquivalent: "")
        hz120Item.target = self
        dispSub.addItem(hz120Item)

        hz60Item = NSMenuItem(title: "60 Hz（省电续航）", action: #selector(set60Hz), keyEquivalent: "")
        hz60Item.target = self
        dispSub.addItem(hz60Item)

        autoRefreshItem = NSMenuItem(title: "🔋 电池自动降 60 Hz / 插电自动 120 Hz", action: #selector(toggleAutoRefreshOnBattery), keyEquivalent: "")
        autoRefreshItem.target = self
        dispSub.addItem(autoRefreshItem)

        proMotionItem = NSMenuItem(title: "⚡ 智能 ProMotion（软件切模式 120↔60 Hz）", action: #selector(toggleProMotion), keyEquivalent: "")
        proMotionItem.target = self
        dispSub.addItem(proMotionItem)

        hwDrrItem = NSMenuItem(title: "✨ 硬件 ProMotion DRR（内核 48↔120 Hz 零闪屏）", action: #selector(toggleHwDrr), keyEquivalent: "")
        hwDrrItem.target = self
        dispSub.addItem(hwDrrItem)

        vblRelaxItem = NSMenuItem(title: "🌙 静态 20 Hz VBL 深度节能（电池自动开启 · 鼠标一动 <8ms 恢复）", action: #selector(toggleVblRelax), keyEquivalent: "")
        vblRelaxItem.target = self
        dispSub.addItem(vblRelaxItem)

        hwGammaItem = NSMenuItem(title: "🎨 DCN 3.1.4 硬件校色/夜览 Gamma LUT：检测中…", action: nil, keyEquivalent: "")
        hwGammaItem.isEnabled = false
        dispSub.addItem(hwGammaItem)

        let cscSub = NSMenu()
        let cscPresets: [(Int, String)] = [
            (0, "原色直通（Bypass · 零额外功耗）"),
            (1, "BOE 面板 sRGB 精确校色（D65 白点守恒）"),
            (2, "D55 硬件护眼暖色（~5500K · 零 SRAM 功耗）"),
            (3, "鲜艳增强 +12%（D65 白点守恒）"),
        ]
        for (tag, title) in cscPresets {
            let item = NSMenuItem(title: title, action: #selector(selectCscPreset(_:)), keyEquivalent: "")
            item.target = self
            item.tag = tag
            cscSub.addItem(item)
            cscItems[tag] = item
        }
        cscParentItem = NSMenuItem(title: "🌈 DCN 硬件色彩矩阵（零浮点 CSC）", action: nil, keyEquivalent: "")
        cscParentItem.submenu = cscSub
        dispSub.addItem(cscParentItem)

        psrStatusItem = NSMenuItem(title: "⚡ 面板自刷新 eDP PSR1：检测中…", action: nil, keyEquivalent: "")
        psrStatusItem.isEnabled = false
        dispSub.addItem(psrStatusItem)

        extRefreshSub = NSMenu()
        extRefreshParent = NSMenuItem(title: "外接显示器刷新率（多屏动态）", action: nil, keyEquivalent: "")
        extRefreshParent.submenu = extRefreshSub
        dispSub.addItem(extRefreshParent)

        extBrightSub = NSMenu()
        extBrightStatusItem = NSMenuItem(title: "HDMI DDC/CI 亮度：点击预设调节（免输密码）", action: nil, keyEquivalent: "")
        extBrightStatusItem.isEnabled = false
        extBrightSub.addItem(extBrightStatusItem)
        extBrightSub.addItem(.separator())
        for pct in [100, 80, 60, 40, 20, 10] {
            let it = NSMenuItem(title: "☀️ 设定外接屏硬件亮度 \(pct)%", action: #selector(selectExtBrightness(_:)), keyEquivalent: "")
            it.target = self
            it.tag = pct
            extBrightSub.addItem(it)
        }
        extBrightSub.addItem(.separator())
        let readBrightItem = NSMenuItem(title: "🔍 读取当前外接屏 DDC/CI 亮度", action: #selector(readExtBrightness), keyEquivalent: "")
        readBrightItem.target = self
        extBrightSub.addItem(readBrightItem)
        let extBrightParent = NSMenuItem(title: "外接显示器硬件亮度（HDMI DDC/CI）", action: nil, keyEquivalent: "")
        extBrightParent.submenu = extBrightSub
        dispSub.addItem(extBrightParent)

        dispSub.addItem(.separator())
        zeroCopyItem = NSMenuItem(title: "⚡ DCN 3.1.4 硬件零拷贝送显（低延迟/省电）", action: #selector(toggleZeroCopy), keyEquivalent: "")
        zeroCopyItem.target = self
        dispSub.addItem(zeroCopyItem)

        let dispParent = NSMenuItem(title: "屏幕刷新率与零拷贝送显（NinpiaFramebuffer）", action: nil, keyEquivalent: "")
        dispParent.submenu = dispSub
        menu.addItem(dispParent)

        // 5b. VCN 4.0.2 VideoToolbox Hardware Codec & Live Monitor Submenu
        let vcnSub = NSMenu()
        vcnLiveStatusItem = NSMenuItem(title: "实时状态：读取中…", action: nil, keyEquivalent: "")
        vcnLiveStatusItem.isEnabled = false
        vcnSub.addItem(vcnLiveStatusItem)

        vcnKernelHealthItem = NSMenuItem(title: "内核计数：读取中…", action: nil, keyEquivalent: "")
        vcnKernelHealthItem.isEnabled = false
        vcnSub.addItem(vcnKernelHealthItem)

        vcnCodecMatrixItem = NSMenuItem(title: "格式：H.264 / HEVC 8&10b 编解 · VP9 8&10b 硬解 · AV1 8&10b 编解", action: nil, keyEquivalent: "")
        vcnCodecMatrixItem.isEnabled = false
        vcnSub.addItem(vcnCodecMatrixItem)

        vcnSub.addItem(.separator())

        vcnHudMenuItem = NSMenuItem(title: "📊 打开实时硬解观察浮窗（置顶 HUD）", action: #selector(toggleVcnHud), keyEquivalent: "")
        vcnHudMenuItem.target = self
        vcnSub.addItem(vcnHudMenuItem)

        vcnSub.addItem(.separator())

        let vcnModes: [(String, String)] = [
            ("full", "🎬 完整启用（H.264 / HEVC / VP9 / AV1 硬解+编）"),
            ("decode", "📺 仅启用硬解（关闭硬编）"),
            ("off", "⏸ 暂停硬件编解码（临时退回软解）"),
        ]
        for (key, title) in vcnModes {
            let item = NSMenuItem(title: title, action: #selector(selectVcnMode(_:)), keyEquivalent: "")
            item.target = self
            item.representedObject = key
            vcnSub.addItem(item)
            vcnItems[key] = item
        }
        let vcnParent = NSMenuItem(title: "视频硬解观察与控制（VCN 4.0.2）", action: nil, keyEquivalent: "")
        vcnParent.submenu = vcnSub
        menu.addItem(vcnParent)

        // 5b. Sleep Mode Submenu (NinpiaS0ix + local.ninpias0ixd)
        let sleepSub = NSMenu()
        sleepStatusItem = NSMenuItem(title: "状态：读取中…", action: nil, keyEquivalent: "")
        sleepStatusItem.isEnabled = false
        sleepSub.addItem(sleepStatusItem)
        sleepSub.addItem(.separator())
        let sleepModes: [(String, String)] = [
            ("s0i3", "🌙 <1W 真硬件 S0i3（深度休眠，长续航推荐）"),
            ("shallow", "⚡️ 0.3s 极速浅睡（短时合盖秒醒）"),
            ("display", "🖥 仅息屏不睡眠（后台与网络常在线）"),
        ]
        for (key, title) in sleepModes {
            let item = NSMenuItem(title: title, action: #selector(selectSleepMode(_:)), keyEquivalent: "")
            item.target = self
            item.representedObject = key
            sleepSub.addItem(item)
            sleepItems[key] = item
        }
        let sleepParent = NSMenuItem(title: "睡眠模式（NinpiaS0ix）", action: nil, keyEquivalent: "")
        sleepParent.submenu = sleepSub
        menu.addItem(sleepParent)

        menu.addItem(.separator())

        // 6. Menu Bar Style Submenu
        let styleSub = NSMenu()
        let styles: [(TitleStyle, String)] = [
            (.powerAndBattery, "实时功率 + 电池（默认，如 9.2W 94%）"),
            (.powerAndVcn, "实时功率 + 硬解帧率（如 9.2W 🎬60f）"),
            (.powerAndTemp, "实时功率 + 温度（如 7.2W 52°）"),
            (.powerAndGpu, "实时功率 + 核显频率（如 7.2W 800M）"),
            (.powerOnly, "仅显示实时功率（如 7.2W）"),
            (.iconOnly, "仅显示无界图标"),
        ]
        for (st, title) in styles {
            let item = NSMenuItem(title: title, action: #selector(selectTitleStyle(_:)), keyEquivalent: "")
            item.target = self
            item.tag = st.rawValue
            styleSub.addItem(item)
            styleItems[st] = item
        }
        styleSub.addItem(.separator())
        barPowerApuItem = NSMenuItem(title: "电池时顶部显示实时 APU 整芯功耗（关闭=整机放电）", action: #selector(toggleBarPowerSource), keyEquivalent: "")
        barPowerApuItem.target = self
        styleSub.addItem(barPowerApuItem)
        vcnBadgeItem = NSMenuItem(title: "硬解/硬编活跃时自动显示 🎬 徽标", action: #selector(toggleVcnBadge), keyEquivalent: "")
        vcnBadgeItem.target = self
        styleSub.addItem(vcnBadgeItem)

        let styleParent = NSMenuItem(title: "菜单栏显示样式", action: nil, keyEquivalent: "")
        styleParent.submenu = styleSub
        menu.addItem(styleParent)

        // 7. Tools & Launch at Login
        vcnHudTopItem = NSMenuItem(title: "📊 实时硬解观察浮窗（置顶 HUD）", action: #selector(toggleVcnHud), keyEquivalent: "")
        vcnHudTopItem.target = self
        menu.addItem(vcnHudTopItem)

        let pmTermItem = NSMenuItem(title: "打开终端实时功耗监视（pmwatch）", action: #selector(openPmWatch), keyEquivalent: "")
        pmTermItem.target = self
        menu.addItem(pmTermItem)

        loginItem = NSMenuItem(title: "开机自动启动 NinpiaBar", action: #selector(toggleLaunchAtLogin), keyEquivalent: "")
        loginItem.target = self
        menu.addItem(loginItem)

        menu.addItem(.separator())

        let quitItem = NSMenuItem(title: "退出 NinpiaBar", action: #selector(quitApp), keyEquivalent: "q")
        quitItem.target = self
        menu.addItem(quitItem)
    }

    private var closedTickCount: Int = 0
    private var hasFullTelemetry: Bool = false

    private var isInWakeGrace: Bool {
        let dt = ProcessInfo.processInfo.systemUptime - lastWakeUptime
        return dt >= 0 && dt < 22.0
    }

    private var isInPowerSwitchGrace: Bool {
        let dt = ProcessInfo.processInfo.systemUptime - lastPowerChangeUptime
        return dt >= 0 && dt < 10.0
    }

    private func scheduleDebouncedRefreshRate(wantHz: Double) {
        pendingRefreshWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            // Query live CoreGraphics refresh rate off main thread to avoid UI stall on AC plug-in.
            let curHz = CGDisplayCopyDisplayMode(CGMainDisplayID())?.refreshRate ?? 0
            if curHz <= 1.0 || abs(curHz - wantHz) > 5.0 {
                _ = setRefreshRate(targetHz: wantHz)
            }
            DispatchQueue.main.async {
                self?.refreshNow(forceMenuUpdate: false)
            }
        }
        pendingRefreshWork = work
        DispatchQueue.global(qos: .userInitiated).asyncAfter(deadline: .now() + 1.5, execute: work)
    }

    private func refreshNow(forceMenuUpdate: Bool = false) {
        guard !telemetryInFlight else { return }
        telemetryInFlight = true
        let mon = self.vcnMonitor
        let scanner = self.staleScanner
        closedTickCount += 1
        let inWake = self.isInWakeGrace
        let inPwr = self.isInPowerSwitchGrace
        let prevUnhealthy = hasFullTelemetry &&
            (evaluateHealth(self.latest, inWakeGrace: inWake, inPowerSwitchGrace: inPwr).worstLevel != .ok)
        let needDetailed = !hasFullTelemetry || menuIsOpen || vcnHud.isVisible || forceMenuUpdate ||
            prevUnhealthy || inWake || inPwr || (closedTickCount % 15 == 0)
        let prevSnap: Telemetry? = hasFullTelemetry ? self.latest : nil
        let minBattEpoch = max(self.lastWakeEpoch, self.lastPowerChangeEpoch)
        telemetryQueue.async { [weak self] in
            let snap = collectTelemetry(vcnMonitor: mon, staleScanner: scanner, forceStaleScan: forceMenuUpdate, detailed: needDetailed, previous: prevSnap, minBattEpoch: minBattEpoch)
            let hist = mon.history
            DispatchQueue.main.async {
                guard let self = self else { return }
                self.telemetryInFlight = false
                let prevAc = self.lastObservedAc
                self.lastObservedAc = snap.battExternal
                if let pAc = prevAc, pAc != snap.battExternal {
                    self.lastPowerChangeUptime = ProcessInfo.processInfo.systemUptime
                    self.lastPowerChangeEpoch = Int64(Date().timeIntervalSince1970)
                    DispatchQueue.main.asyncAfter(deadline: .now() + 2.0) { [weak self] in
                        self?.refreshNow(forceMenuUpdate: true)
                    }
                }
                self.latest = snap
                if needDetailed { self.hasFullTelemetry = true }
                self.bgCage?.updatePowerSource(isExternal: snap.battExternal, battPresent: snap.battPresent)
                self.updateTimerCadence()
                if self.autoRefreshOnBattery && snap.battPresent {
                    if self.lastAutoRefreshAc == nil || self.lastAutoRefreshAc != snap.battExternal {
                        self.lastAutoRefreshAc = snap.battExternal
                        let wantHz: Double = snap.battExternal ? 120.0 : 60.0
                        self.scheduleDebouncedRefreshRate(wantHz: wantHz)
                    }
                }
                self.updateStatusBarTitle()
                if self.vcnHud.isVisible {
                    self.vcnHud.update(with: snap, history: hist)
                }
                if self.menuIsOpen || forceMenuUpdate {
                    self.cardView.update(with: snap)
                    self.updateCheckmarks()
                }
            }
        }
    }

    private func updateStatusBarTitle() {
        guard let btn = statusItem.button else { return }
        let apuW = Double(latest.apuMw > 0 ? latest.apuMw : latest.socketMw) / 1000.0
        // On Battery, show smooth EC total-system discharge by default (or live SMU APU watts when
        // user enables preferApuPowerInBar); during the first ~10s after wake/unplug before EC
        // refreshes, cleanly fall back to live SMU APU watts.
        let useBattDischarge = (!preferApuPowerInBar && !latest.battExternal && latest.battWattsFresh && latest.battWatts <= -0.5)
        var liveW = useBattDischarge ? abs(latest.battWatts) : apuW
        // On Battery when menu & HUD are closed and VCN is idle, apply a 0.2W deadband so tiny
        // SMU noise never triggers redundant menu-bar WindowServer redraws that reset 20 Hz vbl_relax.
        if !latest.battExternal && !menuIsOpen && !vcnHud.isVisible && !latest.vcnActive &&
           lastDisplayedStatusW >= 0.0 && abs(liveW - lastDisplayedStatusW) < 0.25 {
            liveW = lastDisplayedStatusW
        } else {
            lastDisplayedStatusW = liveW
        }
        let tempC = Int(round(latest.gfxTempC > 0 ? latest.gfxTempC : latest.socTempC))
        let chgTag = latest.battCharging ? "⚡" : ""
        let vcnBadge = (showVcnBadge && latest.vcnActive) ? " 🎬" : ""
        let health = evaluateHealth(latest, inWakeGrace: isInWakeGrace, inPowerSwitchGrace: isInPowerSwitchGrace)
        let warnBadge = (health.worstLevel == .ok) ? "" : " ⚠️"

        let wantPos: NSControl.ImagePosition
        let wantTitle: String
        switch titleStyle {
        case .powerAndBattery:
            wantPos = .imageLeading
            wantTitle = String(format: " %.1fW %@%d%%%@%@", liveW, chgTag, latest.battPct, vcnBadge, warnBadge)
        case .powerAndVcn:
            wantPos = .imageLeading
            if latest.vcnActive {
                let cTag = latest.vcnMeta.codec.isEmpty ? "" : "\(latest.vcnMeta.codec) "
                wantTitle = String(format: " %.1fW 🎬%@%.0ff%@", liveW, cTag, latest.vcnRateFps, warnBadge)
            } else {
                wantTitle = String(format: " %.1fW VCN待机%@", liveW, warnBadge)
            }
        case .powerAndTemp:
            wantPos = .imageLeading
            wantTitle = String(format: " %.1fW %d°%@%@", liveW, tempC, vcnBadge, warnBadge)
        case .powerAndGpu:
            wantPos = .imageLeading
            wantTitle = String(format: " %.1fW %dM%@%@", liveW, latest.gfxClk, vcnBadge, warnBadge)
        case .powerOnly:
            wantPos = .imageLeading
            wantTitle = String(format: " %.1fW%@%@", liveW, vcnBadge, warnBadge)
        case .iconOnly:
            wantPos = warnBadge.isEmpty ? .imageOnly : .imageLeading
            wantTitle = warnBadge
        }
        // Only mutate NSStatusBarButton when changed to avoid redundant WindowServer redraws.
        if btn.imagePosition != wantPos { btn.imagePosition = wantPos }
        if btn.title != wantTitle { btn.title = wantTitle }
    }

    private func updateCheckmarks() {
        let health = evaluateHealth(latest, inWakeGrace: isInWakeGrace, inPowerSwitchGrace: isInPowerSwitchGrace)
        healthParentItem.title = health.summary
        for (idx, item) in healthCheckItems.enumerated() {
            if idx < health.items.count {
                item.title = health.items[idx].text
                item.isHidden = false
            } else {
                item.isHidden = true
            }
        }
        if let rs = ControlBridge.read("repair-status"), !rs.isEmpty {
            repairStatusItem.title = "上次修复：\(rs)"
            repairStatusItem.isHidden = false
        } else {
            repairStatusItem.isHidden = true
        }
        let curClpcMode = ControlBridge.read("clpc") ?? "auto"
        if latest.clpcAvailable {
            let pwrTag = (latest.clpcAc == 1) ? "AC" : "电池"
            let cbUs = Double(latest.clpcMaxCbNs) / 1000.0
            let chTag = latest.chooseCpuAvailable ? " · 优选核=\(latest.chooseCpuMode)(\(latest.chooseGolden))" : ""
            let ecTag = latest.ecoreAvailable ? " · E核=\(latest.ecoreCnt)(\(latest.ecorePack))" : ""
            let cc6Tag = latest.idleC3Pct > 0 ? " · CC6 \(latest.idleC3Pct)%" : ""
            clpcStatusItem.title = String(format: "状态：mode=%d (%@) · %.1f µs%@%@%@", latest.clpcMode, pwrTag, cbUs, chTag, ecTag, cc6Tag)
        } else {
            clpcStatusItem.title = "状态：需 NinpiaS0ix v22+ 内核支持"
        }
        for (k, item) in clpcItems {
            item.isEnabled = latest.clpcAvailable
            let matched = (k == curClpcMode) || (k == "auto" && (curClpcMode == "2" || curClpcMode == "balanced"))
            item.state = (latest.clpcAvailable && matched) ? .on : .off
        }
        let curChooseMode = ControlBridge.read("choose-cpu") ?? "auto"
        for (k, item) in chooseCpuItems {
            item.isEnabled = latest.chooseCpuAvailable
            let matched = (k == curChooseMode) || (k == "auto" && curChooseMode == "2")
            item.state = (latest.chooseCpuAvailable && matched) ? .on : .off
        }
        let curEcoreMode = ControlBridge.read("ecore") ?? "auto"
        for (k, item) in ecoreItems {
            item.isEnabled = latest.ecoreAvailable
            let matched = (k == curEcoreMode) || (k == "auto" && curEcoreMode == "2")
            item.state = (latest.ecoreAvailable && matched) ? .on : .off
        }
        bgCageItem.state = bgCageEnabled ? .on : .off
        bgAutoHideItem.state = bgAutoHideEnabled ? .on : .off
        for (k, item) in bgDaemonPresetItems {
            item.state = (k == bgDaemonPreset) ? .on : .off
        }
        let cCage = bgCustomCageNames
        let cExcl = bgCustomExcludeNames
        if cCage.isEmpty && cExcl.isEmpty {
            bgDaemonCustomInfoItem.title = "    自定义规则：无（VPN/输入法/剪辑软件与系统核心始终受保护）"
        } else {
            let cageStr = cCage.isEmpty ? "无" : cCage.joined(separator: ",")
            let exclStr = cExcl.isEmpty ? "无" : cExcl.joined(separator: ",")
            bgDaemonCustomInfoItem.title = "    自定义笼入[\(cageStr)] · 白名单[\(exclStr)]"
        }
        let curAutoBoost = ControlBridge.read("auto-boost") ?? "1"
        autoBoostItem.state = (curAutoBoost != "0") ? .on : .off
        let curLpmMode = ControlBridge.read("lpm") ?? "off"
        lpmAutoItem.state = (curLpmMode == "auto" || curLpmMode == "on" || curLpmMode == "1") ? .on : .off
        let curRsmuMode = ControlBridge.read("rsmu-auto") ?? "auto"
        rsmuEcoItem.state = (curRsmuMode == "dc15" || curRsmuMode == "dc10") ? .on : .off
        let hiddenNames = bgCage.autoHiddenAppNames
        let hideSuffix = hiddenNames.isEmpty ? "" : " · 已停帧隐藏：\(hiddenNames.prefix(3).joined(separator: "、"))"
        var workerSuffix = ""
        if bgCage.cagedWorkerCount > 0 {
            let wNames = bgCage.cagedWorkerNames.prefix(3).joined(separator: "、")
            let wkStr = bgCage.cagedWebKitCount > 0 ? "含 \(bgCage.cagedWebKitCount) WebKit" : ""
            let detail = [wNames, wkStr].filter { !$0.isEmpty }.joined(separator: "·")
            workerSuffix = detail.isEmpty
                ? " + \(bgCage.cagedWorkerCount) 后台服务"
                : " + \(bgCage.cagedWorkerCount) 后台服务（\(detail)）"
        }
        if !bgCageEnabled && !bgAutoHideEnabled {
            bgCageDetailItem.title = "    状态：已关闭"
        } else if !bgCage.isActiveOnBattery && !bgCage.isAutoHideActiveOnBattery {
            bgCageDetailItem.title = "    状态：插电自动放行（拔电即生效，切回前景 <1ms 秒醒）"
        } else if bgCage.cagedAppCount == 0 && bgCage.cagedWorkerCount == 0 && hiddenNames.isEmpty {
            bgCageDetailItem.title = "    状态：电池生效中 · 当前无后台非系统应用（切后台 15s 自动生效）"
        } else {
            let preview = bgCage.cagedAppNames.prefix(3).joined(separator: "、")
            let suffix = bgCage.cagedAppCount > 3 ? " 等" : ""
            let appDesc = preview.isEmpty ? "" : "（\(preview)\(suffix)）"
            bgCageDetailItem.title = "    状态：已笼入 \(bgCage.cagedAppCount) 应用/\(bgCage.cagedProcessCount) 进程\(appDesc)\(workerSuffix)\(hideSuffix)"
        }

        let curCppcMode = ControlBridge.read("cppc-mode") ?? "auto"
        for (k, item) in cppcItems {
            item.state = (k == curCppcMode) ? .on : .off
        }
        boostItem.state = (latest.cppcBoost == 1) ? .on : .off
        gfxoffItem.state = (latest.gfxoffEnabled == 1) ? .on : .off

        let curGpuCap = ControlBridge.read("gpu-cap") ?? "race"
        for (k, item) in gpuCapItems {
            item.state = (k == curGpuCap) ? .on : .off
        }

        let hz = Int(round(latest.displayHz))
        hz120Item.state = (hz >= 100) ? .on : .off
        hz60Item.state = (hz > 0 && hz < 90) ? .on : .off
        autoRefreshItem.state = autoRefreshOnBattery ? .on : .off
        proMotionItem.state = proMotionEnabled ? .on : .off
        if let bs = ControlBridge.read("ext-brightness-state"), !bs.isEmpty {
            extBrightStatusItem.title = (bs == "na" || bs == "err")
                ? "HDMI DDC/CI 亮度：未连接支持 DDC/CI 的 HDMI 屏"
                : "HDMI DDC/CI 当前亮度：\(bs)"
        }

        // Dynamically populate external display refresh rates (supports all HDMI/USB-C heads)
        extRefreshSub.removeAllItems()
        let extDisplays = listExternalDisplayRefreshInfo()
        if extDisplays.isEmpty {
            let none = NSMenuItem(title: "未检测到外接显示器", action: nil, keyEquivalent: "")
            none.isEnabled = false
            extRefreshSub.addItem(none)
        } else {
            for (idx, d) in extDisplays.enumerated() {
                if idx > 0 { extRefreshSub.addItem(.separator()) }
                let hdr = NSMenuItem(title: String(format: "%@ · 当前 %.0f Hz", d.label, d.currentHz), action: nil, keyEquivalent: "")
                hdr.isEnabled = false
                extRefreshSub.addItem(hdr)
                for r in d.rates {
                    let it = NSMenuItem(title: String(format: "  %.0f Hz", r), action: #selector(selectExtRefreshRate(_:)), keyEquivalent: "")
                    it.target = self
                    it.representedObject = [d.displayID, r] as [Any]
                    it.state = (abs(r - d.currentHz) < 1.5) ? .on : .off
                    extRefreshSub.addItem(it)
                }
            }
        }

        zeroCopyItem.isEnabled = latest.zcSupported
        zeroCopyItem.state = (latest.zcSupported && latest.zcEnabled == 1) ? .on : .off
        if latest.zcSupported && latest.zcEnabled == 1 {
            zeroCopyItem.title = String(format: "⚡ DCN 3.1.4 硬件零拷贝送显（当前 %d µs · %d 帧）", latest.zcFlipUs, latest.zcFlips)
        } else {
            zeroCopyItem.title = "⚡ DCN 3.1.4 硬件零拷贝送显（当前已关闭 / SSE 兜底）"
        }

        hwDrrItem.isEnabled = latest.drrSupported
        hwDrrItem.state = (latest.drrSupported && latest.drrEnabled == 1) ? .on : .off
        if latest.drrSupported && latest.drrEnabled == 1 {
            if latest.drrHasDrops {
                hwDrrItem.title = String(format: "✨ 硬件 ProMotion DRR（%d↔%d Hz · 实时 %d Hz · VT %d · 降频 %d）", latest.drrModeHz, latest.drrIdleHz, latest.drrEffHz, latest.drrVmin, latest.drrDrops)
            } else {
                hwDrrItem.title = String(format: "✨ 硬件 ProMotion DRR（%d↔%d Hz · 空闲 %dms 零闪屏降频）", latest.drrModeHz, latest.drrIdleHz, latest.drrIdleMs)
            }
        } else {
            hwDrrItem.title = String(format: "✨ 硬件 ProMotion DRR（内核 %d↔%d Hz 零闪屏，点击开启）", latest.drrIdleHz, latest.drrModeHz)
        }

        let curVblRelax = ControlBridge.read("vbl-relax") ?? "auto"
        vblRelaxItem.isEnabled = latest.drrSupported
        vblRelaxItem.state = (curVblRelax != "0" && curVblRelax != "off") ? .on : .off
        if latest.vblRelaxEnters > 0 {
            vblRelaxItem.title = String(format: "🌙 静态 20 Hz VBL 深度节能（已省电进入 %d 次 · 鼠标一动 <8ms 恢复）", latest.vblRelaxEnters)
        }

        let curCsc = Int(ControlBridge.read("csc") ?? "") ?? latest.cscPreset
        for (tag, item) in cscItems {
            item.isEnabled = latest.cscSupported
            item.state = (latest.cscSupported && tag == curCsc) ? .on : .off
        }
        let cscNames = ["原色直通", "BOE sRGB 校色", "D55 护眼", "鲜艳 +12%"]
        let cscTag = (curCsc >= 0 && curCsc < cscNames.count) ? cscNames[curCsc] : "原色直通"
        cscParentItem.title = latest.cscSupported
            ? "🌈 DCN 硬件色彩矩阵（\(cscTag)）"
            : "🌈 DCN 硬件色彩矩阵（需更新 NinpiaDisplay）"

        if !latest.psrSupported {
            psrStatusItem.title = "⚡ 面板自刷新 eDP PSR1：未检测到内核支持"
        } else if latest.psrTripped != 0 {
            psrStatusItem.title = "⚡ 面板自刷新 eDP PSR1：已安全熔断关闭（fails=\(latest.psrFails)）"
        } else if latest.psrEnabled != 0 {
            let actTag = latest.psrActive != 0 ? "自刷新中" : "就绪待机"
            psrStatusItem.title = "⚡ 面板自刷新 eDP PSR1：开启（\(actTag) · 累计 \(latest.psrEnters) 次）"
        } else {
            psrStatusItem.title = "⚡ 面板自刷新 eDP PSR1：硬件支持（默认关 · 门控就绪）"
        }

        if !latest.gammaSupported {
            hwGammaItem.title = "🎨 硬件色彩/夜览 Gamma LUT：需更新 NinpiaDisplay"
        } else if latest.gammaEnabled == 0 {
            hwGammaItem.title = "🎨 硬件色彩/夜览 Gamma LUT：已关闭 (Bypass)"
        } else if latest.gammaActive == 1 && latest.gammaBypass == 0 {
            hwGammaItem.title = latest.gammaHasApplies
                ? String(format: "🎨 硬件色彩/夜览 Gamma LUT：活跃（夜览/ICC · %d 次）", latest.gammaApplies)
                : "🎨 硬件色彩/夜览 Gamma LUT：活跃（硬件 LUT 生效中）"
        } else {
            hwGammaItem.title = latest.gammaHasApplies
                ? String(format: "🎨 硬件色彩/夜览 Gamma LUT：就绪直通（零功耗 Bypass · 累计 %d 次）", latest.gammaApplies)
                : "🎨 硬件色彩/夜览 Gamma LUT：就绪直通（零功耗 Bypass）"
        }

        // Live VCN monitor readout inside submenu
        if latest.vcnUp == 0 {
            vcnLiveStatusItem.title = "实时状态：🔴 VCN 4.0.2 未拉起"
        } else if latest.vcnVaOff {
            vcnLiveStatusItem.title = "实时状态：⏸ 已暂停（软解回退）"
        } else if latest.vcnActive {
            let isEnc = (latest.vcnMeta.op == "ENC")
            let dot = isEnc ? "🟣" : "🟢"
            let desc = latest.vcnMeta.detailedSummary.isEmpty ? "VCN 硬件活跃" : "\(latest.vcnMeta.opCn) · \(latest.vcnMeta.detailedSummary)"
            vcnLiveStatusItem.title = String(format: "实时状态：%@ %@ · %.1f f/s", dot, desc, latest.vcnRateFps)
        } else {
            let lastStr = latest.vcnLastMeta.shortSummary.isEmpty ? "" : "（上次: \(latest.vcnLastMeta.opCn) \(latest.vcnLastMeta.shortSummary)）"
            vcnLiveStatusItem.title = "实时状态：⚪ 待机 · 0.0 f/s\(lastStr)"
        }
        vcnKernelHealthItem.title = String(
            format: "内核统计：累计 %d 次 · 卡死 %d · 丢围栏 %d · MMHUB %@",
            latest.vcnSubmits, latest.vcnStuck, latest.vcnLostFences, latest.mmvmFaultHex
        )

        let hudOn = vcnHud.isVisible
        vcnHudMenuItem.state = hudOn ? .on : .off
        vcnHudTopItem.state = hudOn ? .on : .off
        vcnHudMenuItem.title = hudOn ? "📊 隐藏实时硬解观察浮窗（置顶 HUD）" : "📊 打开实时硬解观察浮窗（置顶 HUD）"
        vcnHudTopItem.title = hudOn ? "📊 隐藏实时硬解观察浮窗（置顶 HUD）" : "📊 打开实时硬解观察浮窗（置顶 HUD）"

        let curVcnMode: String
        if latest.vcnVaOff {
            curVcnMode = "off"
        } else if latest.vcnNoEnc {
            curVcnMode = "decode"
        } else {
            curVcnMode = "full"
        }
        for (k, item) in vcnItems {
            item.isEnabled = (latest.vcnUp == 1 && latest.vcnBundleInstalled)
            item.state = (latest.vcnUp == 1 && latest.vcnBundleInstalled && k == curVcnMode) ? .on : .off
        }

        let curSleepMode = ControlBridge.read("sleep-mode") ?? "s0i3"
        if latest.s0ixReady == 0 {
            sleepStatusItem.title = "状态：NinpiaS0ix 未加载"
        } else if latest.s0ixSleeps > 0 {
            let sec = Double(latest.s0i3LastUs) / 1_000_000.0
            let tag = (latest.s0i3Status == 1) ? String(format: "真 S0i3 %.1fs", sec) : "浅睡唤醒"
            sleepStatusItem.title = "状态：上次 \(tag) · 累计 \(latest.s0ixSleeps) 次"
        } else {
            sleepStatusItem.title = "状态：NinpiaS0ix 已就绪（合盖/短按电源键入睡）"
        }
        for (k, item) in sleepItems {
            item.isEnabled = (latest.s0ixReady == 1 || k == "display")
            item.state = (k == curSleepMode) ? .on : .off
        }

        // Preset checkmarks
        presetEcoItem.state = (curClpcMode == "eco" && curEcoreMode == "4-eco" && (curRsmuMode == "dc15" || curRsmuMode == "dc10")) || ((curCppcMode == "epp 224" || curCppcMode == "epp 255") && latest.cppcBoost == 0 && curGpuCap == "silent") ? .on : .off
        presetBalItem.state = (curCppcMode == "auto") && (curClpcMode == "auto" || curClpcMode == "2") && latest.cppcBoost == 1 && (curGpuCap == "race" || curGpuCap == "auto") && latest.gfxoffEnabled == 1 && (curRsmuMode == "auto") ? .on : .off
        presetPerfItem.state = (curCppcMode == "epp 0") && latest.cppcBoost == 1 && curGpuCap == "max" && hz >= 100 ? .on : .off

        for (st, item) in styleItems {
            item.state = (st == titleStyle) ? .on : .off
        }
        barPowerApuItem.state = preferApuPowerInBar ? .on : .off
        vcnBadgeItem.state = showVcnBadge ? .on : .off
        loginItem.state = FileManager.default.fileExists(atPath: launchAgentPath) ? .on : .off
    }

    func menuWillOpen(_ menu: NSMenu) {
        menuIsOpen = true
        cardView.update(with: latest)
        updateCheckmarks()
        updateTimerCadence()
        refreshNow(forceMenuUpdate: true)
    }

    func menuDidClose(_ menu: NSMenu) {
        menuIsOpen = false
        updateTimerCadence()
    }

    // MARK: - Actions

    @objc private func applyPresetEco() {
        ControlBridge.write("cppc-mode", "auto")
        ControlBridge.write("clpc", "eco")
        ControlBridge.write("ecore", "4-eco")
        ControlBridge.write("rsmu-auto", "dc15")
        ControlBridge.write("auto-boost", "1")
        ControlBridge.write("lpm", "auto")
        ControlBridge.write("vbl-relax", "auto")
        ControlBridge.write("cppc-boost", "1")
        ControlBridge.write("gfxoff", "1")
        ControlBridge.write("gpu-cap", "eco")
        ControlBridge.write("drr", "1")
        autoRefreshOnBattery = true
        lastAutoRefreshAc = nil
        _ = setRefreshRate(targetHz: latest.battExternal ? 120.0 : 60.0)
        scheduleQuickRefresh()
    }

    @objc private func applyPresetBalanced() {
        ControlBridge.write("cppc-mode", "auto")
        ControlBridge.write("clpc", "auto")
        ControlBridge.write("ecore", "auto")
        ControlBridge.write("rsmu-auto", "auto")
        ControlBridge.write("auto-boost", "1")
        ControlBridge.write("lpm", "auto")
        ControlBridge.write("vbl-relax", "auto")
        ControlBridge.write("cppc-boost", "1")
        ControlBridge.write("gfxoff", "1")
        ControlBridge.write("gpu-cap", "race")
        ControlBridge.write("drr", "1")
        autoRefreshOnBattery = true
        lastAutoRefreshAc = nil
        _ = setRefreshRate(targetHz: latest.battExternal ? 120.0 : 60.0)
        scheduleQuickRefresh()
    }

    @objc private func toggleAutoBoost() {
        let cur = ControlBridge.read("auto-boost") ?? "1"
        ControlBridge.write("auto-boost", cur == "0" ? "1" : "0")
        scheduleQuickRefresh()
    }

    @objc private func toggleBatteryLpm() {
        let cur = ControlBridge.read("lpm") ?? "off"
        let next = (cur == "auto" || cur == "on" || cur == "1") ? "off" : "auto"
        ControlBridge.write("lpm", next)
        scheduleQuickRefresh()
    }

    @objc private func toggleRsmuEco() {
        let cur = ControlBridge.read("rsmu-auto") ?? "auto"
        let next = (cur == "dc15" || cur == "dc10") ? "auto" : "dc15"
        ControlBridge.write("rsmu-auto", next)
        scheduleQuickRefresh()
    }

    @objc private func selectClpcMode(_ sender: NSMenuItem) {
        guard let key = sender.representedObject as? String else { return }
        if key == "auto" || key == "sprint" || key == "eco" {
            ControlBridge.write("cppc-mode", "auto")
        }
        ControlBridge.write("clpc", key)
        scheduleQuickRefresh()
    }

    @objc private func selectChooseCpuMode(_ sender: NSMenuItem) {
        guard let key = sender.representedObject as? String else { return }
        ControlBridge.write("choose-cpu", key)
        scheduleQuickRefresh()
    }

    @objc private func selectEcoreMode(_ sender: NSMenuItem) {
        guard let key = sender.representedObject as? String else { return }
        ControlBridge.write("ecore", key)
        scheduleQuickRefresh()
    }

    @objc private func toggleBgCage() {
        bgCageEnabled.toggle()
        bgCage.setEnabled(bgCageEnabled)
        updateCheckmarks()
    }

    @objc private func toggleBgAutoHide() {
        bgAutoHideEnabled.toggle()
        bgCage.setAutoHideEnabled(bgAutoHideEnabled)
        updateCheckmarks()
    }

    @objc private func selectBgDaemonPreset(_ sender: NSMenuItem) {
        guard let key = sender.representedObject as? String else { return }
        bgDaemonPreset = key
        bgCage.updateDaemonRules(preset: bgDaemonPreset, customCage: bgCustomCageNames, customExclude: bgCustomExcludeNames)
        updateCheckmarks()
    }

    @objc private func editBgDaemonCustomRules() {
        NSApp.activate(ignoringOtherApps: true)
        let alert = NSAlert()
        alert.messageText = "自定义后台 E-Core 节能笼名单"
        alert.informativeText = "逗号分隔进程名子串（每项至少 3 个字符，仅作用于当前用户进程；VPN/输入法/剪辑软件/系统核心始终免疫）："
        alert.addButton(withTitle: "保存生效")
        alert.addButton(withTitle: "取消")

        let stack = NSStackView(frame: NSRect(x: 0, y: 0, width: 380, height: 100))
        stack.orientation = .vertical
        stack.alignment = .leading
        stack.spacing = 6

        let l1 = NSTextField(labelWithString: "追加笼入（仅在「标准+自定义」预设生效，如 todesk,sync）：")
        l1.font = NSFont.systemFont(ofSize: 11)
        let f1 = NSTextField(frame: NSRect(x: 0, y: 0, width: 380, height: 24))
        f1.stringValue = bgCustomCageNames.joined(separator: ", ")
        f1.placeholderString = "例如: todesk, wechat, sync"

        let l2 = NSTextField(labelWithString: "永不笼入白名单（全局优先生效）：")
        l2.font = NSFont.systemFont(ofSize: 11)
        let f2 = NSTextField(frame: NSRect(x: 0, y: 0, width: 380, height: 24))
        f2.stringValue = bgCustomExcludeNames.joined(separator: ", ")
        f2.placeholderString = "例如: spotify, music, terminal"

        stack.addArrangedSubview(l1)
        stack.addArrangedSubview(f1)
        stack.addArrangedSubview(l2)
        stack.addArrangedSubview(f2)
        alert.accessoryView = stack

        if alert.runModal() == .alertFirstButtonReturn {
            let newCage = BackgroundECoreCage.sanitizeNameTokens(f1.stringValue.components(separatedBy: CharacterSet(charactersIn: ",，")))
            let newExcl = BackgroundECoreCage.sanitizeNameTokens(f2.stringValue.components(separatedBy: CharacterSet(charactersIn: ",，")))
            bgCustomCageNames = newCage
            bgCustomExcludeNames = newExcl
            if !newCage.isEmpty && bgDaemonPreset != "custom" {
                bgDaemonPreset = "custom"
            }
            bgCage.updateDaemonRules(preset: bgDaemonPreset, customCage: bgCustomCageNames, customExclude: bgCustomExcludeNames)
            updateCheckmarks()
        }
    }

    func applicationWillTerminate(_ notification: Notification) {
        bgCage?.restoreAll()
    }

    @objc private func selectExtRefreshRate(_ sender: NSMenuItem) {
        guard let pair = sender.representedObject as? [Any], pair.count == 2,
              let did = pair[0] as? CGDirectDisplayID,
              let hz = pair[1] as? Double else { return }
        _ = setDisplayRefreshRate(displayID: did, targetHz: hz)
        scheduleQuickRefresh()
    }

    @objc private func applyPresetPerf() {
        ControlBridge.write("cppc-mode", "epp 0")
        ControlBridge.write("clpc", "sprint")
        ControlBridge.write("ecore", "0")
        ControlBridge.write("rsmu-auto", "auto")
        ControlBridge.write("lpm", "off")
        ControlBridge.write("cppc-boost", "1")
        ControlBridge.write("gfxoff", "1")
        ControlBridge.write("gpu-cap", "max")
        _ = setRefreshRate(targetHz: 120.0)
        scheduleQuickRefresh()
    }

    @objc private func selectCppcMode(_ sender: NSMenuItem) {
        guard let key = sender.representedObject as? String else { return }
        ControlBridge.write("cppc-mode", key)
        scheduleQuickRefresh()
    }

    @objc private func toggleBoost() {
        let next = (latest.cppcBoost == 1) ? "0" : "1"
        ControlBridge.write("cppc-boost", next)
        scheduleQuickRefresh()
    }

    @objc private func toggleGfxoff() {
        let next = (latest.gfxoffEnabled == 1) ? "0" : "1"
        ControlBridge.write("gfxoff", next)
        scheduleQuickRefresh()
    }

    @objc private func selectGpuCap(_ sender: NSMenuItem) {
        guard let key = sender.representedObject as? String else { return }
        ControlBridge.write("gpu-cap", key)
        scheduleQuickRefresh()
    }

    @objc private func set120Hz() {
        if proMotionEnabled { proMotionEnabled = false; updateProMotionTimer() }
        _ = setRefreshRate(targetHz: 120.0)
        scheduleQuickRefresh()
    }

    @objc private func set60Hz() {
        if proMotionEnabled { proMotionEnabled = false; updateProMotionTimer() }
        _ = setRefreshRate(targetHz: 60.0)
        scheduleQuickRefresh()
    }

    @objc private func toggleAutoRefreshOnBattery() {
        autoRefreshOnBattery.toggle()
        if autoRefreshOnBattery && proMotionEnabled {
            proMotionEnabled = false
            updateProMotionTimer()
        }
        lastAutoRefreshAc = nil
        if autoRefreshOnBattery && latest.battPresent {
            let wantHz: Double = latest.battExternal ? 120.0 : 60.0
            lastAutoRefreshAc = latest.battExternal
            if abs(latest.displayHz - wantHz) > 5.0 {
                _ = setRefreshRate(targetHz: wantHz)
            }
        }
        scheduleQuickRefresh()
    }

    @objc private func toggleProMotion() {
        proMotionEnabled.toggle()
        if proMotionEnabled {
            autoRefreshOnBattery = false
            lastAutoRefreshAc = nil
        }
        updateProMotionTimer()
        if proMotionEnabled {
            proMotionTick()
        }
        scheduleQuickRefresh()
    }

    @objc private func selectExtBrightness(_ sender: NSMenuItem) {
        let pct = max(0, min(100, sender.tag))
        ControlBridge.write("ext-brightness", "\(pct)")
        DispatchQueue.main.asyncAfter(deadline: .now() + 2.5) { [weak self] in
            self?.refreshNow(forceMenuUpdate: true)
        }
    }

    @objc private func readExtBrightness() {
        ControlBridge.write("ext-brightness", "read")
        DispatchQueue.main.asyncAfter(deadline: .now() + 2.5) { [weak self] in
            self?.refreshNow(forceMenuUpdate: true)
        }
    }

    @objc private func toggleZeroCopy() {
        let next = (latest.zcEnabled == 1) ? "0" : "1"
        ControlBridge.write("zerocopy", next)
        scheduleQuickRefresh()
    }

    @objc private func toggleHwDrr() {
        let next = (latest.drrEnabled == 1) ? "0" : "1"
        if next == "1" {
            proMotionEnabled = false
            updateProMotionTimer()
        }
        ControlBridge.write("drr", next)
        scheduleQuickRefresh()
    }

    @objc private func toggleVblRelax() {
        let cur = ControlBridge.read("vbl-relax") ?? "auto"
        let next = (cur == "0" || cur == "off") ? "auto" : "0"
        ControlBridge.write("vbl-relax", next)
        scheduleQuickRefresh()
    }

    @objc private func selectCscPreset(_ sender: NSMenuItem) {
        let p = max(0, min(3, sender.tag))
        ControlBridge.write("csc", "\(p)")
        scheduleQuickRefresh()
    }

    @objc private func selectVcnMode(_ sender: NSMenuItem) {
        guard let key = sender.representedObject as? String else { return }
        ControlBridge.write("vcn", key)
        scheduleQuickRefresh()
    }

    @objc private func selectSleepMode(_ sender: NSMenuItem) {
        guard let key = sender.representedObject as? String else { return }
        ControlBridge.write("sleep-mode", key)
        scheduleQuickRefresh()
    }

    @objc private func toggleVcnHud() {
        vcnHud.toggle()
        refreshNow()
    }

    @objc private func selectTitleStyle(_ sender: NSMenuItem) {
        if let st = TitleStyle(rawValue: sender.tag) {
            titleStyle = st
            updateStatusBarTitle()
            updateCheckmarks()
        }
    }

    @objc private func toggleBarPowerSource() {
        preferApuPowerInBar.toggle()
        lastDisplayedStatusW = -1.0
        updateStatusBarTitle()
        updateCheckmarks()
    }

    @objc private func toggleVcnBadge() {
        showVcnBadge.toggle()
        updateStatusBarTitle()
        updateCheckmarks()
    }

    @objc private func repairAll() {
        ControlBridge.write("repair", "repair-all \(Int(Date().timeIntervalSince1970))")
        DispatchQueue.global(qos: .userInitiated).async {
            let p = Process()
            p.executableURL = URL(fileURLWithPath: "/usr/bin/killall")
            p.arguments = ["com.apple.WebKit.GPU", "VTDecoderXPCService", "VTEncoderXPCService"]
            p.standardError = FileHandle.nullDevice
            try? p.run()
            p.waitUntilExit()
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 2.8) { [weak self] in
            self?.refreshNow(forceMenuUpdate: true)
        }
    }

    @objc private func repairVideoHelpers() {
        ControlBridge.write("repair", "repair-vcn \(Int(Date().timeIntervalSince1970))")
        DispatchQueue.global(qos: .userInitiated).async {
            let p = Process()
            p.executableURL = URL(fileURLWithPath: "/usr/bin/killall")
            p.arguments = ["com.apple.WebKit.GPU", "VTDecoderXPCService", "VTEncoderXPCService"]
            p.standardError = FileHandle.nullDevice
            try? p.run()
            p.waitUntilExit()
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 2.5) { [weak self] in
            self?.refreshNow(forceMenuUpdate: true)
        }
    }

    @objc private func triggerPrewarmIcons() {
        prewarmAppIcons(manual: true)
    }

    private func prewarmAppIcons(manual: Bool) {
        if iconPrewarmInFlight { return }
        iconPrewarmInFlight = true
        prewarmIconsItem?.title = "⚡️ 正在预热应用图标缓存…"
        let qos: DispatchQoS.QoSClass = manual ? .userInitiated : .utility
        DispatchQueue.global(qos: qos).async { [weak self] in
            let t0 = CFAbsoluteTimeGetCurrent()
            let fm = FileManager.default
            var appPaths: [String] = []
            for dir in ["/Applications", "/System/Applications", "/System/Applications/Utilities"] {
                if let items = try? fm.contentsOfDirectory(atPath: dir) {
                    for it in items where it.hasSuffix(".app") {
                        appPaths.append("\(dir)/\(it)")
                    }
                }
            }
            let ws = NSWorkspace.shared
            let sizes: [CGFloat] = [64, 128, 256]
            let group = DispatchGroup()
            let sem = DispatchSemaphore(value: 4)
            let q = DispatchQueue(label: "com.ninpia.iconprewarm", qos: manual ? .userInitiated : .utility, attributes: .concurrent)
            for path in appPaths {
                sem.wait()
                group.enter()
                q.async {
                    autoreleasepool {
                        let img = ws.icon(forFile: path)
                        for sz in sizes {
                            var r = NSRect(x: 0, y: 0, width: sz, height: sz)
                            _ = img.cgImage(forProposedRect: &r, context: nil, hints: nil)
                        }
                    }
                    sem.signal()
                    group.leave()
                }
            }
            group.wait()
            let dt = CFAbsoluteTimeGetCurrent() - t0
            let cnt = appPaths.count
            DispatchQueue.main.async {
                guard let self = self else { return }
                self.iconPrewarmInFlight = false
                self.prewarmIconsItem?.title = String(format: "⚡️ 预热应用图标缓存（已缓存 %d 个，%.1fs）", cnt, dt)
            }
        }
    }

    @objc private func repairIcons() {
        ControlBridge.write("repair", "repair-icons \(Int(Date().timeIntervalSince1970))")
        DispatchQueue.main.asyncAfter(deadline: .now() + 3.0) { [weak self] in
            self?.refreshNow(forceMenuUpdate: true)
        }
    }

    @objc private func repairWifi() {
        ControlBridge.write("repair", "repair-wifi \(Int(Date().timeIntervalSince1970))")
        DispatchQueue.main.asyncAfter(deadline: .now() + 2.5) { [weak self] in
            self?.refreshNow(forceMenuUpdate: true)
        }
    }

    @objc private func openReleaseGateCheck() {
        let home = NSHomeDirectory()
        let candidates = [
            "/Users/Shared/ninpia/bin/verify_ninpia.sh",
            "\(home)/Projects/ninpia/scripts/verify_ninpia.sh",
        ]
        let found = candidates.first { FileManager.default.fileExists(atPath: $0) }
            ?? "/Users/Shared/ninpia/bin/verify_ninpia.sh"
        let cmd = "bash \"\(found)\""
        let script = """
        tell application "Terminal"
            activate
            do script "\(cmd.replacingOccurrences(of: "\"", with: "\\\""))"
        end tell
        """
        let p = Process()
        p.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
        p.arguments = ["-e", script]
        try? p.run()
    }

    @objc private func exportDiagnosticsReport() {
        guard !exportDiagInFlight else { return }
        exportDiagInFlight = true
        exportDiagItem?.title = "📦 正在收集诊断日志…"
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let df = DateFormatter()
            df.dateFormat = "yyyyMMdd-HHmmss"
            let stamp = df.string(from: Date())
            let desktop = (NSHomeDirectory() as NSString).appendingPathComponent("Desktop")
            let outPath = (desktop as NSString).appendingPathComponent("ninpia-diag-\(stamp).txt")
            let cmd = """
            {
              echo "=== ninpia Diagnostics Report ($(date '+%F %T %Z')) ==="
              sw_vers 2>/dev/null || true
              uname -a 2>/dev/null || true
              echo ""
              if [ -x /Users/Shared/ninpia/bin/verify_ninpia.sh ]; then
                bash /Users/Shared/ninpia/bin/verify_ninpia.sh 2>&1 || true
              fi
              echo ""
              if [ -x /Users/Shared/ninpia/bin/ninpia_diag.sh ]; then
                bash /Users/Shared/ninpia/bin/ninpia_diag.sh 2>&1 || true
              fi
              echo ""
              echo "=== SPDisplaysDataType ==="
              system_profiler SPDisplaysDataType 2>&1 || true
            } > "\(outPath)"
            """
            let p = Process()
            p.executableURL = URL(fileURLWithPath: "/bin/bash")
            p.arguments = ["-c", cmd]
            try? p.run()
            p.waitUntilExit()
            let ok = FileManager.default.fileExists(atPath: outPath)
            DispatchQueue.main.async {
                guard let self = self else { return }
                self.exportDiagInFlight = false
                if ok {
                    self.exportDiagItem?.title = "📦 已导出诊断包到桌面（点击重新导出）"
                    NSWorkspace.shared.activateFileViewerSelecting([URL(fileURLWithPath: outPath)])
                } else {
                    self.exportDiagItem?.title = "📦 一键导出诊断日志包（导出失败，请重试）"
                }
            }
        }
    }

    @objc private func openPmWatch() {
        let cmd = "while true; do clear; date '+%H:%M:%S'; sysctl debug.ninpia_pm_apu_mw debug.ninpia_pm_socket_mw debug.ninpia_pm_core_mw debug.ninpia_pm_vdd_mw debug.ninpia_pm_soc_mw debug.ninpia_pm_gfxclk debug.ninpia_pm_busy debug.ninpia_pm_gfxoff_state debug.ninpia_fb_drr_stat debug.ninpia_vcn_stat debug.ninpia_s0ix_idle_stat; sleep 1; done"
        let script = """
        tell application "Terminal"
            activate
            do script "\(cmd.replacingOccurrences(of: "\"", with: "\\\""))"
        end tell
        """
        let p = Process()
        p.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
        p.arguments = ["-e", script]
        try? p.run()
    }

    @objc private func toggleLaunchAtLogin() {
        let fm = FileManager.default
        if fm.fileExists(atPath: launchAgentPath) {
            try? fm.removeItem(atPath: launchAgentPath)
        } else {
            let dir = (launchAgentPath as NSString).deletingLastPathComponent
            try? fm.createDirectory(atPath: dir, withIntermediateDirectories: true)
            let plist = """
            <?xml version="1.0" encoding="UTF-8"?>
            <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
            <plist version="1.0">
            <dict>
                <key>Label</key>
                <string>com.ninpia.ninpiabar</string>
                <key>ProgramArguments</key>
                <array>
                    <string>/Applications/NinpiaBar.app/Contents/MacOS/NinpiaBar</string>
                </array>
                <key>RunAtLoad</key>
                <true/>
                <key>KeepAlive</key>
                <false/>
            </dict>
            </plist>
            """
            try? plist.write(toFile: launchAgentPath, atomically: true, encoding: .utf8)
        }
        updateCheckmarks()
    }

    @objc private func quitApp() {
        NSApp.terminate(nil)
    }

    private func scheduleQuickRefresh() {
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.2) { [weak self] in
            self?.refreshNow()
        }
    }
}

// MARK: - Main Entrypoint

let app = NSApplication.shared
app.setActivationPolicy(.accessory)
let delegate = AppDelegate()
app.delegate = delegate
app.run()
