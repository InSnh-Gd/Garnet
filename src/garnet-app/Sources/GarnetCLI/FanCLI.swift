import Foundation
import Dispatch
import IOKit
#if canImport(GarnetCore)
import GarnetCore
#endif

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
        case "auto":
            return runAuto(rest)
        default:
            fputs("garnetctl fan: unknown subcommand '\(sub)'\n", stderr)
            printUsage()
            return 2
        }
    }

    private static func printUsage() {
        print("Usage:")
        print("  garnetctl fan status [--json]")
        print("  garnetctl fan set <0-100>% [--lease]")
        print("  garnetctl fan auto")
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

        if jsonOut {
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
                reason: st.reasonDescription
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
            print("Holding session fan lease; press Ctrl-C to release and restore AUTO.")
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
            print("Releasing fan lease.")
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
}
