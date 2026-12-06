import Foundation
import IOKit

enum TraceCLI {
    static let grntUserClientType: UInt32 = 0x4752_4E54 // 'GRNT'
    static let abiVersion: UInt64 = 2
    static let helloFlagMinor: UInt64 = 0x100
    static let selHello: UInt32 = 0
    static let selTraceCtrl: UInt32 = 57
    static let selTraceRead: UInt32 = 58
    static let traceOpEnable: UInt32 = 1
    static let traceOpDisable: UInt32 = 2
    static let defaultTscHz: UInt64 = 100_000_000
    static let traceCtrlInSize = 8
    static let traceCtrlOutSize = 40
    static let traceReadOutSize = 4096
    static let traceRecordSize = 64
    static let traceReadMaxRecs = 63

    struct TraceCtrlOut {
        var enabled: UInt32 = 0
        var ringEntries: UInt32 = 0
        var droppedCount: UInt64 = 0
        var tscHz: UInt64 = 0
        var anchorGpuTsc: UInt64 = 0
        var anchorHostNs: UInt64 = 0
    }

    struct TraceRecord {
        var gpuTscTicks: UInt64 = 0
        var hostAbsNs: UInt64 = 0
        var seqno: UInt64 = 0
        var arg0: UInt64 = 0
        var arg1: UInt64 = 0
        var eventType: UInt32 = 0
        var engineId: UInt32 = 0
        var sessionId: UInt32 = 0
        var pid: UInt32 = 0
        var flags: UInt32 = 0
        var reserved: UInt32 = 0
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
        var pftrace = Data()
        var emittedTracks = Set<UInt64>()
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
            let count = loadLE32(readBuf, offset: 0)
            let dropped = loadLE64(readBuf, offset: 8)
            let ancGpu = loadLE64(readBuf, offset: 16)
            let ancHost = loadLE64(readBuf, offset: 24)
            let hadNewDrops = dropped > lastDropped
            lastDropped = dropped
            let maxAvail = max(0, (readSize - traceRecordSize) / traceRecordSize)
            let n = min(Int(count), min(traceReadMaxRecs, maxAvail))
            for idx in 0..<n {
                let off = traceRecordSize + idx * traceRecordSize
                let rec = decodeTraceRecord(readBuf, offset: off)
                let tsNs = calibrateNs(
                    gpuTicks: rec.gpuTscTicks,
                    hostNs: rec.hostAbsNs,
                    ancGpu: ancGpu,
                    ancHost: ancHost,
                    tscHz: tscHz
                )
                let uuid = trackUuid(forEventType: rec.eventType, engineId: rec.engineId)
                if emittedTracks.insert(uuid).inserted {
                    appendTrackDescriptor(&pftrace, uuid: uuid, label: trackLabel(forEventType: rec.eventType, engineId: rec.engineId))
                }
                appendPerfettoPacket(&pftrace, tsNs: tsNs, trackUuid: uuid, rec: rec, dropped: hadNewDrops && idx == 0)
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

    private static func loadLE32(_ buf: [UInt8], offset: Int) -> UInt32 {
        buf.withUnsafeBytes {
            UInt32(littleEndian: $0.loadUnaligned(fromByteOffset: offset, as: UInt32.self))
        }
    }

    private static func loadLE64(_ buf: [UInt8], offset: Int) -> UInt64 {
        buf.withUnsafeBytes {
            UInt64(littleEndian: $0.loadUnaligned(fromByteOffset: offset, as: UInt64.self))
        }
    }

    private static func decodeTraceRecord(_ buf: [UInt8], offset: Int) -> TraceRecord {
        TraceRecord(
            gpuTscTicks: loadLE64(buf, offset: offset + 0),
            hostAbsNs:   loadLE64(buf, offset: offset + 8),
            seqno:       loadLE64(buf, offset: offset + 16),
            arg0:        loadLE64(buf, offset: offset + 24),
            arg1:        loadLE64(buf, offset: offset + 32),
            eventType:   loadLE32(buf, offset: offset + 40),
            engineId:    loadLE32(buf, offset: offset + 44),
            sessionId:   loadLE32(buf, offset: offset + 48),
            pid:         loadLE32(buf, offset: offset + 52),
            flags:       loadLE32(buf, offset: offset + 56),
            reserved:    loadLE32(buf, offset: offset + 60)
        )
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
            enabled:      loadLE32(outBuf, offset: 0),
            ringEntries:  loadLE32(outBuf, offset: 4),
            droppedCount: loadLE64(outBuf, offset: 8),
            tscHz:        loadLE64(outBuf, offset: 16),
            anchorGpuTsc: loadLE64(outBuf, offset: 24),
            anchorHostNs: loadLE64(outBuf, offset: 32)
        )
        return (KERN_SUCCESS, parsed)
    }

    private static func scaleTicksToNs(_ deltaTicks: UInt64, tscHz: UInt64) -> UInt64 {
        guard tscHz != 0 else { return 0 }
        if tscHz == defaultTscHz {
            let maxTicks = UInt64.max / 10
            return deltaTicks <= maxTicks ? (deltaTicks * 10) : UInt64.max
        }
        let nsPerSec: UInt64 = 1_000_000_000
        let mulLimit = UInt64.max / nsPerSec
        let wholeSec = deltaTicks / tscHz
        if wholeSec > mulLimit { return UInt64.max }
        let wholeNs = wholeSec * nsPerSec
        var rem = deltaTicks % tscHz
        var hz = tscHz
        while rem > mulLimit && hz > 1 {
            rem >>= 1
            hz >>= 1
        }
        let fracNs = hz > 0 ? ((rem * nsPerSec) / hz) : 0
        return wholeNs <= (UInt64.max - fracNs) ? (wholeNs + fracNs) : UInt64.max
    }

