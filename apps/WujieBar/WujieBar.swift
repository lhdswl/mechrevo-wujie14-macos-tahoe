import Cocoa
import CoreGraphics
import IOKit
import IOKit.ps
import Darwin

// Darwin libnotify C bindings (works across Apple XPC sandboxes like VTDecoderXPCService!)
@_silgen_name("notify_register_check")
private func c_notify_register_check(_ name: UnsafePointer<CChar>, _ outToken: UnsafeMutablePointer<Int32>) -> UInt32

@_silgen_name("notify_get_state")
private func c_notify_get_state(_ token: Int32, _ state64: UnsafeMutablePointer<UInt64>) -> UInt32

@_silgen_name("notify_cancel")
private func c_notify_cancel(_ token: Int32) -> UInt32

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
    // SMU / GPU (PhxBringup)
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

    // DCN 3.1.4 Hardware Zero-Copy Scanout (PhxAMDFB VMID15)
    var zcSupported: Bool = false
    var zcEnabled: Int = 0
    var zcFlips: Int = 0
    var zcFaults: Int = 0
    var zcFlipUs: Int = 0

    // VCN 4.0.2 VideoToolbox HW Decode/Encode (PhxBringup build 47 + PhxVADriver)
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
    var dcnS0i3Mask: Int = 0
    var wifiUp: Bool = false
    var staleDriverProcs: [String] = []

    // Computed live VCN activity (populated by VcnRateTracker)
    var vcnRateFps: Double = 0.0
    var vcnActive: Bool = false
    var vcnMeta: VcnLiveMeta = VcnLiveMeta()
    var vcnLastMeta: VcnLiveMeta = VcnLiveMeta()

    // PhxS0ix Sleep Telemetry
    var s0ixReady: Int = 0
    var s0i3Status: Int = 0
    var s0i3LastUs: Int = 0
    var s0ixSleeps: Int = 0

    // CPU CPPC (PhxCPPC)
    var cppcSupported: Int = 0
    var cppcEnabled: Int = 0
    var cppcEpp: Int = -1
    var cppcBoost: Int = 1

    // Battery (AppleSmartBattery raw hardware + IOPowerSources native)
    var battPresent: Bool = false
    var battPct: Int = 0        // Real physical cell % (CurrentCapacity / MaxCapacity)
    var battSysPct: Int = 0     // macOS smoothed % (IOPowerSources)
    var battExternal: Bool = false
    var battCharging: Bool = false
    var battWatts: Double = 0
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

