import Foundation
import IOKit

enum TraceCLI {
    static let grntUserClientType: UInt32 = 0x4752_4E54 // 'GRNT'
    static let selTraceCtrl: UInt32 = 57
    static let selTraceRead: UInt32 = 58
    static let traceOpEnable: UInt32 = 1
    static let traceOpDisable: UInt32 = 2
    static let traceTscHz: UInt64 = 100_000_000

    struct TraceCtrlIn {
        var op: UInt32 = 0
        var flags: UInt32 = 0
    }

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
            if a == "--duration", i + 1 < args.count {
                durationSec = Double(args[i + 1]) ?? 3.0
                i += 2
            } else if a == "--out", i + 1 < args.count {
                outPath = args[i + 1]
                i += 2
            } else if a == "--help" || a == "-h" {
                print("Usage: garnetctl trace --duration <seconds> --out <file.pftrace>")
                return 0
            } else {
                i += 1
            }
        }
        if durationSec <= 0.0 || durationSec > 300.0 {
            fputs("garnetctl trace: duration must be between 0.1 and 300 seconds\n", stderr)
            return 2
        }

        let svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("GarnetAccelerator"))
        if svc == IO_OBJECT_NULL {
            fputs("garnetctl trace: GarnetAccelerator service not found\n", stderr)
            return 1
        }
        defer { IOObjectRelease(svc) }

        var conn: io_connect_t = 0
        let openRc = IOServiceOpen(svc, mach_task_self_, grntUserClientType, &conn)
        if openRc != KERN_SUCCESS {
            fputs("garnetctl trace: failed to open GRNT user client (requires root/admin)\n", stderr)
            return 1
        }
        defer { IOServiceClose(conn) }

        var enableIn = TraceCtrlIn(op: traceOpEnable, flags: 0)
        var ctrlOut = TraceCtrlOut()
        var ctrlOutSize = MemoryLayout<TraceCtrlOut>.size
        let enRc = IOConnectCallStructMethod(
            conn, selTraceCtrl,
            &enableIn, MemoryLayout<TraceCtrlIn>.size,
            &ctrlOut, &ctrlOutSize
        )
        if enRc != KERN_SUCCESS {
            fputs("garnetctl trace: failed to enable kernel trace ring (admin required)\n", stderr)
            return 1
        }

        var pftrace = Data()
        appendTrackDescriptors(&pftrace)
        let deadline = Date().addingTimeInterval(durationSec)
        var readBuf = [UInt8](repeating: 0, count: 4096)
        var totalRecords: UInt64 = 0
        var lastDropped: UInt64 = 0

        func drainOnce() -> Int {
            var readSize = readBuf.count
            let rdRc = readBuf.withUnsafeMutableBytes { raw -> kern_return_t in
                IOConnectCallStructMethod(conn, selTraceRead, nil, 0, raw.baseAddress, &readSize)
            }
            guard rdRc == KERN_SUCCESS, readSize >= 64 else { return 0 }
            let count = readBuf.withUnsafeBytes { $0.load(fromByteOffset: 0, as: UInt32.self) }
            let dropped = readBuf.withUnsafeBytes { $0.load(fromByteOffset: 8, as: UInt64.self) }
            let ancGpu = readBuf.withUnsafeBytes { $0.load(fromByteOffset: 16, as: UInt64.self) }
            let ancHost = readBuf.withUnsafeBytes { $0.load(fromByteOffset: 24, as: UInt64.self) }
            let hadNewDrops = dropped > lastDropped
            lastDropped = dropped
            let n = min(Int(count), 63)
            for idx in 0..<n {
                let off = 64 + idx * 64
                let rec = readBuf.withUnsafeBytes { $0.load(fromByteOffset: off, as: TraceRecord.self) }
                let tsNs = calibrateNs(gpuTicks: rec.gpuTscTicks, hostNs: rec.hostAbsNs,
                                       ancGpu: ancGpu, ancHost: ancHost)
                appendPerfettoPacket(&pftrace, tsNs: tsNs, rec: rec, dropped: hadNewDrops && idx == 0)
                totalRecords += 1
            }
            return n
        }

        while Date() < deadline {
            if drainOnce() < 63 {
                usleep(5_000)
            }
        }
        // Final drain pass before disabling to avoid dropping tail events.
        for _ in 0..<16 {
            if drainOnce() == 0 { break }
        }

        var disIn = TraceCtrlIn(op: traceOpDisable, flags: 0)
        var disOut = TraceCtrlOut()
        var disOutSize = MemoryLayout<TraceCtrlOut>.size
        _ = IOConnectCallStructMethod(conn, selTraceCtrl, &disIn, MemoryLayout<TraceCtrlIn>.size, &disOut, &disOutSize)

        do {
            try pftrace.write(to: URL(fileURLWithPath: outPath))
            print("Wrote \(totalRecords) GPU trace events (dropped: \(lastDropped)) to \(outPath)")
            return 0
        } catch {
            fputs("garnetctl trace: failed to write output file: \(error.localizedDescription)\n", stderr)
            return 1
        }
    }

    private static func calibrateNs(gpuTicks: UInt64, hostNs: UInt64, ancGpu: UInt64, ancHost: UInt64) -> UInt64 {
        guard gpuTicks != 0, ancGpu != 0 else { return hostNs }
        if gpuTicks >= ancGpu {
            let dt = gpuTicks - ancGpu
            return ancHost &+ (dt &* 10) // 100 MHz => 10 ns/tick
        }
        let dt = (ancGpu - gpuTicks) &* 10
        return ancHost > dt ? (ancHost - dt) : 0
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
        default:     return 0x7000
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

    private static func appendTrackDescriptors(_ out: inout Data) {
        let tracks: [(UInt64, String)] = [
            (0x1000, "GPU GFX"),
            (0x2000, "GPU KCQ Compute"),
            (0x3000, "GPU SDMA"),
            (0x4000, "GPU VCN0"),
            (0x4001, "GPU VCN1"),
            (0x5000, "Display OTG"),
            (0x6000, "Power GFXOFF/DPM"),
        ]
        for (uuid, label) in tracks {
            var td = Data()
            writeVarint(&td, (1 << 3) | 0); writeVarint(&td, uuid) // TrackDescriptor.uuid
            writeBytesField(&td, field: 2, bytes: Data(label.utf8)) // TrackDescriptor.name
            var pkt = Data()
            writeBytesField(&pkt, field: 60, bytes: td) // TracePacket.track_descriptor
            writeBytesField(&out, field: 1, bytes: pkt)
        }
    }

    private static func appendPerfettoPacket(_ out: inout Data, tsNs: UInt64, rec: TraceRecord, dropped: Bool) {
        var ev = Data()
        writeVarint(&ev, (9 << 3) | 0); writeVarint(&ev, 3) // TYPE_INSTANT
        writeVarint(&ev, (11 << 3) | 0); writeVarint(&ev, trackUuid(forEventType: rec.eventType, engineId: rec.engineId))
        let name = eventName(forType: rec.eventType)
        writeBytesField(&ev, field: 23, bytes: Data(name.utf8))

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
