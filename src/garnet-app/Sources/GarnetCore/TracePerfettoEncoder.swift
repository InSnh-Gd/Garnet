import Foundation

public struct GarnetTraceRecord: Equatable, Sendable {
    public var gpuTscTicks: UInt64
    public var hostAbsNs: UInt64
    public var seqno: UInt64
    public var arg0: UInt64
    public var arg1: UInt64
    public var eventType: UInt32
    public var engineId: UInt32
    public var sessionId: UInt32
    public var pid: UInt32
    public var flags: UInt32
    public var reserved: UInt32

    public init(
        gpuTscTicks: UInt64 = 0,
        hostAbsNs: UInt64 = 0,
        seqno: UInt64 = 0,
        arg0: UInt64 = 0,
        arg1: UInt64 = 0,
        eventType: UInt32 = 0,
        engineId: UInt32 = 0,
        sessionId: UInt32 = 0,
        pid: UInt32 = 0,
        flags: UInt32 = 0,
        reserved: UInt32 = 0
    ) {
        self.gpuTscTicks = gpuTscTicks
        self.hostAbsNs = hostAbsNs
        self.seqno = seqno
        self.arg0 = arg0
        self.arg1 = arg1
        self.eventType = eventType
        self.engineId = engineId
        self.sessionId = sessionId
        self.pid = pid
        self.flags = flags
        self.reserved = reserved
    }
}

public enum GarnetTracePerfetto {
    public static let defaultTscHz: UInt64 = 100_000_000
    public static let traceRecordSize: Int = 64

    public static func loadLE32(_ buf: [UInt8], offset: Int) -> UInt32 {
        buf.withUnsafeBytes {
            UInt32(littleEndian: $0.loadUnaligned(fromByteOffset: offset, as: UInt32.self))
        }
    }

    public static func loadLE64(_ buf: [UInt8], offset: Int) -> UInt64 {
        buf.withUnsafeBytes {
            UInt64(littleEndian: $0.loadUnaligned(fromByteOffset: offset, as: UInt64.self))
        }
    }

