import Foundation
import Dispatch
import IOKit
#if canImport(GarnetCore)
import GarnetCore
#endif

private struct FanCurvePointJSON: Encodable {
    let tempC: Int
    let pwmPct: Int
}

private struct FanOdStatusJSON: Encodable {
    let version: UInt32
    let fanCurveSupported: Bool
    let zeroRpmSupported: Bool
    let pptSupported: Bool
    let fanCustomCurve: Bool
    let curve: [FanCurvePointJSON]
    let limitTempMinC: Int
    let limitTempMaxC: Int
    let limitPwmMin: Int
    let limitPwmMax: Int
    let zeroRpmEnable: Bool
    let zeroRpmStopTempC: Int
    let zeroRpmHysteresisC: Int
    let baselineZeroRpmStopTempC: Int
    let pptActive: Bool
    let pptAllowed: Bool
    let pptOffsetPct: Int
    let pptMinPct: Int
    let pptMaxPct: Int
    let pptBaselinePct: Int
    let socketPowerW: UInt32
    let boardPowerW: UInt32
    let s3ReapplyCount: UInt32
    let smuVersion: String
    let smuDriverIfVersion: UInt32
}

private struct FanStatusJSON: Encodable {
    let version: UInt32
    let mode: String
    let source: String
    let userPct: UInt32
    let appliedMinPct: UInt32
    let limitMinPct: UInt32
    let limitMaxPct: UInt32
    let overrideActive: Bool
    let allowed: Bool
    let fanRPM: UInt32
    let fanPWMPct: UInt32
    let reason: String
    let overdrive: FanOdStatusJSON?
}

enum FanCLI {
    static func run(args: [String]) -> Int32 {
        guard let sub = args.first else {
            printUsage()
            return 2
        }
        if sub == "-h" || sub == "--help" || sub == "help" {
            printUsage()
            return 0
        }
        let rest = Array(args.dropFirst())
        switch sub {
        case "status":
            return runStatus(rest)
        case "set":
            return runSet(rest)
        case "curve":
            return runCurve(rest)
        case "zero-rpm":
            return runZeroRpm(rest)
        case "ppt":
            return runPpt(rest)
        case "auto":
            return runAuto(rest)
        case "reset":
            return runResetStock(rest)
        default:
            fputs("garnetctl fan: unknown subcommand '\(sub)'\n", stderr)
            printUsage()
            return 2
        }
    }

    static func runPptCommand(args: [String]) -> Int32 {
        guard let first = args.first else {
            return runStatus([])
        }
        if first == "-h" || first == "--help" || first == "help" {
            printUsage()
            return 0
        }
        if first == "status" {
            return runStatus(Array(args.dropFirst()))
        }
        return runPpt(args)
    }

    private static func printUsage() {
        print("Usage:")
        print("  garnetctl fan status [--json]")
        print("  garnetctl fan set <0-100>% [--lease]")
        print("  garnetctl fan curve <t1:p1,t2:p2,t3:p3,t4:p4,t5:p5> [--zero-rpm on|off] [--stop-temp <C>] [--hysteresis <C>] [--lease]")
        print("  garnetctl fan zero-rpm <on|off> [--stop-temp <C>] [--hysteresis <C>]")
        print("  garnetctl fan ppt <signed-pct>% | reset")
        print("  garnetctl fan auto")
        print("  garnetctl fan reset")
    }

    private static func openDriverClient() -> io_connect_t? {
        let svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("GarnetDriver"))
        if svc == IO_OBJECT_NULL {
            fputs("garnetctl fan: GarnetDriver service not found\n", stderr)
            return nil
        }
        defer { IOObjectRelease(svc) }

