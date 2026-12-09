import Foundation
import IOKit
#if canImport(GarnetCore)
import GarnetCore
#endif

enum TraceCLI {
    static let grntUserClientType: UInt32 = 0x4752_4E54 // 'GRNT'
    static let abiVersion: UInt64 = 2
    static let helloFlagMinor: UInt64 = 0x100
    static let selHello: UInt32 = 0
    static let selTraceCtrl: UInt32 = 57
    static let selTraceRead: UInt32 = 58
    static let traceOpEnable: UInt32 = 1
    static let traceOpDisable: UInt32 = 2
    static let defaultTscHz: UInt64 = GarnetTracePerfetto.defaultTscHz
    static let traceCtrlInSize = 8
    static let traceCtrlOutSize = 40
    static let traceReadOutSize = 4096
    static let traceRecordSize = GarnetTracePerfetto.traceRecordSize
    static let traceReadMaxRecs = 63

    struct TraceCtrlOut {
        var enabled: UInt32 = 0
        var ringEntries: UInt32 = 0
        var droppedCount: UInt64 = 0
        var tscHz: UInt64 = 0
        var anchorGpuTsc: UInt64 = 0
        var anchorHostNs: UInt64 = 0
    }

    static func run(args: [String]) -> Int32 {
        var durationSec: Double = 3.0
        var outPath: String = "garnet-trace.pftrace"
        var i = 0
        while i < args.count {
            let a = args[i]
            if a == "--duration" {
                guard i + 1 < args.count else {
                    fputs("garnetctl trace: missing value for --duration\n", stderr)
                    return 2
                }
                guard let parsed = Double(args[i + 1]), parsed.isFinite else {
                    fputs("garnetctl trace: invalid --duration value '\(args[i + 1])'\n", stderr)
                    return 2
                }
                durationSec = parsed
                i += 2
            } else if a == "--out" {
                guard i + 1 < args.count else {
                    fputs("garnetctl trace: missing value for --out\n", stderr)
                    return 2
                }
                outPath = args[i + 1]
                i += 2
            } else if a == "--help" || a == "-h" {
                print("Usage: garnetctl trace [--duration <seconds>] [--out <file.pftrace>]")
                return 0
            } else {
                fputs("garnetctl trace: unknown argument '\(a)'\n", stderr)
                return 2
            }
        }
        if durationSec < 0.1 || durationSec > 300.0 {
            fputs("garnetctl trace: duration must be between 0.1 and 300 seconds\n", stderr)
            return 2
        }
        if outPath.isEmpty {
            fputs("garnetctl trace: --out path must not be empty\n", stderr)
            return 2
        }

        // Admin trace selectors (57..58) are gated on GarnetDriver (kRouteBringup).
        let svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("GarnetDriver"))
        if svc == IO_OBJECT_NULL {
            fputs("garnetctl trace: GarnetDriver service not found\n", stderr)
            return 1
        }
        defer { IOObjectRelease(svc) }

        var conn: io_connect_t = 0
        let openRc = IOServiceOpen(svc, mach_task_self_, grntUserClientType, &conn)
        if openRc != KERN_SUCCESS {
            fputs("garnetctl trace: failed to open GRNT user client on GarnetDriver (requires root/admin)\n", stderr)
            return 1
        }
        defer { IOServiceClose(conn) }

        var helloIn: [UInt64] = [abiVersion, helloFlagMinor]
        var helloOut: [UInt64] = [0, 0, 0, 0]
        var helloOutCount = UInt32(helloOut.count)
        let helloRc = IOConnectCallScalarMethod(
            conn, selHello,
            &helloIn, UInt32(helloIn.count),
            &helloOut, &helloOutCount
        )
        if helloRc != KERN_SUCCESS || helloOutCount < 1 {
            fputs("garnetctl trace: HELLO handshake failed (0x\(String(UInt32(bitPattern: helloRc), radix: 16)))\n", stderr)
            return 1
        }
        let abiMajor = helloOut[0] & 0xFFFF
        let abiMinor = (helloOut[0] >> 16) & 0xFFFF
        if abiMajor != abiVersion || abiMinor < 1 {
            fputs("garnetctl trace: kernel Native ABI \(abiMajor).\(abiMinor) does not support tracing (requires 2.1+)\n", stderr)
            return 1
        }

        let (enRc, ctrlOut) = callTraceCtrl(conn: conn, op: traceOpEnable)
        if enRc != KERN_SUCCESS {
            fputs("garnetctl trace: failed to enable kernel trace ring (0x\(String(UInt32(bitPattern: enRc), radix: 16)))\n", stderr)
            return 1
        }
        var traceActive = true
        defer {
            if traceActive {
                _ = callTraceCtrl(conn: conn, op: traceOpDisable)
            }
        }

        let tscHz = (ctrlOut.tscHz != 0) ? ctrlOut.tscHz : defaultTscHz
        let runner = ProcessCommandRunner()
        var session = GarnetTracePerfettoSession(
            initialProcessNames: GarnetTracePerfetto.collectProcessNameMap(runner: runner)
        )
        var pftrace = Data()
        let deadline = Date().addingTimeInterval(durationSec)
        var readBuf = [UInt8](repeating: 0, count: traceReadOutSize)
        var totalRecords: UInt64 = 0
        var lastDropped: UInt64 = 0