    public static func decodeTraceRecord(_ buf: [UInt8], offset: Int) -> GarnetTraceRecord? {
        guard offset >= 0, offset + traceRecordSize <= buf.count else { return nil }
        return GarnetTraceRecord(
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

    public static func scaleTicksToNs(_ deltaTicks: UInt64, tscHz: UInt64) -> UInt64 {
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

    public static func calibrateNs(
        gpuTicks: UInt64,
        hostNs: UInt64,
        ancGpu: UInt64,
        ancHost: UInt64,
        tscHz: UInt64
    ) -> UInt64 {
        guard gpuTicks != 0, ancGpu != 0, tscHz != 0 else { return hostNs }
        if gpuTicks >= ancGpu {
            let deltaNs = scaleTicksToNs(gpuTicks - ancGpu, tscHz: tscHz)
            return ancHost <= (UInt64.max - deltaNs) ? (ancHost + deltaNs) : UInt64.max
        }
        let deltaNs = scaleTicksToNs(ancGpu - gpuTicks, tscHz: tscHz)
        return ancHost > deltaNs ? (ancHost - deltaNs) : 0
    }

    public static func trackUuid(forEventType ev: UInt32, engineId: UInt32) -> UInt64 {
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

    public static func processTrackUuid(forPid pid: UInt32) -> UInt64 {
        0x0001_0000_0000 | UInt64(pid)
    }

    public static func trackLabel(forEventType ev: UInt32, engineId: UInt32) -> String {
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

    public static func eventName(forType ev: UInt32) -> String {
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

    public static func parseProcessNameMap(psOutput: String) -> [UInt32: String] {
        var map: [UInt32: String] = [:]
        for rawLine in psOutput.components(separatedBy: .newlines) {
            let trimmed = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !trimmed.isEmpty else { continue }
            var idx = trimmed.startIndex
            while idx < trimmed.endIndex && !trimmed[idx].isWhitespace {
                idx = trimmed.index(after: idx)
            }
            let pidToken = String(trimmed[..<idx])
            guard let pid = UInt32(pidToken), pid > 0 else { continue }
            let rawComm = String(trimmed[idx...]).trimmingCharacters(in: .whitespacesAndNewlines)
            guard !rawComm.isEmpty else { continue }
            let base = DiagnosticsManager.processBasename(from: rawComm)
            if !base.isEmpty && base != "<unknown>" {
                map[pid] = base
            }
        }
        return map
    }

    public static func collectProcessNameMap(runner: CommandRunning) -> [UInt32: String] {
        let res = runner.run("/bin/ps", ["-axww", "-o", "pid=,comm="])
        guard res.exitCode == 0 else { return [:] }
        return parseProcessNameMap(psOutput: res.stdout)
    }

    public static func lookupProcessName(pid: UInt32, runner: CommandRunning) -> String? {
        guard pid > 0 else { return nil }
        let res = runner.run("/bin/ps", ["-ww", "-p", String(pid), "-o", "comm="])
        guard res.exitCode == 0 else { return nil }
        for rawLine in res.stdout.components(separatedBy: .newlines) {
            let trimmed = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            if !trimmed.isEmpty {
                let base = DiagnosticsManager.processBasename(from: trimmed)
                return (base.isEmpty || base == "<unknown>") ? nil : base
            }
        }
        return nil
    }

    public static func writeVarint(_ out: inout Data, _ v: UInt64) {
        var val = v
        while val >= 0x80 {
            out.append(UInt8((val & 0x7F) | 0x80))
            val >>= 7
        }
        out.append(UInt8(val))
    }

    public static func writeBytesField(_ out: inout Data, field: UInt64, bytes: Data) {
        writeVarint(&out, (field << 3) | 2)
        writeVarint(&out, UInt64(bytes.count))
        out.append(bytes)
    }

    public static func appendTrackDescriptor(_ out: inout Data, uuid: UInt64, label: String) {
        var td = Data()
        writeVarint(&td, (1 << 3) | 0); writeVarint(&td, uuid) // TrackDescriptor.uuid
        writeBytesField(&td, field: 2, bytes: Data(label.utf8)) // TrackDescriptor.name
        var pkt = Data()
        writeBytesField(&pkt, field: 60, bytes: td) // TracePacket.track_descriptor
        writeBytesField(&out, field: 1, bytes: pkt)
    }

    public static func appendProcessDescriptor(_ out: inout Data, pid: UInt32, processName: String?) {
        guard pid != 0, pid <= UInt32(Int32.max) else { return }
        var pd = Data()
        writeVarint(&pd, (1 << 3) | 0); writeVarint(&pd, UInt64(pid)) // ProcessDescriptor.pid
        let resolvedName = processName.flatMap { $0.isEmpty ? nil : $0 } ?? "pid-\(pid)"
        writeBytesField(&pd, field: 6, bytes: Data(resolvedName.utf8)) // ProcessDescriptor.process_name

        var td = Data()
        writeVarint(&td, (1 << 3) | 0); writeVarint(&td, processTrackUuid(forPid: pid)) // TrackDescriptor.uuid
        writeBytesField(&td, field: 3, bytes: pd) // TrackDescriptor.process

        var pkt = Data()
        writeBytesField(&pkt, field: 60, bytes: td) // TracePacket.track_descriptor
        writeBytesField(&out, field: 1, bytes: pkt)
    }

    public static func appendDebugAnnotationUInt(_ ev: inout Data, name: String, value: UInt64) {
        var da = Data()
        writeBytesField(&da, field: 10, bytes: Data(name.utf8)) // DebugAnnotation.name
        writeVarint(&da, (3 << 3) | 0); writeVarint(&da, value) // DebugAnnotation.uint_value
        writeBytesField(&ev, field: 4, bytes: da)               // TrackEvent.debug_annotations
    }

    public static func appendDebugAnnotationString(_ ev: inout Data, name: String, value: String) {
        var da = Data()
        writeBytesField(&da, field: 10, bytes: Data(name.utf8))  // DebugAnnotation.name
        writeBytesField(&da, field: 6, bytes: Data(value.utf8))  // DebugAnnotation.string_value
        writeBytesField(&ev, field: 4, bytes: da)                // TrackEvent.debug_annotations
    }

    public static func appendPerfettoPacket(
        _ out: inout Data,
        tsNs: UInt64,
        trackUuid: UInt64,
        rec: GarnetTraceRecord,
        processName: String? = nil,
        dropped: Bool = false
    ) {
        var ev = Data()
        writeVarint(&ev, (9 << 3) | 0); writeVarint(&ev, 3) // TYPE_INSTANT
        writeVarint(&ev, (11 << 3) | 0); writeVarint(&ev, trackUuid)
        let name = eventName(forType: rec.eventType)
        writeBytesField(&ev, field: 23, bytes: Data(name.utf8))
        appendDebugAnnotationUInt(&ev, name: "seqno", value: rec.seqno)
        appendDebugAnnotationUInt(&ev, name: "session_id", value: UInt64(rec.sessionId))
        appendDebugAnnotationUInt(&ev, name: "pid", value: UInt64(rec.pid))
        if rec.pid != 0, let processName, !processName.isEmpty {
            appendDebugAnnotationString(&ev, name: "process_name", value: processName)
        }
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

public struct GarnetTracePerfettoSession: Sendable {
    public private(set) var emittedTracks: Set<UInt64> = []
    public private(set) var emittedProcessPids: Set<UInt32> = []
    public private(set) var processNames: [UInt32: String]
    private var missedPids: Set<UInt32> = []
    private var dynamicLookupCount: Int = 0
    private let dynamicLookupLimit: Int

    public init(initialProcessNames: [UInt32: String] = [:], dynamicLookupLimit: Int = 64) {
        self.processNames = initialProcessNames
        self.dynamicLookupLimit = max(0, dynamicLookupLimit)
    }

    public mutating func emit(
        record rec: GarnetTraceRecord,
        tsNs: UInt64,
        dropped: Bool,
        into out: inout Data,
        runner: CommandRunning? = nil
    ) {
        let uuid = GarnetTracePerfetto.trackUuid(forEventType: rec.eventType, engineId: rec.engineId)
        if emittedTracks.insert(uuid).inserted {
            GarnetTracePerfetto.appendTrackDescriptor(
                &out,
                uuid: uuid,
                label: GarnetTracePerfetto.trackLabel(forEventType: rec.eventType, engineId: rec.engineId)
            )
        }

        var resolvedName: String?
        if rec.pid != 0 && rec.pid <= UInt32(Int32.max) {
            if let cached = processNames[rec.pid] {
                resolvedName = cached
            } else if let runner,
                      !missedPids.contains(rec.pid),
                      dynamicLookupCount < dynamicLookupLimit {
                dynamicLookupCount += 1
                if let lookedUp = GarnetTracePerfetto.lookupProcessName(pid: rec.pid, runner: runner) {
                    processNames[rec.pid] = lookedUp
                    resolvedName = lookedUp
                } else {
                    missedPids.insert(rec.pid)
                }
            }
            if emittedProcessPids.insert(rec.pid).inserted {
                GarnetTracePerfetto.appendProcessDescriptor(&out, pid: rec.pid, processName: resolvedName)
            }
        }

        GarnetTracePerfetto.appendPerfettoPacket(
            &out,
            tsNs: tsNs,
            trackUuid: uuid,
            rec: rec,
            processName: resolvedName,
            dropped: dropped
        )
    }
}
