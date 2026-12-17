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
    let gpu: GarnetGpuIdentity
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

private struct FanClearSavedJSON: Encodable {
    let removedProfileFile: Bool
    let remainingProfiles: Int
    let daemon: GarnetFanDaemonStatus
}

private struct LiveGarnetDriverEntry {
    let service: io_service_t
    let identity: GarnetGpuIdentity
}

enum FanCLI {
    static func run(args: [String]) -> Int32 {
        let action: FanCLIAction
        do {
            action = try FanCLIArgs.parse(args)
        } catch {
            fputs("\(error)\n", stderr)
            printUsage()
            return 2
        }
        return dispatch(action)
    }

    static func runPptCommand(args: [String]) -> Int32 {
        guard let first = args.first else {
            return dispatch(.status(gpuIndex: nil, json: false))
        }
        if first == "-h" || first == "--help" || first == "help" {
            printUsage()
            return 0
        }
        if first == "status" {
            return run(args: args)
        }
        let action: FanCLIAction
        do {
            action = try FanCLIArgs.parsePptArgs(args)
        } catch {
            fputs("\(error)\n", stderr)
            printUsage()
            return 2
        }
        return dispatch(action)
    }

    private static func dispatch(_ action: FanCLIAction) -> Int32 {
        switch action {
        case .help:
            printUsage()
            return 0
        case .status(let gpuIndex, let json):
            return runStatus(gpuIndex: gpuIndex, jsonOut: json)
        case .set(let targetRaw, let lease, let save, let gpuIndex, let profilePath):
            return runSet(targetRaw: targetRaw, lease: lease, save: save, gpuIndex: gpuIndex, profilePath: profilePath)
        case .curve(let curveRaw, let zeroRpm, let stopTempC, let hysteresisC, let lease, let save, let gpuIndex, let profilePath):
            return runCurve(
                curveRaw: curveRaw,
                zeroRpmOpt: zeroRpm,
                stopTempOpt: stopTempC,
                hystOpt: hysteresisC,
                lease: lease,
                save: save,
                gpuIndex: gpuIndex,
                profilePath: profilePath
            )
        case .zeroRpm(let enable, let stopTempC, let hysteresisC, let save, let gpuIndex, let profilePath):
            return runZeroRpm(
                enable: enable,
                stopTempOpt: stopTempC,
                hystOpt: hysteresisC,
                save: save,
                gpuIndex: gpuIndex,
                profilePath: profilePath
            )
        case .ppt(let valueRaw, let save, let gpuIndex, let profilePath):
            return runPpt(valueRaw: valueRaw, save: save, gpuIndex: gpuIndex, profilePath: profilePath)
        case .auto(let save, let gpuIndex, let profilePath):
            return runAuto(save: save, gpuIndex: gpuIndex, profilePath: profilePath)
        case .reset(let gpuIndex, let profilePath):
            return runResetStock(gpuIndex: gpuIndex, profilePath: profilePath)
        case .savedStatus(let profilePath, let json):
            return runSavedStatus(profilePath: profilePath, jsonOut: json)
        case .applySaved(let gpuIndex, let waitSeconds, let dryRun, let profilePath):
            return runApplySaved(gpuIndex: gpuIndex, waitSeconds: waitSeconds, dryRun: dryRun, profilePath: profilePath)
        case .clearSaved(let gpuIndex, let profilePath, let json):
            return runClearSaved(gpuIndex: gpuIndex, profilePath: profilePath, jsonOut: json)
        }
    }

    private static func printUsage() {
        print("Usage:")
        print("  garnetctl fan status [--gpu <index>] [--json]")
        print("  garnetctl fan set <0-100>% [--lease] [--save] [--gpu <index>]")
        print("  garnetctl fan curve <t1:p1,t2:p2,t3:p3,t4:p4,t5:p5> [--zero-rpm on|off] [--stop-temp <C>] [--hysteresis <C>] [--lease] [--save] [--gpu <index>]")
        print("  garnetctl fan zero-rpm <on|off> [--stop-temp <C>] [--hysteresis <C>] [--save] [--gpu <index>]")
        print("  garnetctl fan ppt <signed-pct>% | reset [--save] [--gpu <index>]")
        print("  garnetctl fan auto [--save] [--gpu <index>]")
        print("  garnetctl fan reset [--gpu <index>]")
        print("  garnetctl fan saved-status [--profile-path <path>] [--json]")
        print("  garnetctl fan apply-saved [--gpu <index>] [--wait-seconds <0-120>] [--dry-run] [--profile-path <path>]")
        print("  garnetctl fan clear-saved [--gpu <index>] [--profile-path <path>] [--json]")
        print("  (Alias: garnetctl tuning <subcommand> ...)")
    }