    private static func calibrateNs(gpuTicks: UInt64, hostNs: UInt64,
                                    ancGpu: UInt64, ancHost: UInt64, tscHz: UInt64) -> UInt64 {
        guard gpuTicks != 0, ancGpu != 0, tscHz != 0 else { return hostNs }
        if gpuTicks >= ancGpu {
            let deltaNs = scaleTicksToNs(gpuTicks - ancGpu, tscHz: tscHz)
            return ancHost <= (UInt64.max - deltaNs) ? (ancHost + deltaNs) : UInt64.max
        }
        let deltaNs = scaleTicksToNs(ancGpu - gpuTicks, tscHz: tscHz)
        return ancHost > deltaNs ? (ancHost - deltaNs) : 0
    }

    private static func writeVarint(_ out: inout Data, _ v: UInt64) {
        var val = v
        while val >= 0x80 {
            out.append(UInt8((val & 0x7F) | 0x80))
            val >>= 7
        }
        out.append(UInt8(val))
    }

    private static func writeBytesField(_ out: inout Data, field: UInt64, bytes: Data) {
        writeVarint(&out, (field << 3) | 2)
        writeVarint(&out, UInt64(bytes.count))
        out.append(bytes)
    }

    private static func trackUuid(forEventType ev: UInt32, engineId: UInt32) -> UInt64 {
        switch ev {
        case 1, 2:   return 0x1000 | UInt64(engineId & 0xFF) // GFX
        case 3, 4:   return 0x2000 | UInt64(engineId & 0xFF) // KCQ
        case 5, 6:   return 0x3000 | UInt64(engineId & 0xFF) // SDMA
        case 7, 8:   return 0x4000 | UInt64(engineId & 0xFF) // VCN
        case 9, 10:  return 0x5000 | UInt64(engineId & 0xFF) // Display OTG
        case 11, 12: return 0x6000                           // Power / GFXOFF / DPM
        default:     return 0x7000 | UInt64(engineId & 0xFF)
        }
    }

    private static func trackLabel(forEventType ev: UInt32, engineId: UInt32) -> String {
        switch ev {
        case 1, 2:   return "GPU GFX\(engineId)"
        case 3, 4:   return "GPU KCQ\(engineId)"
        case 5, 6:   return "GPU SDMA\(engineId)"
        case 7, 8:   return "GPU VCN\(engineId)"
        case 9, 10:  return "Display OTG\(engineId)"
        case 11, 12: return "Power GFXOFF/DPM"
        default:     return "GPU Event Track \(engineId)"
        }
    }

    private static func eventName(forType ev: UInt32) -> String {
        switch ev {
        case 0:  return "CLOCK_SYNC"
        case 1:  return "GFX_SUBMIT"
        case 2:  return "GFX_RETIRE"
        case 3:  return "KCQ_SUBMIT"
        case 4:  return "KCQ_RETIRE"
        case 5:  return "SDMA_SUBMIT"
        case 6:  return "SDMA_RETIRE"
        case 7:  return "VCN_SUBMIT"
        case 8:  return "VCN_RETIRE"
        case 9:  return "OTG_VBLANK"
        case 10: return "OTG_FLIP"
        case 11: return "GFXOFF"
        case 12: return "DPM"
        default: return "GPU_EV_\(ev)"
        }
    }

    private static func appendTrackDescriptor(_ out: inout Data, uuid: UInt64, label: String) {
        var td = Data()
        writeVarint(&td, (1 << 3) | 0); writeVarint(&td, uuid) // TrackDescriptor.uuid
        writeBytesField(&td, field: 2, bytes: Data(label.utf8)) // TrackDescriptor.name
        var pkt = Data()
        writeBytesField(&pkt, field: 60, bytes: td) // TracePacket.track_descriptor
        writeBytesField(&out, field: 1, bytes: pkt)
    }

    private static func appendDebugAnnotationUInt(_ ev: inout Data, name: String, value: UInt64) {
        var da = Data()
        writeBytesField(&da, field: 10, bytes: Data(name.utf8)) // DebugAnnotation.name
        writeVarint(&da, (3 << 3) | 0); writeVarint(&da, value) // DebugAnnotation.uint_value
        writeBytesField(&ev, field: 4, bytes: da)               // TrackEvent.debug_annotations
    }

    private static func appendPerfettoPacket(_ out: inout Data, tsNs: UInt64,
                                             trackUuid: UInt64, rec: TraceRecord, dropped: Bool) {
        var ev = Data()
        writeVarint(&ev, (9 << 3) | 0); writeVarint(&ev, 3) // TYPE_INSTANT
        writeVarint(&ev, (11 << 3) | 0); writeVarint(&ev, trackUuid)
        let name = eventName(forType: rec.eventType)
        writeBytesField(&ev, field: 23, bytes: Data(name.utf8))
        appendDebugAnnotationUInt(&ev, name: "seqno", value: rec.seqno)
        appendDebugAnnotationUInt(&ev, name: "session_id", value: UInt64(rec.sessionId))
        appendDebugAnnotationUInt(&ev, name: "pid", value: UInt64(rec.pid))
        appendDebugAnnotationUInt(&ev, name: "arg0", value: rec.arg0)
        appendDebugAnnotationUInt(&ev, name: "arg1", value: rec.arg1)

        var pkt = Data()
        writeVarint(&pkt, (8 << 3) | 0); writeVarint(&pkt, tsNs)
        writeVarint(&pkt, (10 << 3) | 0); writeVarint(&pkt, 1)
        writeBytesField(&pkt, field: 11, bytes: ev)
        if dropped {
            writeVarint(&pkt, (42 << 3) | 0); writeVarint(&pkt, 1)
        }
        writeBytesField(&out, field: 1, bytes: pkt)
    }
}