        func drainOnce() -> Int {
            var readSize = readBuf.count
            let rdRc = readBuf.withUnsafeMutableBytes { raw -> kern_return_t in
                IOConnectCallStructMethod(conn, selTraceRead, nil, 0, raw.baseAddress, &readSize)
            }
            guard rdRc == KERN_SUCCESS, readSize >= traceRecordSize else { return 0 }
            let count = GarnetTracePerfetto.loadLE32(readBuf, offset: 0)
            let dropped = GarnetTracePerfetto.loadLE64(readBuf, offset: 8)
            let ancGpu = GarnetTracePerfetto.loadLE64(readBuf, offset: 16)
            let ancHost = GarnetTracePerfetto.loadLE64(readBuf, offset: 24)
            let hadNewDrops = dropped > lastDropped
            lastDropped = dropped
            let maxAvail = max(0, (readSize - traceRecordSize) / traceRecordSize)
            let n = min(Int(count), min(traceReadMaxRecs, maxAvail))
            for idx in 0..<n {
                let off = traceRecordSize + idx * traceRecordSize
                guard let rec = GarnetTracePerfetto.decodeTraceRecord(readBuf, offset: off) else {
                    continue
                }
                let tsNs = GarnetTracePerfetto.calibrateNs(
                    gpuTicks: rec.gpuTscTicks,
                    hostNs: rec.hostAbsNs,
                    ancGpu: ancGpu,
                    ancHost: ancHost,
                    tscHz: tscHz
                )
                session.emit(
                    record: rec,
                    tsNs: tsNs,
                    dropped: hadNewDrops && idx == 0,
                    into: &pftrace,
                    runner: runner
                )
                totalRecords += 1
            }
            return n
        }

        while Date() < deadline {
            if drainOnce() < traceReadMaxRecs {
                usleep(5_000)
            }
        }
        // Final drain pass before disabling to avoid dropping tail events.
        for _ in 0..<16 {
            if drainOnce() == 0 { break }
        }

        _ = callTraceCtrl(conn: conn, op: traceOpDisable)
        traceActive = false

        do {
            try pftrace.write(to: URL(fileURLWithPath: outPath))
            print("Wrote \(totalRecords) GPU trace events (dropped: \(lastDropped)) to \(outPath)")
            if !session.emittedProcessPids.isEmpty {
                let pidSummary = session.emittedProcessPids.sorted().map { pid -> String in
                    if let name = session.processNames[pid], !name.isEmpty {
                        return "\(pid) (\(name))"
                    }
                    return "\(pid)"
                }.joined(separator: ", ")
                print("Observed GPU client PIDs: \(pidSummary)")
            }
            return 0
        } catch {
            fputs("garnetctl trace: failed to write output file: \(error.localizedDescription)\n", stderr)
            return 1
        }
    }

    private static func storeLE32(_ buf: inout [UInt8], offset: Int, value: UInt32) {
        buf[offset]     = UInt8(truncatingIfNeeded: value)
        buf[offset + 1] = UInt8(truncatingIfNeeded: value >> 8)
        buf[offset + 2] = UInt8(truncatingIfNeeded: value >> 16)
        buf[offset + 3] = UInt8(truncatingIfNeeded: value >> 24)
    }

    private static func callTraceCtrl(conn: io_connect_t, op: UInt32, flags: UInt32 = 0) -> (kern_return_t, TraceCtrlOut) {
        var inBuf = [UInt8](repeating: 0, count: traceCtrlInSize)
        storeLE32(&inBuf, offset: 0, value: op)
        storeLE32(&inBuf, offset: 4, value: flags)
        var outBuf = [UInt8](repeating: 0, count: traceCtrlOutSize)
        var outSize = outBuf.count
        let rc = inBuf.withUnsafeBytes { inRaw in
            outBuf.withUnsafeMutableBytes { outRaw in
                IOConnectCallStructMethod(
                    conn, selTraceCtrl,
                    inRaw.baseAddress, inRaw.count,
                    outRaw.baseAddress, &outSize
                )
            }
        }
        guard rc == KERN_SUCCESS, outSize == traceCtrlOutSize else {
            return (rc == KERN_SUCCESS ? KERN_FAILURE : rc, TraceCtrlOut())
        }
        let parsed = TraceCtrlOut(
            enabled:      GarnetTracePerfetto.loadLE32(outBuf, offset: 0),
            ringEntries:  GarnetTracePerfetto.loadLE32(outBuf, offset: 4),
            droppedCount: GarnetTracePerfetto.loadLE64(outBuf, offset: 8),
            tscHz:        GarnetTracePerfetto.loadLE64(outBuf, offset: 16),
            anchorGpuTsc: GarnetTracePerfetto.loadLE64(outBuf, offset: 24),
            anchorHostNs: GarnetTracePerfetto.loadLE64(outBuf, offset: 32)
        )
        return (KERN_SUCCESS, parsed)
    }
}