        var conn: io_connect_t = 0
        let openRc = IOServiceOpen(svc, mach_task_self_, 0, &conn)
        if openRc != KERN_SUCCESS {
            fputs("garnetctl fan: failed to open GarnetDriver user client (requires root/admin)\n", stderr)
            return nil
        }
        return conn
    }

    private static func queryFanState(conn: io_connect_t) -> RDNA4FanStateSnapshot? {
        var outBuf = [UInt8](repeating: 0, count: GarnetFanControl.fanStateStructSize)
        var outSize = outBuf.count
        let rc = outBuf.withUnsafeMutableBytes { raw -> kern_return_t in
            IOConnectCallStructMethod(conn, GarnetFanControl.selFanGet, nil, 0, raw.baseAddress, &outSize)
        }
        guard rc == KERN_SUCCESS else {
            fputs("garnetctl fan: kGarnetUcFanGet failed (0x\(String(UInt32(bitPattern: rc), radix: 16)))\n", stderr)
            return nil
        }
        guard outSize >= GarnetFanControl.fanStateStructSize,
              let state = GarnetFanControl.decodeFanState(outBuf) else {
            fputs("garnetctl fan: unexpected RDNA4FanState payload size (\(outSize) bytes)\n", stderr)
            return nil
        }
        return state
    }

    private static func submitFanRequest(
        conn: io_connect_t,
        mode: GarnetFanMode,
        pct: Int,
        lease: Bool
    ) -> RDNA4FanStateSnapshot? {
        let reqBuf = GarnetFanControl.encodeFanRequest(mode: mode, pct: pct, lease: lease)
        var outBuf = [UInt8](repeating: 0, count: GarnetFanControl.fanStateStructSize)
        var outSize = outBuf.count
        let rc = reqBuf.withUnsafeBytes { inRaw -> kern_return_t in
            outBuf.withUnsafeMutableBytes { outRaw -> kern_return_t in
                IOConnectCallStructMethod(
                    conn,
                    GarnetFanControl.selFanSet,
                    inRaw.baseAddress,
                    reqBuf.count,
                    outRaw.baseAddress,
                    &outSize
                )
            }
        }
        guard rc == KERN_SUCCESS else {
            fputs("garnetctl fan: kGarnetUcFanSet failed (0x\(String(UInt32(bitPattern: rc), radix: 16)))\n", stderr)
            return nil
        }
        guard outSize >= GarnetFanControl.fanStateStructSize,
              let state = GarnetFanControl.decodeFanState(outBuf) else {
            fputs("garnetctl fan: unexpected RDNA4FanState response size (\(outSize) bytes)\n", stderr)
            return nil
        }
        return state
    }

    private static func queryOdState(conn: io_connect_t, silent: Bool = false) -> RDNA4OdStateSnapshot? {
        var outBuf = [UInt8](repeating: 0, count: GarnetFanControl.odStateStructSize)
        var outSize = outBuf.count
        let rc = outBuf.withUnsafeMutableBytes { raw -> kern_return_t in
            IOConnectCallStructMethod(conn, GarnetFanControl.selOdGet, nil, 0, raw.baseAddress, &outSize)
        }
        guard rc == KERN_SUCCESS else {
            if !silent {
                fputs("garnetctl fan: kGarnetUcOdGet failed (0x\(String(UInt32(bitPattern: rc), radix: 16)))\n", stderr)
            }
            return nil
        }
        guard outSize >= GarnetFanControl.odStateStructSize,
              let state = GarnetFanControl.decodeOdState(outBuf) else {
            if !silent {
                fputs("garnetctl fan: unexpected RDNA4OdState payload size (\(outSize) bytes)\n", stderr)
            }
            return nil
        }
        return state
    }

    private static func submitOdRequest(conn: io_connect_t, reqBuf: [UInt8]) -> RDNA4OdStateSnapshot? {
        var outBuf = [UInt8](repeating: 0, count: GarnetFanControl.odStateStructSize)
        var outSize = outBuf.count
        let rc = reqBuf.withUnsafeBytes { inRaw -> kern_return_t in
            outBuf.withUnsafeMutableBytes { outRaw -> kern_return_t in
                IOConnectCallStructMethod(
                    conn,
                    GarnetFanControl.selOdSet,
                    inRaw.baseAddress,
                    reqBuf.count,
                    outRaw.baseAddress,
                    &outSize
                )
            }
        }
        guard rc == KERN_SUCCESS else {
            fputs("garnetctl fan: kGarnetUcOdSet failed (0x\(String(UInt32(bitPattern: rc), radix: 16)))\n", stderr)
            return nil
        }
        guard outSize >= GarnetFanControl.odStateStructSize,
              let state = GarnetFanControl.decodeOdState(outBuf) else {
            fputs("garnetctl fan: unexpected RDNA4OdState response size (\(outSize) bytes)\n", stderr)
            return nil
        }
        return state
    }

    private static func holdLeaseUntilSignal() {
        print("Holding session lease; press Ctrl-C to release and restore defaults.")
        fflush(stdout)
        signal(SIGINT, SIG_IGN)
        signal(SIGTERM, SIG_IGN)
        let sigQueue = DispatchQueue.global(qos: .userInitiated)
        let sigIntSrc = DispatchSource.makeSignalSource(signal: SIGINT, queue: sigQueue)
        let sigTermSrc = DispatchSource.makeSignalSource(signal: SIGTERM, queue: sigQueue)
        let stopSem = DispatchSemaphore(value: 0)
        sigIntSrc.setEventHandler { stopSem.signal() }
        sigTermSrc.setEventHandler { stopSem.signal() }
        sigIntSrc.resume()
        sigTermSrc.resume()
        stopSem.wait()
        sigIntSrc.cancel()
        sigTermSrc.cancel()
        print("Releasing lease.")
    }

    private static func runStatus(_ args: [String]) -> Int32 {
        var jsonOut = false
        for a in args {
            if a == "--json" {
                jsonOut = true
            } else if a == "-h" || a == "--help" {
                printUsage()
                return 0
            } else {
                fputs("garnetctl fan status: unknown argument '\(a)'\n", stderr)
                return 2
            }
        }

        guard let conn = openDriverClient() else { return 1 }
        defer { IOServiceClose(conn) }
        guard let st = queryFanState(conn: conn) else { return 1 }
        let od = queryOdState(conn: conn, silent: true)

        if jsonOut {
            let odJson: FanOdStatusJSON? = od.map { o in
                FanOdStatusJSON(
                    version: o.version,
                    fanCurveSupported: o.fanCurveSupported,
                    zeroRpmSupported: o.zeroRpmSupported,
                    pptSupported: o.pptSupported,
                    fanCustomCurve: o.fanCustomCurve,
                    curve: o.curvePoints.map { FanCurvePointJSON(tempC: $0.tempC, pwmPct: $0.pwmPct) },
                    limitTempMinC: o.limitTempMinC,
                    limitTempMaxC: o.limitTempMaxC,
                    limitPwmMin: o.limitPwmMin,
                    limitPwmMax: o.limitPwmMax,
                    zeroRpmEnable: o.zeroRpmEnable,
                    zeroRpmStopTempC: o.zeroRpmStopTempC,
                    zeroRpmHysteresisC: o.zeroRpmHysteresisC,
                    baselineZeroRpmStopTempC: o.baselineZeroRpmStopTempC,
                    pptActive: o.pptActive,
                    pptAllowed: o.pptAllowed,
                    pptOffsetPct: o.pptOffsetPct,
                    pptMinPct: o.pptMinPct,
                    pptMaxPct: o.pptMaxPct,
                    pptBaselinePct: o.pptBaselinePct,
                    socketPowerW: o.socketPowerW,
                    boardPowerW: o.boardPowerW,
                    s3ReapplyCount: o.s3ReapplyCount,
                    smuVersion: o.smuVersionLabel,
                    smuDriverIfVersion: o.smuDriverIfVersion
                )
            }
            let payload = FanStatusJSON(
                version: st.version,
                mode: st.modeEnum.key,
                source: st.sourceEnum.key,
                userPct: st.userPct,
                appliedMinPct: st.appliedMinPct,
                limitMinPct: st.limitMinPct,
                limitMaxPct: st.limitMaxPct,
                overrideActive: st.overrideActive,
                allowed: st.allowed,
                fanRPM: st.fanRPM,
                fanPWMPct: st.fanPWMPct,
                reason: st.reasonDescription,
                overdrive: odJson
            )
            let enc = JSONEncoder()
            enc.outputFormatting = [.prettyPrinted, .sortedKeys]
            if let data = try? enc.encode(payload), let str = String(data: data, encoding: .utf8) {
                print(str)
            }
            return 0
        }

        print("Fan Control: \(st.allowed ? "enabled" : "read-only (\(st.reasonDescription))")")
        print("Mode: \(st.modeEnum.displayLabel) | Source: \(st.sourceEnum.key) | Override: \(st.overrideActive)")
        print("Speed: \(st.fanRPM) RPM (\(st.fanPWMPct)% PWM) | User Target: \(st.userPct)% | Applied Floor Min: \(st.appliedMinPct)%")
        print("Limits: \(st.limitMinPct)%..\(st.limitMaxPct)% PWM (ABI v\(st.version))")
        if let od {
            let curveStr = od.curvePoints.map { "\($0.tempC)C:\($0.pwmPct)%" }.joined(separator: ", ")
            print("5-Point Curve (\(od.fanCustomCurve ? "custom" : "firmware/floor")): \(curveStr) | Temp Limits: \(od.limitTempMinC)..\(od.limitTempMaxC)C")
            print("Zero-RPM: \(od.zeroRpmSupported ? (od.zeroRpmEnable ? "on" : "off") : "unsupported") | Stop Temp: \(od.zeroRpmStopTempC)C (stock \(od.baselineZeroRpmStopTempC)C) | Hysteresis: \(od.zeroRpmHysteresisC)C")
            if od.pptSupported {
                let prefix = od.pptOffsetPct > 0 ? "+" : ""
                print("PPT Limit: \(od.pptAllowed ? "enabled" : "read-only") | Active: \(od.pptActive ? "custom (\(prefix)\(od.pptOffsetPct)%)" : "stock (\(od.pptBaselinePct)%)") | Hardware Bounds: \(od.pptMinPct)%..+\(od.pptMaxPct)%")
            } else {
                print("PPT Limit: unsupported by hardware OverDrive table")
            }
            print("Live Power: Socket \(od.socketPowerW) W | Board \(od.boardPowerW) W | SMU: \(od.smuVersionLabel) IF 0x\(String(od.smuDriverIfVersion, radix: 16)) | S3 Re-applies: \(od.s3ReapplyCount)")
        }
        return 0
    }

    private static func runSet(_ args: [String]) -> Int32 {
        var targetRaw: String?
        var lease = false
        for a in args {
            if a == "--lease" {
                lease = true
            } else if a == "-h" || a == "--help" {
                printUsage()
                return 0
            } else if a.hasPrefix("--") {
                fputs("garnetctl fan set: unknown flag '\(a)'\n", stderr)
                return 2
            } else if targetRaw == nil {
                targetRaw = a
            } else {
                fputs("garnetctl fan set: unexpected argument '\(a)'\n", stderr)
                return 2
            }
        }
        guard let raw = targetRaw else {
            fputs("garnetctl fan set: missing target percentage (for example: garnetctl fan set 50%)\n", stderr)
            return 2
        }

        let env = HostEnvironment(sysRoot: URL(fileURLWithPath: "/"), runner: ProcessCommandRunner())
        let regSnap = GarnetFanControl.readSnapshot(env: env)
        let parsed: ParsedFanTarget
        do {
            parsed = try GarnetFanControl.parseFanTarget(raw, observedMaxRPM: regSnap.observedMaxRPM)
        } catch {
            fputs("garnetctl fan set: \(error.localizedDescription)\n", stderr)
            return 2
        }

        guard let conn = openDriverClient() else { return 1 }
        defer { IOServiceClose(conn) }

        let requestedMode: GarnetFanMode = (parsed.pwmPct == 0) ? .auto : .manual
        guard let st = submitFanRequest(conn: conn, mode: requestedMode, pct: parsed.pwmPct, lease: lease) else {
            return 1
        }

        if parsed.approximateFromRPM, let reqRPM = parsed.requestedRPM, let maxRPM = parsed.referenceMaxRPM {
            print("Converted \(reqRPM) RPM to approx. \(parsed.pwmPct)% PWM (约 \(parsed.pwmPct)%, reference max \(maxRPM) RPM).")
        }
        if parsed.pwmPct == 0 {
            print("Applied 0% (AUTO + firmware Zero-RPM) | Mode: \(st.modeEnum.key) | Speed: \(st.fanRPM) RPM (\(st.fanPWMPct)%)")
        } else {
            print("Applied \(st.userPct)% PWM (floor min \(st.appliedMinPct)%) | Mode: \(st.modeEnum.key) | Speed: \(st.fanRPM) RPM (\(st.fanPWMPct)%)")
        }

        if lease {
            holdLeaseUntilSignal()
        }
        return 0
    }

    private static func runCurve(_ args: [String]) -> Int32 {
        var curveRaw: String?
        var zeroRpmOpt: Bool?
        var stopTempOpt: Int?
        var hystOpt: Int?
        var lease = false
        var i = 0
        while i < args.count {
            let a = args[i]
            if a == "-h" || a == "--help" {
                printUsage()
                return 0
            } else if a == "--lease" {
                lease = true
                i += 1
            } else if a == "--zero-rpm" {
                guard i + 1 < args.count else {
                    fputs("garnetctl fan curve: --zero-rpm requires on or off\n", stderr)
                    return 2
                }
                switch args[i + 1].lowercased() {
                case "on", "1", "true": zeroRpmOpt = true
                case "off", "0", "false": zeroRpmOpt = false
                default:
                    fputs("garnetctl fan curve: --zero-rpm must be on or off\n", stderr)
                    return 2
                }
                i += 2
            } else if a == "--stop-temp" {
                guard i + 1 < args.count, let v = Int(args[i + 1]) else {
                    fputs("garnetctl fan curve: --stop-temp requires an integer temperature in C\n", stderr)
                    return 2
                }
                stopTempOpt = v
                i += 2
            } else if a == "--hysteresis" {
                guard i + 1 < args.count, let v = Int(args[i + 1]) else {
                    fputs("garnetctl fan curve: --hysteresis requires an integer value in C\n", stderr)
                    return 2
                }
                hystOpt = v
                i += 2
            } else if a.hasPrefix("--") {
                fputs("garnetctl fan curve: unknown flag '\(a)'\n", stderr)
                return 2
            } else if curveRaw == nil {
                curveRaw = a
                i += 1
            } else {
                fputs("garnetctl fan curve: unexpected argument '\(a)'\n", stderr)
                return 2
            }
        }
        guard let raw = curveRaw else {
            fputs("garnetctl fan curve: missing 5-point curve spec (for example: 40:25,55:35,70:55,80:75,90:100)\n", stderr)
            return 2
        }

        let curve: GarnetFanCurve
        do {
            curve = try GarnetFanControl.parseFanCurveSpec(raw)
        } catch {
            fputs("garnetctl fan curve: \(error.localizedDescription)\n", stderr)
            return 2
        }

        guard let conn = openDriverClient() else { return 1 }
        defer { IOServiceClose(conn) }
        guard let live = queryOdState(conn: conn) else { return 1 }
        guard live.allowed && live.fanCurveSupported else {
            fputs("garnetctl fan curve: fan curve control is unavailable (\(live.reasonDescription))\n", stderr)
            return 1
        }

        do {
            try GarnetFanControl.validateFanCurve(
                curve,
                tempMin: live.limitTempMinC,
                tempMax: live.limitTempMaxC,
                pwmMin: live.limitPwmMin,
                pwmMax: live.limitPwmMax
            )
            if zeroRpmOpt != nil || stopTempOpt != nil || hystOpt != nil {
                let enableZero = zeroRpmOpt ?? live.zeroRpmEnable
                if enableZero && !live.zeroRpmSupported {
                    fputs("garnetctl fan curve: Zero-RPM is not supported by this GPU's hardware limits\n", stderr)
                    return 1
                }
                try GarnetFanControl.validateZeroRpm(
                    enable: enableZero,
                    stopTempC: stopTempOpt,
                    hysteresisC: hystOpt ?? 0,
                    tempMin: live.limitTempMinC,
                    tempMax: live.limitTempMaxC,
                    curveStartTempC: curve.points.first?.tempC
                )
            }
        } catch {
            fputs("garnetctl fan curve: \(error.localizedDescription)\n", stderr)
            return 2
        }

        var flags: UInt32 = lease ? GarnetFanControl.odFlagLease : 0
        let includeZero = (zeroRpmOpt != nil || stopTempOpt != nil || hystOpt != nil)
        if includeZero {
            flags |= GarnetFanControl.odFlagHasZeroRpm
        }
        let reqBuf = GarnetFanControl.encodeOdRequest(
            op: GarnetFanControl.odOpSetFanCurve,
            flags: flags,
            curve: curve,
            zeroRpmEnable: zeroRpmOpt ?? live.zeroRpmEnable,
            zeroRpmStopTempC: stopTempOpt ?? 0,
            zeroRpmHysteresisC: hystOpt ?? 0
        )
        guard let updated = submitOdRequest(conn: conn, reqBuf: reqBuf) else { return 1 }

        let ptsStr = updated.curvePoints.map { "\($0.tempC)C:\($0.pwmPct)%" }.joined(separator: ", ")
        print("Applied 5-point fan curve: \(ptsStr) | Zero-RPM: \(updated.zeroRpmEnable ? "on (\(updated.zeroRpmStopTempC)C, hyst \(updated.zeroRpmHysteresisC)C)" : "off") | Speed: \(updated.fanRPM) RPM (\(updated.fanPWMPct)%)")
        if lease {
            holdLeaseUntilSignal()
        }
        return 0
    }

    private static func runZeroRpm(_ args: [String]) -> Int32 {
        var enableOpt: Bool?
        var stopTempOpt: Int?
        var hystOpt: Int?
        var i = 0
        while i < args.count {
            let a = args[i]
            if a == "-h" || a == "--help" {
                printUsage()
                return 0
            } else if a == "--stop-temp" {
                guard i + 1 < args.count, let v = Int(args[i + 1]) else {
                    fputs("garnetctl fan zero-rpm: --stop-temp requires an integer temperature in C\n", stderr)
                    return 2
                }
                stopTempOpt = v
                i += 2
            } else if a == "--hysteresis" {
                guard i + 1 < args.count, let v = Int(args[i + 1]) else {
                    fputs("garnetctl fan zero-rpm: --hysteresis requires an integer value in C\n", stderr)
                    return 2
                }
                hystOpt = v
                i += 2
            } else if a.hasPrefix("--") {
                fputs("garnetctl fan zero-rpm: unknown flag '\(a)'\n", stderr)
                return 2
            } else if enableOpt == nil {
                switch a.lowercased() {
                case "on", "1", "true": enableOpt = true
                case "off", "0", "false": enableOpt = false
                default:
                    fputs("garnetctl fan zero-rpm: expected on or off (got '\(a)')\n", stderr)
                    return 2
                }
                i += 1
            } else {
                fputs("garnetctl fan zero-rpm: unexpected argument '\(a)'\n", stderr)
                return 2
            }
        }
        guard let enable = enableOpt else {
            fputs("garnetctl fan zero-rpm: missing mode (expected on or off)\n", stderr)
            return 2
        }

        guard let conn = openDriverClient() else { return 1 }
        defer { IOServiceClose(conn) }
        guard let live = queryOdState(conn: conn) else { return 1 }
        guard live.allowed && live.fanCurveSupported else {
            fputs("garnetctl fan zero-rpm: fan OverDrive control is unavailable (\(live.reasonDescription))\n", stderr)
            return 1
        }
        if enable && !live.zeroRpmSupported {
            fputs("garnetctl fan zero-rpm: Zero-RPM is not supported by this GPU's hardware limits\n", stderr)
            return 1
        }

        do {
            let startT = (live.modeEnum == .manual || live.modeEnum == .override) ? live.curvePoints.first?.tempC : nil
            try GarnetFanControl.validateZeroRpm(
                enable: enable,
                stopTempC: stopTempOpt,
                hysteresisC: hystOpt ?? 0,
                tempMin: live.limitTempMinC,
                tempMax: live.limitTempMaxC,
                curveStartTempC: startT
            )
        } catch {
            fputs("garnetctl fan zero-rpm: \(error.localizedDescription)\n", stderr)
            return 2
        }

        let reqBuf = GarnetFanControl.encodeOdRequest(
            op: GarnetFanControl.odOpSetZeroRpm,
            flags: GarnetFanControl.odFlagHasZeroRpm,
            zeroRpmEnable: enable,
            zeroRpmStopTempC: stopTempOpt ?? 0,
            zeroRpmHysteresisC: hystOpt ?? 0
        )
        guard let updated = submitOdRequest(conn: conn, reqBuf: reqBuf) else { return 1 }
        print("Zero-RPM: \(updated.zeroRpmEnable ? "on" : "off") | Stop Temp: \(updated.zeroRpmStopTempC)C | Hysteresis: \(updated.zeroRpmHysteresisC)C | Speed: \(updated.fanRPM) RPM (\(updated.fanPWMPct)%)")
        return 0
    }

    private static func runPpt(_ args: [String]) -> Int32 {
        var valueRaw: String?
        for a in args {
            if a == "-h" || a == "--help" {
                printUsage()
                return 0
            } else if a.hasPrefix("--") {
                fputs("garnetctl fan ppt: unknown flag '\(a)'\n", stderr)
                return 2
            } else if valueRaw == nil {
                valueRaw = a
            } else {
                fputs("garnetctl fan ppt: unexpected argument '\(a)'\n", stderr)
                return 2
            }
        }
        guard let raw = valueRaw else {
            fputs("garnetctl fan ppt: missing offset percentage or reset (for example: garnetctl fan ppt -10%)\n", stderr)
            return 2
        }

        let isReset = raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() == "reset"
        var parsedPct = 0
        if !isReset {
            do {
                parsedPct = try GarnetFanControl.parsePptOffsetPct(raw)
            } catch {
                fputs("garnetctl fan ppt: \(error.localizedDescription)\n", stderr)
                return 2
            }
        }

        guard let conn = openDriverClient() else { return 1 }
        defer { IOServiceClose(conn) }
        guard let live = queryOdState(conn: conn) else { return 1 }
        guard live.pptAllowed && live.pptSupported else {
            fputs("garnetctl fan ppt: PPT power limit control is unavailable (\(live.reasonDescription))\n", stderr)
            return 1
        }

        if !isReset {
            do {
                try GarnetFanControl.validatePptOffsetPct(parsedPct, minPct: live.pptMinPct, maxPct: live.pptMaxPct)
            } catch {
                fputs("garnetctl fan ppt: \(error.localizedDescription)\n", stderr)
                return 2
            }
        }

        let flags: UInt32 = isReset ? GarnetFanControl.odFlagPptResetStock : GarnetFanControl.odFlagHasPpt
        let reqBuf = GarnetFanControl.encodeOdRequest(
            op: GarnetFanControl.odOpSetPpt,
            flags: flags,
            pptOffsetPct: isReset ? 0 : parsedPct
        )
        guard let updated = submitOdRequest(conn: conn, reqBuf: reqBuf) else { return 1 }
        if isReset {
            print("Restored stock PPT power limit (\(updated.pptBaselinePct)%) | Live Power: Socket \(updated.socketPowerW) W, Board \(updated.boardPowerW) W")
        } else {
            let prefix = updated.pptOffsetPct > 0 ? "+" : ""
            print("Applied PPT offset \(prefix)\(updated.pptOffsetPct)% (hardware bounds \(updated.pptMinPct)%..+\(updated.pptMaxPct)%) | Live Power: Socket \(updated.socketPowerW) W, Board \(updated.boardPowerW) W")
        }
        return 0
    }

    private static func runAuto(_ args: [String]) -> Int32 {
        for a in args {
            if a == "-h" || a == "--help" {
                printUsage()
                return 0
            }
            fputs("garnetctl fan auto: unknown argument '\(a)'\n", stderr)
            return 2
        }
        guard let conn = openDriverClient() else { return 1 }
        defer { IOServiceClose(conn) }

        guard let st = submitFanRequest(conn: conn, mode: .auto, pct: 0, lease: false) else {
            return 1
        }
        print("Restored AUTO fan control | Mode: \(st.modeEnum.key) | Speed: \(st.fanRPM) RPM (\(st.fanPWMPct)%)")
        return 0
    }

    private static func runResetStock(_ args: [String]) -> Int32 {
        for a in args {
            if a == "-h" || a == "--help" {
                printUsage()
                return 0
            }
            fputs("garnetctl fan reset: unknown argument '\(a)'\n", stderr)
            return 2
        }
        guard let conn = openDriverClient() else { return 1 }
        defer { IOServiceClose(conn) }

        let reqBuf = GarnetFanControl.encodeOdRequest(op: GarnetFanControl.odOpResetStock)
        guard let updated = submitOdRequest(conn: conn, reqBuf: reqBuf) else { return 1 }
        print("Restored stock Fan AUTO, Zero-RPM (\(updated.zeroRpmEnable ? "on" : "off") at \(updated.zeroRpmStopTempC)C), and stock PPT (\(updated.pptBaselinePct)%)")
        return 0
    }
}