    // MARK: - Multi-GPU IOKit Discovery

    private static func readUInt32Property(service: io_registry_entry_t, key: String) -> UInt32? {
        guard let raw = IORegistryEntryCreateCFProperty(
            service,
            key as CFString,
            kCFAllocatorDefault,
            0
        )?.takeRetainedValue() else {
            return nil
        }
        if let num = raw as? NSNumber {
            return num.uint32Value
        }
        if let data = raw as? Data, data.count >= 4 {
            return UInt32(data[data.startIndex])
                | (UInt32(data[data.startIndex + 1]) << 8)
                | (UInt32(data[data.startIndex + 2]) << 16)
                | (UInt32(data[data.startIndex + 3]) << 24)
        }
        return nil
    }

    private static func readByteProperty(service: io_registry_entry_t, key: String) -> UInt32? {
        guard let raw = IORegistryEntryCreateCFProperty(
            service,
            key as CFString,
            kCFAllocatorDefault,
            0
        )?.takeRetainedValue() else {
            return nil
        }
        if let num = raw as? NSNumber {
            return num.uint32Value & 0xFF
        }
        if let data = raw as? Data, let first = data.first {
            return UInt32(first)
        }
        return nil
    }

    private static func readStringProperty(service: io_registry_entry_t, key: String) -> String? {
        guard let raw = IORegistryEntryCreateCFProperty(
            service,
            key as CFString,
            kCFAllocatorDefault,
            0
        )?.takeRetainedValue() else {
            return nil
        }
        if let str = raw as? String {
            let trimmed = str.trimmingCharacters(in: .whitespacesAndNewlines)
            return trimmed.isEmpty ? nil : trimmed
        }
        if let data = raw as? Data {
            let trimmedBytes = data.prefix(while: { $0 != 0 })
            if let decoded = String(bytes: trimmedBytes, encoding: .utf8)?.trimmingCharacters(in: .whitespacesAndNewlines),
               !decoded.isEmpty {
                return decoded
            }
        }
        return nil
    }

    private static func discoverLiveDrivers() -> [LiveGarnetDriverEntry] {
        var iter: io_iterator_t = 0
        let matchRc = IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("GarnetDriver"), &iter)
        guard matchRc == KERN_SUCCESS else {
            return []
        }
        defer { IOObjectRelease(iter) }

        var found: [LiveGarnetDriverEntry] = []
        var fallbackIndex = 0
        while true {
            let svc = IOIteratorNext(iter)
            if svc == IO_OBJECT_NULL { break }
            let reportedIdx = readUInt32Property(service: svc, key: "Garnet,GpuIndex").map { Int($0) }
            let gpuIdx = reportedIdx ?? fallbackIndex
            fallbackIndex += 1

            var vendorID: UInt32?
            var deviceID: UInt32?
            var revisionID: UInt32?
            var pciLoc: String?
            var boardModel = readStringProperty(service: svc, key: "Garnet,EngineSkuName")

            var parent: io_registry_entry_t = 0
            if IORegistryEntryGetParentEntry(svc, kIOServicePlane, &parent) == KERN_SUCCESS, parent != IO_OBJECT_NULL {
                defer { IOObjectRelease(parent) }
                vendorID = readUInt32Property(service: parent, key: "vendor-id")
                deviceID = readUInt32Property(service: parent, key: "device-id")
                revisionID = readByteProperty(service: parent, key: "revision-id")
                pciLoc = readStringProperty(service: parent, key: "pcidebug")
                if boardModel == nil {
                    boardModel = readStringProperty(service: parent, key: "model")
                }
            }

            let ident = GarnetGpuIdentity(
                gpuIndex: gpuIdx,
                pciVendorID: vendorID,
                pciDeviceID: deviceID,
                pciRevisionID: revisionID,
                pciLocation: pciLoc,
                boardModel: boardModel
            )
            found.append(LiveGarnetDriverEntry(service: svc, identity: ident))
        }