func readBattery(into t: inout Telemetry) {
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

    let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"))
    guard service != 0 else {
        t.battPct = t.battSysPct
        return
    }
    defer { IOObjectRelease(service) }
    var propsRef: Unmanaged<CFMutableDictionary>?
    guard IORegistryEntryCreateCFProperties(service, &propsRef, kCFAllocatorDefault, 0) == KERN_SUCCESS,
          let dict = propsRef?.takeRetainedValue() as? [String: Any] else {
        t.battPct = t.battSysPct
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
    let rawMa = (dict["InstantAmperage"] as? NSNumber)?.int64Value ?? (dict["Amperage"] as? NSNumber)?.int64Value ?? 0
    t.battWatts = Double(mv) * Double(rawMa) / 1_000_000.0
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
        let rc = "com.wujie14.phxvcn.live".withCString { c_notify_register_check($0, &tok) }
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
        let fd = open("/Users/Shared/gpu/ctl/vcn-live", O_RDONLY | O_NOFOLLOW)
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

    func scan(force: Bool) -> [String] {
        let now = Date().timeIntervalSinceReferenceDate
        if !force && (now - lastScanTime) < 30.0 {
            return cachedStale
        }
        lastScanTime = now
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
                   lout.contains("NVMTLDriver.bundle.old.") {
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

func evaluateHealth(_ t: Telemetry) -> HealthReport {
    var items: [HealthCheckItem] = []

    // 1. Metal driver + stale process consistency
    let modeLabel = t.metalIsNative
        ? (t.metalWsNative ? "PhxNativeMetal 全原生（零 Vulkan）" : "PhxNativeMetal（App 模式）")
        : "RADV 备用驱动"
    if !t.staleDriverProcs.isEmpty {
        let who = t.staleDriverProcs.joined(separator: "、")
        items.append(HealthCheckItem(level: .warn, text: "🟡 Metal 驱动：\(modeLabel) · \(who) 仍挂载旧版（点下方一键修复）"))
    } else {
        items.append(HealthCheckItem(level: .ok, text: "🟢 Metal 驱动：\(modeLabel) · 全部进程版本一致"))
    }

    // 2. VCN 4.0.2 VideoToolbox HW Decode/Encode
    if t.vcnUp == 0 {
        items.append(HealthCheckItem(level: .error, text: "🔴 视频硬解 (VCN)：硬件引擎未拉起（点下方一键修复）"))
    } else if !t.vcnBundleInstalled || !t.vcnAv1BundleInstalled {
        items.append(HealthCheckItem(level: .error, text: "🔴 视频硬解 (VCN)：插件包缺失（PhxVADriver/PhxAV1）"))
    } else if t.vcnVaOff {
        items.append(HealthCheckItem(level: .warn, text: "🟡 视频硬解 (VCN)：已手动暂停（当前为软解）"))
    } else if t.vcnStuck > 0 || t.mmvmHasFault {
        items.append(HealthCheckItem(level: .error, text: "🔴 视频硬解 (VCN)：异常卡死=\(t.vcnStuck) MMHUB=\(t.mmvmFaultHex)"))
    } else if t.vcnHevcBoardId == 0 || t.vcnAv1Cap == 0 {
        items.append(HealthCheckItem(level: .warn, text: "🟡 视频硬解 (VCN)：HEVC/AV1 能力开关未完全开启（点下方一键修复）"))
    } else {
        items.append(HealthCheckItem(level: .ok, text: "🟢 视频硬解 (VCN)：H.264 / HEVC / VP9 / AV1 全格式就绪"))
    }

    // 3. DCN 3.1.4 Hardware Zero-Copy
    if !t.zcSupported {
        items.append(HealthCheckItem(level: .warn, text: "🟡 零拷贝送显 (DCN)：内核未上报支持"))
    } else if t.zcFaults > 0 {
        items.append(HealthCheckItem(level: .error, text: "🔴 零拷贝送显 (DCN)：检测到 \(t.zcFaults) 次页表异常，已回退 SSE"))
    } else if t.zcEnabled == 0 {
        items.append(HealthCheckItem(level: .warn, text: "🟡 零拷贝送显 (DCN)：当前已关闭（可点一键修复重新开启）"))
    } else {
        items.append(HealthCheckItem(level: .ok, text: "🟢 零拷贝送显 (DCN)：VMID15 硬件直扫正常（\(t.zcFlipUs) µs · 0 故障）"))
    }

    // 4. GPU Kernel Stability
    if t.hangKills > 0 || t.gcHasFault || t.vmNoMem > 0 || t.vmNoRes > 0 {
        items.append(HealthCheckItem(level: .error, text: "🔴 GPU 内核稳定：卡死恢复 \(t.hangKills) · Fault \(t.gcFaultHex) · 显存不足 \(t.vmNoMem + t.vmNoRes)"))
    } else {
        items.append(HealthCheckItem(level: .ok, text: "🟢 GPU 内核稳定：0 卡死 · 0 VM Fault · 显存页表健康"))
    }

    // 5. Sleep (PhxS0ix)
    let curSleepMode = ControlBridge.read("sleep-mode") ?? "s0i3"
    if t.s0ixReady == 0 {
        items.append(HealthCheckItem(level: .warn, text: "🟡 深度睡眠 (S0i3)：PhxS0ix 未就绪"))
    } else if curSleepMode == "s0i3" && t.dcnS0i3Mask != 127 {
        items.append(HealthCheckItem(level: .warn, text: "🟡 深度睡眠 (S0i3)：dcn_s0i3=\(t.dcnS0i3Mask)（应为 127）"))
    } else {
        items.append(HealthCheckItem(level: .ok, text: "🟢 深度睡眠 (S0i3)：就绪（累计 \(t.s0ixSleeps) 次）"))
    }

    // 6. Wi-Fi & AirDrop
    let awdlMode = ControlBridge.read("awdl") ?? "on"
    if !t.wifiUp {
        items.append(HealthCheckItem(level: .warn, text: "🟡 网络与隔空投送：Wi-Fi (en0) 未开启"))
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

func collectTelemetry(vcnMonitor: VcnMonitor, staleScanner: StaleDriverScanner, forceStaleScan: Bool) -> Telemetry {
    var t = Telemetry()
    t.pmState = sysctlInt("debug.phx_pm_state") ?? 0
    t.socketMw = sysctlInt("debug.phx_pm_socket_mw") ?? 0
    t.socketMwAvg = sysctlInt("debug.phx_pm_socket_mw_avg") ?? 0
    t.coreMwAvg = sysctlInt("debug.phx_pm_core_mw_avg") ?? 0
    t.apuMw = sysctlInt("debug.phx_pm_apu_mw") ?? 0
    t.socMw = sysctlInt("debug.phx_pm_soc_mw") ?? 0
    t.gfxClk = sysctlInt("debug.phx_pm_gfxclk") ?? 0
    t.gfxBusy = sysctlInt("debug.phx_pm_busy") ?? 0
    t.gfxTempC = Double(sysctlInt("debug.phx_pm_gfx_temp") ?? 0) / 100.0
    t.socTempC = Double(sysctlInt("debug.phx_pm_soc_temp") ?? 0) / 100.0
    t.pmMode = sysctlInt("debug.phx_pm_mode") ?? 0
    t.pmGfxMax = sysctlInt("debug.phx_pm_gfx_max") ?? 0
    t.pmErrors = sysctlInt("debug.phx_pm_errors") ?? 0
    if let hangStat = sysctlString("debug.phx_hang_stat"),
       let k = extractIntAfter(hangStat, prefix: "kills=") {
        t.hangKills = k
    } else {
        t.hangKills = sysctlInt("debug.phx_hang_kills") ?? 0
    }
    if let gcStat = sysctlString("debug.phx_gcfault_stat"),
       let fHex = extractHexAfter(gcStat, prefix: "STATUS ") {
        let stripped = fHex.lowercased().hasPrefix("0x") ? String(fHex.dropFirst(2)) : fHex
        if let cleanVal = UInt64(stripped, radix: 16) {
            t.gcHasFault = (cleanVal != 0)
            t.gcFaultHex = cleanVal == 0 ? "0x0" : fHex
        } else {
            t.gcHasFault = true
            t.gcFaultHex = fHex
        }
    }
    if let vmDiag = sysctlString("debug.phx_vm_diag") {
        t.vmNoMem = extractIntAfter(vmDiag, prefix: "bo_nomem=") ?? 0
        t.vmNoRes = extractIntAfter(vmDiag, prefix: "bo_nores=") ?? 0
    }
    t.gfxoffEnabled = sysctlInt("debug.phx_pm_gfxoff") ?? 0
    t.gfxoffState = sysctlInt("debug.phx_pm_gfxoff_state") ?? 0
    t.gfxAllows = sysctlInt("debug.phx_pm_gfx_allows") ?? 0
    t.gfxWakes = sysctlInt("debug.phx_pm_gfx_wakes") ?? 0
    t.cgState = sysctlInt("debug.phx_pm_cg_state") ?? 0
    t.iopOk = sysctlInt("debug.nvaccel_iop_ok") ?? 0

    if let zc = sysctlInt("debug.phxfb_zerocopy") {
        t.zcSupported = true
        t.zcEnabled = zc
        t.zcFlips = sysctlInt("debug.phxfb_zc_flips") ?? 0
        t.zcFaults = sysctlInt("debug.phxfb_zc_faults") ?? 0
        t.zcFlipUs = sysctlInt("debug.phxfb_zc_flip_us") ?? 0
    }

    t.vcnUp = sysctlInt("debug.phxvcn") ?? 0
    t.vcnHevcBoardId = sysctlInt("debug.phx_hevc_boardid") ?? 0
    t.vcnAv1Cap = sysctlInt("debug.phx_av1_cap") ?? 0
    let fm = FileManager.default
    t.vcnBundleInstalled = fm.fileExists(atPath: "/Library/GPUBundles/PhxVADriver.bundle")
    t.vcnAv1BundleInstalled = fm.fileExists(atPath: "/Library/Video/Plug-Ins/PhxAV1VideoDecoder.bundle")
    t.vcnVaOff = fm.fileExists(atPath: "/Library/GPUBundles/phxva-off")
    t.vcnNoEnc = fm.fileExists(atPath: "/Library/GPUBundles/phxva-no-enc")
    if let dst = try? fm.destinationOfSymbolicLink(atPath: "/Library/GPUBundles/NVMTLDriver.bundle") {
        t.metalIsNative = dst.contains("/PhxGPU/Native/NVMTLDriver.bundle")
    }
    t.metalWsNative = fm.fileExists(atPath: "/Users/Shared/gpu/phx-native-windowserver")
    t.dcnS0i3Mask = sysctlInt("debug.phx_pm_dcn_s0i3") ?? 0
    t.staleDriverProcs = staleScanner.scan(force: forceStaleScan)

    if let vcnStat = sysctlString("debug.phxvcn_stat") {
        t.vcnSubmits = extractIntAfter(vcnStat, prefix: "submits ") ?? 0
        t.vcnStuck = extractIntAfter(vcnStat, prefix: "stuck ") ?? 0
        t.vcnLostFences = extractIntAfter(vcnStat, prefix: "lost fences ") ?? 0
        t.vcnLongestPendingMs = extractIntAfter(vcnStat, prefix: "longest pending ") ?? 0
    }
    if let mmStat = sysctlString("debug.phxmmvm_stat") {
        if let fHex = extractHexAfter(mmStat, prefix: "fault status ") {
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

    t.s0ixReady = sysctlInt("debug.phxs0ix_ready") ?? 0
    t.s0i3Status = sysctlInt("debug.phxs0ix_s0i3_status") ?? 0
    t.s0i3LastUs = sysctlInt("debug.phxs0ix_s0i3_last_us") ?? 0
    t.s0ixSleeps = sysctlInt("debug.phxs0ix_sleeps") ?? 0

    t.cppcSupported = sysctlInt("debug.phx_cppc_supported") ?? 0
    t.cppcEnabled = sysctlInt("debug.phx_cppc_enable") ?? 0
    t.cppcEpp = sysctlInt("debug.phx_cppc_epp") ?? -1
    t.cppcBoost = sysctlInt("debug.phx_cppc_boost") ?? 1

    readBattery(into: &t)
    t.wifiUp = isInterfaceUp("en0")
    t.awdlUp = isInterfaceUp("awdl0")
    readDisplay(into: &t)
    return t
}

// MARK: - Refresh Rate Switcher (CoreGraphics, preserves exact current HiDPI resolution!)

func setRefreshRate(targetHz: Double) -> Bool {
    let did = CGMainDisplayID()
    guard let cur = CGDisplayCopyDisplayMode(did) else { return false }
    let opts: CFDictionary = [kCGDisplayShowDuplicateLowResolutionModes as String: kCFBooleanTrue!] as CFDictionary
    guard let modes = CGDisplayCopyAllDisplayModes(did, opts) as? [CGDisplayMode] else { return false }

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
    guard CGConfigureDisplayWithDisplayMode(cfg, did, chosen, nil) == .success else {
        CGCancelDisplayConfiguration(cfg)
        return false
    }
    if CGCompleteDisplayConfiguration(cfg, .permanently) != .success {
        CGCancelDisplayConfiguration(cfg)
        return false
    }
    return true
}

// MARK: - Root Control Bridge (/Users/Shared/gpu/ctl/)

enum ControlBridge {
    static let ctlDir = "/Users/Shared/gpu/ctl"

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
            format: "780M %dMHz (%d%%) · %.0f°C · 整芯 %.1fW · %@",
            t.gfxClk, t.gfxBusy, tempC, apuW, zcStr
        )
    }
}

// MARK: - Crisp Native Telemetry Header View (adapts to Dark/Light Mode)

final class TelemetryCardView: NSView {
    private let titleLabel = NSTextField(labelWithString: "WUJIE 14 · 7840HS / Radeon 780M")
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

        let keys = ["整芯 / 核心功耗", "780M 核显 / 温度", "VCN 硬解观察", "电池 / 实时功率", "显示 / CPPC"]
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
        let mtlTag = t.metalIsNative ? "原生 Metal 3" : "RADV Metal"
        subtitleLabel.stringValue = String(format: "%@ · GFXOFF=%@ · %@ · 错 %d",
                                           mtlTag,
                                           t.gfxoffEnabled == 1 ? (t.gfxoffState == 1 ? "休眠" : "启") : "关",
                                           zcBadge,
                                           totalErrs)

        gridLabels[0][1].stringValue = String(format: "%.1fW  (核 %.1fW · SoC %.1fW)", apuW, coreW, socW)
        gridLabels[1][1].stringValue = String(format: "%d MHz (%d%%) · %.0f°C", t.gfxClk, t.gfxBusy, tempC)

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
            let wStr = abs(t.battWatts) >= 0.1 ? String(format: " %+.1fW", t.battWatts) : ""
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

        let eppText = t.cppcEnabled == 1 ? "EPP \(t.cppcEpp)" : "CPPC关"
        let boostText = t.cppcBoost == 1 ? "睿频开" : "睿频关"
        let hzInt = Int(round(t.displayHz))
        gridLabels[4][1].stringValue = "\(t.displayWidth)×\(t.displayHeight) @ \(hzInt)Hz · \(eppText) \(boostText)"

        let airStr = t.awdlUp ? "AirDrop ✓" : "AirDrop ✗"
        let cgStr = t.cgState == 1 ? "门控 ✓" : "门控 ✗"
        let vcnStr: String
        if t.vcnUp == 1 && t.vcnBundleInstalled && !t.vcnVaOff {
            vcnStr = t.vcnNoEnc ? "VCN 仅硬解 ✓" : "H264/HEVC/VP9/AV1 ✓"
        } else if t.vcnUp == 1 && t.vcnVaOff {
            vcnStr = "VCN 已暂停"
        } else {
            vcnStr = "VCN ✗"
        }
        statusFooter.stringValue = "\(airStr)  ·  \(cgStr)  ·  \(vcnStr)"
    }
}

// MARK: - Crisp Vector Menu Bar Template Icon (Wujie ∞ + Bolt, adapts to Dark/Light Mode)

func makeWujieMenuBarIcon() -> NSImage {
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
    private let cardView = TelemetryCardView(frame: NSRect(x: 0, y: 0, width: 332, height: 172))
    private let vcnMonitor = VcnMonitor()
    private let staleScanner = StaleDriverScanner()
    private let telemetryQueue = DispatchQueue(label: "com.wujie14.wujiebar.telemetry", qos: .utility)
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

    private var cppcItems: [String: NSMenuItem] = [:]
    private var boostItem: NSMenuItem!

    private var gfxoffItem: NSMenuItem!
    private var gpuCapItems: [String: NSMenuItem] = [:]

    private var hz120Item: NSMenuItem!
    private var hz60Item: NSMenuItem!
    private var zeroCopyItem: NSMenuItem!

    private var vcnLiveStatusItem: NSMenuItem!
    private var vcnKernelHealthItem: NSMenuItem!
    private var vcnCodecMatrixItem: NSMenuItem!
    private var vcnHudMenuItem: NSMenuItem!
    private var vcnHudTopItem: NSMenuItem!
    private var vcnItems: [String: NSMenuItem] = [:]
    private var sleepStatusItem: NSMenuItem!
    private var sleepItems: [String: NSMenuItem] = [:]

    private var styleItems: [TitleStyle: NSMenuItem] = [:]
    private var vcnBadgeItem: NSMenuItem!
    private var loginItem: NSMenuItem!

    private var titleStyle: TitleStyle {
        get { TitleStyle(rawValue: UserDefaults.standard.integer(forKey: "titleStyleV2")) ?? .powerAndBattery }
        set { UserDefaults.standard.set(newValue.rawValue, forKey: "titleStyleV2") }
    }

    private var showVcnBadge: Bool {
        get {
            if UserDefaults.standard.object(forKey: "showVcnBadgeV1") == nil { return true }
            return UserDefaults.standard.bool(forKey: "showVcnBadgeV1")
        }
        set { UserDefaults.standard.set(newValue, forKey: "showVcnBadgeV1") }
    }

    private let launchAgentPath = (NSHomeDirectory() as NSString).appendingPathComponent("Library/LaunchAgents/com.wujie14.wujiebar.plist")

    func applicationDidFinishLaunching(_ notification: Notification) {
        statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        if let btn = statusItem.button {
            btn.image = makeWujieMenuBarIcon()
            btn.imagePosition = .imageLeading
            btn.font = NSFont.monospacedDigitSystemFont(ofSize: 12, weight: .medium)
            btn.title = " --W --%"
        }

        vcnHud.onVisibilityChanged = { [weak self] _ in
            self?.updateTimerCadence()
            self?.updateCheckmarks()
        }

        buildMenu()
        menu.delegate = self
        statusItem.menu = menu

        refreshNow()
        rescheduleTimer(interval: 2.0)
    }

    private func rescheduleTimer(interval: TimeInterval) {
        if timer != nil && abs(currentInterval - interval) < 0.05 { return }
        timer?.invalidate()
        currentInterval = interval
        let t = Timer(timeInterval: interval, repeats: true) { [weak self] _ in
            self?.refreshNow()
        }
        RunLoop.main.add(t, forMode: .common)
        self.timer = t
    }

    private func updateTimerCadence() {
        let fast = menuIsOpen || vcnHud.isVisible
        rescheduleTimer(interval: fast ? 1.0 : 2.0)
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

        healthParentItem = NSMenuItem(title: "🟢 系统驱动体检：检测中…", action: nil, keyEquivalent: "")
        healthParentItem.submenu = healthSub
        menu.addItem(healthParentItem)
        menu.addItem(.separator())

        // 2. Quick Presets
        let presetHeader = NSMenuItem(title: "一键场景切换（免输密码）", action: nil, keyEquivalent: "")
        presetHeader.isEnabled = false
        menu.addItem(presetHeader)

        presetEcoItem = NSMenuItem(title: "🍃 超级续航（省电EPP + 关睿频 + 800MHz + 60Hz）", action: #selector(applyPresetEco), keyEquivalent: "")
        presetEcoItem.target = self
        menu.addItem(presetEcoItem)

        presetBalItem = NSMenuItem(title: "⚖️ 智能均衡（自动EPP + 原厂核显 + GFXOFF + 120Hz）", action: #selector(applyPresetBalanced), keyEquivalent: "")
        presetBalItem.target = self
        menu.addItem(presetBalItem)

        presetPerfItem = NSMenuItem(title: "🚀 满血性能（性能EPP 0 + 睿频 + 120Hz）", action: #selector(applyPresetPerf), keyEquivalent: "")
        presetPerfItem.target = self
        menu.addItem(presetPerfItem)

        menu.addItem(.separator())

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
            ("auto", "原厂自动（800–2700 MHz，推荐）"),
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
        let gpuParent = NSMenuItem(title: "780M 核显电源与频率", action: nil, keyEquivalent: "")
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

        dispSub.addItem(.separator())
        zeroCopyItem = NSMenuItem(title: "⚡ DCN 3.1.4 硬件零拷贝送显（低延迟/省电）", action: #selector(toggleZeroCopy), keyEquivalent: "")
        zeroCopyItem.target = self
        dispSub.addItem(zeroCopyItem)

        let dispParent = NSMenuItem(title: "屏幕刷新率与零拷贝送显（PhxAMDFB）", action: nil, keyEquivalent: "")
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
            ("full", "🎬 完整启用（H.264 / HEVC 8&10b / VP9 硬解+编）"),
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

        // 5b. Sleep Mode Submenu (PhxS0ix + local.phxs0ixd)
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
        let sleepParent = NSMenuItem(title: "睡眠模式（PhxS0ix）", action: nil, keyEquivalent: "")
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

        loginItem = NSMenuItem(title: "开机自动启动 WujieBar", action: #selector(toggleLaunchAtLogin), keyEquivalent: "")
        loginItem.target = self
        menu.addItem(loginItem)

        menu.addItem(.separator())

        let quitItem = NSMenuItem(title: "退出 WujieBar", action: #selector(quitApp), keyEquivalent: "q")
        quitItem.target = self
        menu.addItem(quitItem)
    }

    private func refreshNow(forceMenuUpdate: Bool = false) {
        guard !telemetryInFlight else { return }
        telemetryInFlight = true
        let mon = self.vcnMonitor
        let scanner = self.staleScanner
        telemetryQueue.async { [weak self] in
            let snap = collectTelemetry(vcnMonitor: mon, staleScanner: scanner, forceStaleScan: forceMenuUpdate)
            let hist = mon.history
            DispatchQueue.main.async {
                guard let self = self else { return }
                self.telemetryInFlight = false
                self.latest = snap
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
        let liveW = (!latest.battExternal && abs(latest.battWatts) >= 0.5) ? abs(latest.battWatts) : apuW
        let tempC = Int(round(latest.gfxTempC > 0 ? latest.gfxTempC : latest.socTempC))
        let chgTag = latest.battCharging ? "⚡" : ""
        let vcnBadge = (showVcnBadge && latest.vcnActive) ? " 🎬" : ""
        let health = evaluateHealth(latest)
        let warnBadge = (health.worstLevel == .ok) ? "" : " ⚠️"

        switch titleStyle {
        case .powerAndBattery:
            btn.imagePosition = .imageLeading
            btn.title = String(format: " %.1fW %@%d%%%@%@", liveW, chgTag, latest.battPct, vcnBadge, warnBadge)
        case .powerAndVcn:
            btn.imagePosition = .imageLeading
            if latest.vcnActive {
                let cTag = latest.vcnMeta.codec.isEmpty ? "" : "\(latest.vcnMeta.codec) "
                btn.title = String(format: " %.1fW 🎬%@%.0ff%@", liveW, cTag, latest.vcnRateFps, warnBadge)
            } else {
                btn.title = String(format: " %.1fW VCN待机%@", liveW, warnBadge)
            }
        case .powerAndTemp:
            btn.imagePosition = .imageLeading
            btn.title = String(format: " %.1fW %d°%@%@", liveW, tempC, vcnBadge, warnBadge)
        case .powerAndGpu:
            btn.imagePosition = .imageLeading
            btn.title = String(format: " %.1fW %dM%@%@", liveW, latest.gfxClk, vcnBadge, warnBadge)
        case .powerOnly:
            btn.imagePosition = .imageLeading
            btn.title = String(format: " %.1fW%@%@", liveW, vcnBadge, warnBadge)
        case .iconOnly:
            btn.imagePosition = warnBadge.isEmpty ? .imageOnly : .imageLeading
            btn.title = warnBadge
        }
    }

    private func updateCheckmarks() {
        let health = evaluateHealth(latest)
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
        let curCppcMode = ControlBridge.read("cppc-mode") ?? "auto"
        for (k, item) in cppcItems {
            item.state = (k == curCppcMode) ? .on : .off
        }
        boostItem.state = (latest.cppcBoost == 1) ? .on : .off
        gfxoffItem.state = (latest.gfxoffEnabled == 1) ? .on : .off

        let curGpuCap = ControlBridge.read("gpu-cap") ?? "auto"
        for (k, item) in gpuCapItems {
            item.state = (k == curGpuCap) ? .on : .off
        }

        let hz = Int(round(latest.displayHz))
        hz120Item.state = (hz >= 100) ? .on : .off
        hz60Item.state = (hz > 0 && hz < 90) ? .on : .off

        zeroCopyItem.isEnabled = latest.zcSupported
        zeroCopyItem.state = (latest.zcSupported && latest.zcEnabled == 1) ? .on : .off
        if latest.zcSupported && latest.zcEnabled == 1 {
            zeroCopyItem.title = String(format: "⚡ DCN 3.1.4 硬件零拷贝送显（当前 %d µs · %d 帧）", latest.zcFlipUs, latest.zcFlips)
        } else {
            zeroCopyItem.title = "⚡ DCN 3.1.4 硬件零拷贝送显（当前已关闭 / SSE 兜底）"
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
            sleepStatusItem.title = "状态：PhxS0ix 未加载"
        } else if latest.s0ixSleeps > 0 {
            let sec = Double(latest.s0i3LastUs) / 1_000_000.0
            let tag = (latest.s0i3Status == 1) ? String(format: "真 S0i3 %.1fs", sec) : "浅睡唤醒"
            sleepStatusItem.title = "状态：上次 \(tag) · 累计 \(latest.s0ixSleeps) 次"
        } else {
            sleepStatusItem.title = "状态：PhxS0ix 已就绪（合盖/短按电源键入睡）"
        }
        for (k, item) in sleepItems {
            item.isEnabled = (latest.s0ixReady == 1 || k == "display")
            item.state = (k == curSleepMode) ? .on : .off
        }

        // Preset checkmarks
        presetEcoItem.state = (curCppcMode == "epp 224" || curCppcMode == "epp 255") && latest.cppcBoost == 0 && curGpuCap == "silent" && hz > 0 && hz < 90 ? .on : .off
        presetBalItem.state = (curCppcMode == "auto") && latest.cppcBoost == 1 && curGpuCap == "auto" && latest.gfxoffEnabled == 1 && hz >= 100 ? .on : .off
        presetPerfItem.state = (curCppcMode == "epp 0") && latest.cppcBoost == 1 && curGpuCap == "max" && hz >= 100 ? .on : .off

        for (st, item) in styleItems {
            item.state = (st == titleStyle) ? .on : .off
        }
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
        ControlBridge.write("cppc-mode", "epp 224")
        ControlBridge.write("cppc-boost", "0")
        ControlBridge.write("gfxoff", "1")
        ControlBridge.write("gpu-cap", "silent")
        _ = setRefreshRate(targetHz: 60.0)
        scheduleQuickRefresh()
    }

    @objc private func applyPresetBalanced() {
        ControlBridge.write("cppc-mode", "auto")
        ControlBridge.write("cppc-boost", "1")
        ControlBridge.write("gfxoff", "1")
        ControlBridge.write("gpu-cap", "auto")
        _ = setRefreshRate(targetHz: 120.0)
        scheduleQuickRefresh()
    }

    @objc private func applyPresetPerf() {
        ControlBridge.write("cppc-mode", "epp 0")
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
        _ = setRefreshRate(targetHz: 120.0)
        scheduleQuickRefresh()
    }

    @objc private func set60Hz() {
        _ = setRefreshRate(targetHz: 60.0)
        scheduleQuickRefresh()
    }

    @objc private func toggleZeroCopy() {
        let next = (latest.zcEnabled == 1) ? "0" : "1"
        ControlBridge.write("zerocopy", next)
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
            "/Users/Shared/gpu/verify_native_metal_release.sh",
            "\(home)/Projects/nullarc-wujie14/scripts/macos/verify_native_metal_release.sh",
            "\(home)/mechrevo-wujie14-macos-tahoe/scripts/macos/verify_native_metal_release.sh",
        ]
        let found = candidates.first { FileManager.default.fileExists(atPath: $0) }
            ?? "/Users/Shared/gpu/verify_native_metal_release.sh"
        let cmd = "bash \"\(found)\" --quick"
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

    @objc private func openPmWatch() {
        let script = """
        tell application "Terminal"
            activate
            do script "bash /Users/Shared/gpu/phxctl/pmwatch.sh"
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
                <string>com.wujie14.wujiebar</string>
                <key>ProgramArguments</key>
                <array>
                    <string>/Applications/WujieBar.app/Contents/MacOS/WujieBar</string>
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