        found.sort { lhs, rhs in
            if lhs.identity.gpuIndex != rhs.identity.gpuIndex {
                return lhs.identity.gpuIndex < rhs.identity.gpuIndex
            }
            return (lhs.identity.pciLocation ?? "") < (rhs.identity.pciLocation ?? "")
        }
        return found
    }

    private static func releaseDrivers(_ drivers: [LiveGarnetDriverEntry]) {
        for entry in drivers {
            IOObjectRelease(entry.service)
        }
    }

    private static func openDriverClient(gpuIndex: Int? = nil) -> (conn: io_connect_t, gpu: GarnetGpuIdentity)? {
        let drivers = discoverLiveDrivers()
        defer { releaseDrivers(drivers) }

        guard !drivers.isEmpty else {
            fputs("garnetctl fan: GarnetDriver service not found\n", stderr)
            return nil
        }

        let target: LiveGarnetDriverEntry
        if let wanted = gpuIndex {
            guard let matched = drivers.first(where: { $0.identity.gpuIndex == wanted }) else {
                fputs("garnetctl fan: GarnetDriver GPU index \(wanted) not found (available: \(drivers.map { "\($0.identity.gpuIndex)" }.joined(separator: ", ")))\n", stderr)
                return nil
            }
            target = matched
        } else {
            target = drivers[0]
        }

        var conn: io_connect_t = 0
        let openRc = IOServiceOpen(target.service, mach_task_self_, 0, &conn)
        if openRc != KERN_SUCCESS {
            fputs("garnetctl fan: failed to open GarnetDriver user client for \(target.identity.displayLabel) (requires root/admin)\n", stderr)
            return nil
        }
        return (conn, target.identity)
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

    private static func emitJSON<T: Encodable>(_ value: T) {
        let enc = JSONEncoder()
        enc.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        if let data = try? enc.encode(value), let str = String(data: data, encoding: .utf8) {
            print(str)
        }
    }

    // MARK: - Subcommand Handlers

    private static func runStatus(gpuIndex: Int?, jsonOut: Bool) -> Int32 {
        guard let opened = openDriverClient(gpuIndex: gpuIndex) else { return 1 }
        defer { IOServiceClose(opened.conn) }
        guard let st = queryFanState(conn: opened.conn) else { return 1 }
        let od = queryOdState(conn: opened.conn, silent: true)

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
                gpu: opened.gpu,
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
            emitJSON(payload)
            return 0
        }

        print("Target GPU: \(opened.gpu.displayLabel)")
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

    private static func runSet(
        targetRaw: String,
        lease: Bool,
        save: Bool,
        gpuIndex: Int?,
        profilePath: String?
    ) -> Int32 {
        let env = HostEnvironment(sysRoot: URL(fileURLWithPath: "/"), runner: ProcessCommandRunner())
        let regSnap = GarnetFanControl.readSnapshot(env: env)
        let parsed: ParsedFanTarget
        do {
            parsed = try GarnetFanControl.parseFanTarget(targetRaw, observedMaxRPM: regSnap.observedMaxRPM)
        } catch {
            fputs("garnetctl fan set: \(error.localizedDescription)\n", stderr)
            return 2
        }

        guard let opened = openDriverClient(gpuIndex: gpuIndex) else { return 1 }
        defer { IOServiceClose(opened.conn) }

        let requestedMode: GarnetFanMode = (parsed.pwmPct == 0) ? .auto : .manual
        guard let st = submitFanRequest(conn: opened.conn, mode: requestedMode, pct: parsed.pwmPct, lease: lease) else {
            return 1
        }

        if parsed.approximateFromRPM, let reqRPM = parsed.requestedRPM, let maxRPM = parsed.referenceMaxRPM {
            print("Converted \(reqRPM) RPM to approx. \(parsed.pwmPct)% PWM (reference max \(maxRPM) RPM).")
        }
        if parsed.pwmPct == 0 {
            print("Applied 0% (AUTO + firmware Zero-RPM) on \(opened.gpu.displayLabel) | Mode: \(st.modeEnum.key) | Speed: \(st.fanRPM) RPM (\(st.fanPWMPct)%)")
        } else {
            print("Applied \(st.userPct)% PWM (floor min \(st.appliedMinPct)%) on \(opened.gpu.displayLabel) | Mode: \(st.modeEnum.key) | Speed: \(st.fanRPM) RPM (\(st.fanPWMPct)%)")
        }

        if save {
            let patch = parsed.pwmPct == 0
                ? GarnetTuningProfilePatch(fanCurve: .clear, fanFloorPct: .clear)
                : GarnetTuningProfilePatch(fanFloorPct: .set(Int(st.userPct)))
            do {
                let updated = try GarnetTuningProfileStore.upsert(
                    gpu: opened.gpu,
                    patch: patch,
                    env: env,
                    profilePath: profilePath,
                    installDaemon: true
                )
                print(updated != nil
                    ? "Saved tuning profile for \(opened.gpu.displayLabel) and armed boot restore daemon (\(GarnetPaths.fanProfileDaemonLabel))."
                    : "Cleared saved tuning profile and removed boot restore daemon (\(GarnetPaths.fanProfileDaemonLabel)).")
            } catch {
                fputs("garnetctl fan set: failed saving persistent profile: \(error)\n", stderr)
                return 1
            }
        }

        if lease {
            holdLeaseUntilSignal()
        }
        return 0
    }

    private static func runCurve(
        curveRaw: String,
        zeroRpmOpt: Bool?,
        stopTempOpt: Int?,
        hystOpt: Int?,
        lease: Bool,
        save: Bool,
        gpuIndex: Int?,
        profilePath: String?
    ) -> Int32 {
        let curve: GarnetFanCurve
        do {
            curve = try GarnetFanControl.parseFanCurveSpec(curveRaw)
        } catch {
            fputs("garnetctl fan curve: \(error.localizedDescription)\n", stderr)
            return 2
        }

        guard let opened = openDriverClient(gpuIndex: gpuIndex) else { return 1 }
        defer { IOServiceClose(opened.conn) }
        guard let live = queryOdState(conn: opened.conn) else { return 1 }
        guard live.allowed && live.fanCurveSupported else {
            fputs("garnetctl fan curve: fan curve control is unavailable (\(live.reasonDescription))\n", stderr)
            return 1
        }

        let includeZero = (zeroRpmOpt != nil || stopTempOpt != nil || hystOpt != nil)
        let effectiveZeroEnable = zeroRpmOpt ?? live.zeroRpmEnable
        do {
            try GarnetFanControl.validateFanCurve(
                curve,
                tempMin: live.limitTempMinC,
                tempMax: live.limitTempMaxC,
                pwmMin: live.limitPwmMin,
                pwmMax: live.limitPwmMax
            )
            if includeZero {
                if effectiveZeroEnable && !live.zeroRpmSupported {
                    fputs("garnetctl fan curve: Zero-RPM is not supported by this GPU's hardware limits\n", stderr)
                    return 1
                }
                try GarnetFanControl.validateZeroRpm(
                    enable: effectiveZeroEnable,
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
        if includeZero {
            flags |= GarnetFanControl.odFlagHasZeroRpm
        }
        let reqBuf = GarnetFanControl.encodeOdRequest(
            op: GarnetFanControl.odOpSetFanCurve,
            flags: flags,
            curve: curve,
            zeroRpmEnable: effectiveZeroEnable,
            zeroRpmStopTempC: stopTempOpt ?? 0,
            zeroRpmHysteresisC: hystOpt ?? 0
        )
        guard let updated = submitOdRequest(conn: opened.conn, reqBuf: reqBuf) else { return 1 }

        let ptsStr = updated.curvePoints.map { "\($0.tempC)C:\($0.pwmPct)%" }.joined(separator: ", ")
        print("Applied 5-point fan curve on \(opened.gpu.displayLabel): \(ptsStr) | Zero-RPM: \(updated.zeroRpmEnable ? "on (\(updated.zeroRpmStopTempC)C, hyst \(updated.zeroRpmHysteresisC)C)" : "off") | Speed: \(updated.fanRPM) RPM (\(updated.fanPWMPct)%)")

        if save {
            let env = HostEnvironment(sysRoot: URL(fileURLWithPath: "/"), runner: ProcessCommandRunner())
            var patch = GarnetTuningProfilePatch(fanCurve: .set(curve))
            if includeZero {
                patch.zeroRpm = .set(GarnetZeroRpmSettings(
                    enable: effectiveZeroEnable,
                    stopTempC: stopTempOpt,
                    hysteresisC: hystOpt ?? 0
                ))
            }
            do {
                _ = try GarnetTuningProfileStore.upsert(
                    gpu: opened.gpu,
                    patch: patch,
                    env: env,
                    profilePath: profilePath,
                    installDaemon: true
                )
                print("Saved 5-point fan curve for \(opened.gpu.displayLabel) to \(GarnetTuningProfileStore.resolvedProfilePath(env: env, explicitPath: profilePath)) and armed \(GarnetPaths.fanProfileDaemonLabel).")
            } catch {
                fputs("garnetctl fan curve: failed saving persistent profile: \(error)\n", stderr)
                return 1
            }
        }

        if lease {
            holdLeaseUntilSignal()
        }
        return 0
    }

    private static func runZeroRpm(
        enable: Bool,
        stopTempOpt: Int?,
        hystOpt: Int?,
        save: Bool,
        gpuIndex: Int?,
        profilePath: String?
    ) -> Int32 {
        guard let opened = openDriverClient(gpuIndex: gpuIndex) else { return 1 }
        defer { IOServiceClose(opened.conn) }
        guard let live = queryOdState(conn: opened.conn) else { return 1 }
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
        guard let updated = submitOdRequest(conn: opened.conn, reqBuf: reqBuf) else { return 1 }
        print("Zero-RPM on \(opened.gpu.displayLabel): \(updated.zeroRpmEnable ? "on" : "off") | Stop Temp: \(updated.zeroRpmStopTempC)C | Hysteresis: \(updated.zeroRpmHysteresisC)C | Speed: \(updated.fanRPM) RPM (\(updated.fanPWMPct)%)")

        if save {
            let env = HostEnvironment(sysRoot: URL(fileURLWithPath: "/"), runner: ProcessCommandRunner())
            let zr = GarnetZeroRpmSettings(
                enable: enable,
                stopTempC: stopTempOpt,
                hysteresisC: hystOpt ?? 0
            )
            do {
                _ = try GarnetTuningProfileStore.upsert(
                    gpu: opened.gpu,
                    patch: GarnetTuningProfilePatch(zeroRpm: .set(zr)),
                    env: env,
                    profilePath: profilePath,
                    installDaemon: true
                )
                print("Saved Zero-RPM settings for \(opened.gpu.displayLabel) and armed \(GarnetPaths.fanProfileDaemonLabel).")
            } catch {
                fputs("garnetctl fan zero-rpm: failed saving persistent profile: \(error)\n", stderr)
                return 1
            }
        }
        return 0
    }

    private static func runPpt(
        valueRaw: String,
        save: Bool,
        gpuIndex: Int?,
        profilePath: String?
    ) -> Int32 {
        let isReset = valueRaw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() == "reset"
        var parsedPct = 0
        if !isReset {
            do {
                parsedPct = try GarnetFanControl.parsePptOffsetPct(valueRaw)
            } catch {
                fputs("garnetctl fan ppt: \(error.localizedDescription)\n", stderr)
                return 2
            }
        }

        guard let opened = openDriverClient(gpuIndex: gpuIndex) else { return 1 }
        defer { IOServiceClose(opened.conn) }
        guard let live = queryOdState(conn: opened.conn) else { return 1 }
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
        guard let updated = submitOdRequest(conn: opened.conn, reqBuf: reqBuf) else { return 1 }
        if isReset {
            print("Restored stock PPT power limit (\(updated.pptBaselinePct)%) on \(opened.gpu.displayLabel) | Live Power: Socket \(updated.socketPowerW) W, Board \(updated.boardPowerW) W")
        } else {
            let prefix = updated.pptOffsetPct > 0 ? "+" : ""
            print("Applied PPT offset \(prefix)\(updated.pptOffsetPct)% on \(opened.gpu.displayLabel) (hardware bounds \(updated.pptMinPct)%..+\(updated.pptMaxPct)%) | Live Power: Socket \(updated.socketPowerW) W, Board \(updated.boardPowerW) W")
        }

        if save {
            let env = HostEnvironment(sysRoot: URL(fileURLWithPath: "/"), runner: ProcessCommandRunner())
            let patch = isReset
                ? GarnetTuningProfilePatch(pptOffsetPct: .clear)
                : GarnetTuningProfilePatch(pptOffsetPct: .set(parsedPct))
            do {
                let savedFile = try GarnetTuningProfileStore.upsert(
                    gpu: opened.gpu,
                    patch: patch,
                    env: env,
                    profilePath: profilePath,
                    installDaemon: true
                )
                print(savedFile != nil
                    ? "Updated saved tuning profile for \(opened.gpu.displayLabel) and kept \(GarnetPaths.fanProfileDaemonLabel) armed."
                    : "Cleared saved tuning profile and removed \(GarnetPaths.fanProfileDaemonLabel).")
            } catch {
                fputs("garnetctl fan ppt: failed updating persistent profile: \(error)\n", stderr)
                return 1
            }
        }
        return 0
    }

    private static func runAuto(save: Bool, gpuIndex: Int?, profilePath: String?) -> Int32 {
        guard let opened = openDriverClient(gpuIndex: gpuIndex) else { return 1 }
        defer { IOServiceClose(opened.conn) }

        guard let st = submitFanRequest(conn: opened.conn, mode: .auto, pct: 0, lease: false) else {
            return 1
        }
        print("Restored AUTO fan control on \(opened.gpu.displayLabel) | Mode: \(st.modeEnum.key) | Speed: \(st.fanRPM) RPM (\(st.fanPWMPct)%)")

        if save {
            let env = HostEnvironment(sysRoot: URL(fileURLWithPath: "/"), runner: ProcessCommandRunner())
            do {
                let savedFile = try GarnetTuningProfileStore.upsert(
                    gpu: opened.gpu,
                    patch: GarnetTuningProfilePatch(fanCurve: .clear, fanFloorPct: .clear),
                    env: env,
                    profilePath: profilePath,
                    installDaemon: true
                )
                print(savedFile != nil
                    ? "Cleared saved fan speed/curve for \(opened.gpu.displayLabel) while preserving remaining saved settings."
                    : "Cleared saved tuning profile and removed \(GarnetPaths.fanProfileDaemonLabel).")
            } catch {
                fputs("garnetctl fan auto: failed updating persistent profile: \(error)\n", stderr)
                return 1
            }
        }
        return 0
    }

    private static func runResetStock(gpuIndex: Int?, profilePath: String?) -> Int32 {
        guard let opened = openDriverClient(gpuIndex: gpuIndex) else { return 1 }
        defer { IOServiceClose(opened.conn) }

        let reqBuf = GarnetFanControl.encodeOdRequest(op: GarnetFanControl.odOpResetStock)
        guard let updated = submitOdRequest(conn: opened.conn, reqBuf: reqBuf) else { return 1 }
        print("Restored stock Fan AUTO, Zero-RPM (\(updated.zeroRpmEnable ? "on" : "off") at \(updated.zeroRpmStopTempC)C), and stock PPT (\(updated.pptBaselinePct)%) on \(opened.gpu.displayLabel)")

        let env = HostEnvironment(sysRoot: URL(fileURLWithPath: "/"), runner: ProcessCommandRunner())
        do {
            let clearRes = try GarnetTuningProfileStore.clear(
                gpuIndex: gpuIndex,
                env: env,
                profilePath: profilePath,
                uninstallDaemonIfEmpty: true
            )
            if clearRes.removedProfileFile || !clearRes.daemon.installed {
                print("Removed saved tuning profile and uninstalled boot restore daemon (\(GarnetPaths.fanProfileDaemonLabel)).")
            } else if gpuIndex != nil {
                print("Removed saved tuning profile for GPU \(gpuIndex!); \(clearRes.remainingProfiles) other GPU profile(s) preserved.")
            }
        } catch {
            fputs("garnetctl fan reset: live stock restored, but clearing saved profile failed: \(error)\n", stderr)
            return 1
        }
        return 0
    }

    private static func runSavedStatus(profilePath: String?, jsonOut: Bool) -> Int32 {
        let env = HostEnvironment(sysRoot: URL(fileURLWithPath: "/"), runner: ProcessCommandRunner())
        let status = GarnetTuningProfileStore.collectSavedStatus(env: env, profilePath: profilePath)
        if jsonOut {
            emitJSON(status)
            return status.profileLoadError == nil ? 0 : 1
        }
        print("Saved Tuning Profile: \(status.profilePath) (\(status.profileExists ? "present" : "not saved"))")
        if let err = status.profileLoadError {
            print("  Validation Error: \(err)")
        } else if let file = status.profileFile {
            print("  Schema Version: \(file.schemaVersion) | Updated: \(file.updatedISO8601) | GPUs: \(file.profiles.count)")
            for p in file.profiles {
                var parts: [String] = []
                if let c = p.fanCurve { parts.append("curve=\(c.formatSpec())") }
                if let f = p.fanFloorPct { parts.append("floor=\(f)%") }
                if let z = p.zeroRpm {
                    let stop = z.stopTempC.map { "\($0)C" } ?? "stock"
                    parts.append("zero-rpm=\(z.enable ? "on" : "off")(\(stop), hyst=\(z.hysteresisC)C)")
                }
                if let ppt = p.pptOffsetPct {
                    parts.append("ppt=\(ppt > 0 ? "+" : "")\(ppt)%")
                }
                print("  - \(p.gpu.displayLabel): \(parts.joined(separator: ", "))")
            }
        }
        print("Boot Restore Daemon (\(status.daemon.label)): installed=\(status.daemon.installed), loaded=\(status.daemon.loaded) (\(status.daemon.plistPath))")
        if !status.daemon.programArguments.isEmpty {
            print("  Command: \(status.daemon.programArguments.joined(separator: " "))")
        }
        return status.profileLoadError == nil ? 0 : 1
    }

    private static func runClearSaved(gpuIndex: Int?, profilePath: String?, jsonOut: Bool) -> Int32 {
        let env = HostEnvironment(sysRoot: URL(fileURLWithPath: "/"), runner: ProcessCommandRunner())
        do {
            let res = try GarnetTuningProfileStore.clear(
                gpuIndex: gpuIndex,
                env: env,
                profilePath: profilePath,
                uninstallDaemonIfEmpty: true
            )
            if jsonOut {
                emitJSON(FanClearSavedJSON(
                    removedProfileFile: res.removedProfileFile,
                    remainingProfiles: res.remainingProfiles,
                    daemon: res.daemon
                ))
            } else {
                if res.remainingProfiles > 0 {
                    print("Cleared saved tuning profile for GPU \(gpuIndex ?? 0); \(res.remainingProfiles) other GPU profile(s) remain.")
                } else {
                    print("Cleared saved tuning profile and uninstalled boot restore daemon (\(GarnetPaths.fanProfileDaemonLabel)).")
                }
            }
            return 0
        } catch {
            fputs("garnetctl fan clear-saved: \(error)\n", stderr)
            return 1
        }
    }

    private static func runApplySaved(
        gpuIndex: Int?,
        waitSeconds: Int,
        dryRun: Bool,
        profilePath: String?
    ) -> Int32 {
        let env = HostEnvironment(sysRoot: URL(fileURLWithPath: "/"), runner: ProcessCommandRunner())
        let loadedFile: GarnetTuningProfileFile?
        do {
            loadedFile = try GarnetTuningProfileStore.load(from: profilePath, env: env)
        } catch {
            fputs("garnetctl fan apply-saved: refusing invalid tuning profile: \(error)\n", stderr)
            return 1
        }
        guard let profileFile = loadedFile else {
            print("No saved tuning profile found at \(GarnetTuningProfileStore.resolvedProfilePath(env: env, explicitPath: profilePath)).")
            return 0
        }

        let deadline = Date().addingTimeInterval(TimeInterval(max(0, waitSeconds)))
        var drivers = discoverLiveDrivers()
        while drivers.isEmpty && Date() < deadline {
            Thread.sleep(forTimeInterval: 1.0)
            drivers = discoverLiveDrivers()
        }
        defer { releaseDrivers(drivers) }

        guard !drivers.isEmpty else {
            fputs("garnetctl fan apply-saved: no GarnetDriver instances attached\n", stderr)
            return 1
        }

        let targetDrivers: [LiveGarnetDriverEntry]
        if let wanted = gpuIndex {
            targetDrivers = drivers.filter { $0.identity.gpuIndex == wanted }
            if targetDrivers.isEmpty {
                fputs("garnetctl fan apply-saved: GPU index \(wanted) not found\n", stderr)
                return 1
            }
        } else {
            targetDrivers = drivers
        }

        var appliedCount = 0
        var failedCount = 0

        for entry in targetDrivers {
            guard let matched = GarnetTuningProfileStore.matchProfile(for: entry.identity, in: profileFile) else {
                print("Skipping \(entry.identity.displayLabel): no matching saved tuning profile.")
                continue
            }

            var conn: io_connect_t = 0
            let openRc = IOServiceOpen(entry.service, mach_task_self_, 0, &conn)
            guard openRc == KERN_SUCCESS else {
                fputs("garnetctl fan apply-saved: failed opening user client for \(entry.identity.displayLabel) (requires root/admin)\n", stderr)
                failedCount += 1
                continue
            }
            defer { IOServiceClose(conn) }

            let needsOd = (matched.fanCurve != nil || matched.zeroRpm != nil || matched.pptOffsetPct != nil)
            var liveOd: RDNA4OdStateSnapshot?
            if needsOd {
                var liveOpt = queryOdState(conn: conn, silent: true)
                while (liveOpt == nil || (!liveOpt!.allowed && liveOpt!.reasonCode == 2)) && Date() < deadline {
                    Thread.sleep(forTimeInterval: 1.0)
                    liveOpt = queryOdState(conn: conn, silent: true)
                }
                guard let live = liveOpt else {
                    fputs("garnetctl fan apply-saved: OverDrive state unavailable for \(entry.identity.displayLabel)\n", stderr)
                    failedCount += 1
                    continue
                }
                liveOd = live
            }

            if let floorPct = matched.fanFloorPct {
                var fanOpt = queryFanState(conn: conn)
                while (fanOpt == nil || (!fanOpt!.allowed && fanOpt!.reasonCode == 2)) && Date() < deadline {
                    Thread.sleep(forTimeInterval: 1.0)
                    fanOpt = queryFanState(conn: conn)
                }
                guard let fanState = fanOpt, fanState.allowed else {
                    let reason = fanOpt?.reasonDescription ?? "unavailable"
                    fputs("garnetctl fan apply-saved: manual fan floor unavailable for \(entry.identity.displayLabel) (\(reason))\n", stderr)
                    failedCount += 1
                    continue
                }
                let bounds = GarnetFanControl.clampedSliderRange(
                    limitMinPct: Int(fanState.limitMinPct),
                    limitMaxPct: Int(fanState.limitMaxPct)
                )
                guard bounds.contains(floorPct) else {
                    fputs("garnetctl fan apply-saved: saved fanFloorPct \(floorPct)% outside live bounds \(bounds.lowerBound)..\(bounds.upperBound)% for \(entry.identity.displayLabel)\n", stderr)
                    failedCount += 1
                    continue
                }
            }

            if let live = liveOd {
                do {
                    if let curve = matched.fanCurve {
                        guard live.allowed && live.fanCurveSupported else {
                            throw GarnetFanControlError.outOfRange("Fan curve control unavailable (\(live.reasonDescription))")
                        }
                        try GarnetFanControl.validateFanCurve(
                            curve,
                            tempMin: live.limitTempMinC,
                            tempMax: live.limitTempMaxC,
                            pwmMin: live.limitPwmMin,
                            pwmMax: live.limitPwmMax
                        )
                    }
                    if let zr = matched.zeroRpm {
                        guard live.allowed && live.fanCurveSupported else {
                            throw GarnetFanControlError.outOfRange("Zero-RPM control unavailable (\(live.reasonDescription))")
                        }
                        if zr.enable && !live.zeroRpmSupported {
                            throw GarnetFanControlError.outOfRange("Zero-RPM not supported by this GPU's hardware limits")
                        }
                        try GarnetFanControl.validateZeroRpm(
                            enable: zr.enable,
                            stopTempC: zr.stopTempC,
                            hysteresisC: zr.hysteresisC,
                            tempMin: live.limitTempMinC,
                            tempMax: live.limitTempMaxC,
                            curveStartTempC: matched.fanCurve?.points.first?.tempC
                        )
                    }
                    if let ppt = matched.pptOffsetPct {
                        guard live.pptAllowed && live.pptSupported else {
                            throw GarnetFanControlError.outOfRange("PPT power limit control unavailable (\(live.reasonDescription))")
                        }
                        try GarnetFanControl.validatePptOffsetPct(ppt, minPct: live.pptMinPct, maxPct: live.pptMaxPct)
                    }
                } catch {
                    fputs("garnetctl fan apply-saved: validation failed for \(entry.identity.displayLabel): \(error.localizedDescription)\n", stderr)
                    failedCount += 1
                    continue
                }
            }

            if dryRun {
                print("Dry-run validated saved profile for \(entry.identity.displayLabel) against live hardware limits.")
                appliedCount += 1
                continue
            }

            // Apply simple manual floor speed first when configured without a custom 5-point curve.
            if let floorPct = matched.fanFloorPct {
                guard submitFanRequest(conn: conn, mode: .manual, pct: floorPct, lease: false) != nil else {
                    failedCount += 1
                    continue
                }
            }

            var flags: UInt32 = 0
            if matched.fanCurve != nil { flags |= GarnetFanControl.odFlagHasFanCurve }
            if matched.zeroRpm != nil { flags |= GarnetFanControl.odFlagHasZeroRpm }
            if matched.pptOffsetPct != nil { flags |= GarnetFanControl.odFlagHasPpt }

            if flags != 0, let live = liveOd {
                let reqBuf = GarnetFanControl.encodeOdRequest(
                    op: GarnetFanControl.odOpSetAll,
                    flags: flags,
                    curve: matched.fanCurve,
                    zeroRpmEnable: matched.zeroRpm?.enable ?? live.zeroRpmEnable,
                    zeroRpmStopTempC: matched.zeroRpm?.stopTempC ?? 0,
                    zeroRpmHysteresisC: matched.zeroRpm?.hysteresisC ?? 0,
                    pptOffsetPct: matched.pptOffsetPct ?? 0
                )
                guard let updated = submitOdRequest(conn: conn, reqBuf: reqBuf) else {
                    failedCount += 1
                    continue
                }
                let ptsStr = updated.curvePoints.map { "\($0.tempC)C:\($0.pwmPct)%" }.joined(separator: ", ")
                print("Restored saved tuning profile on \(entry.identity.displayLabel): curve=[\(ptsStr)] zero-rpm=\(updated.zeroRpmEnable ? "on" : "off") ppt=\(updated.pptOffsetPct)%")
            } else if let floorPct = matched.fanFloorPct {
                print("Restored saved fan floor (\(floorPct)%) on \(entry.identity.displayLabel).")
            }
            appliedCount += 1
        }

        if failedCount > 0 {
            return 1
        }
        if appliedCount == 0 {
            print("No attached GPU matched saved profiles in \(GarnetTuningProfileStore.resolvedProfilePath(env: env, explicitPath: profilePath)).")
        }
        return 0
    }
}
