import Foundation

public struct RDNA4HdrRefWhiteHeadSnapshot: Codable, Equatable, Sendable {
    public let displayIndex: Int
    public let online: Bool
    public let hdrActive: Bool
    public let effectiveNits: Int
    public let configuredNits: Int
    public let peakNits: Int
    public let sliderMaxNits: Int
    public let source: String
    public let lutActive: Bool
    public let sliderEnabled: Bool
    public let sliderLocked: Bool
    public let sliderForced: Bool

    public init(
        displayIndex: Int,
        online: Bool,
        hdrActive: Bool,
        effectiveNits: Int,
        configuredNits: Int,
        peakNits: Int,
        sliderMaxNits: Int,
        source: String,
        lutActive: Bool,
        sliderEnabled: Bool,
        sliderLocked: Bool,
        sliderForced: Bool = false
    ) {
        self.displayIndex = displayIndex
        self.online = online
        self.hdrActive = hdrActive
        self.effectiveNits = effectiveNits
        self.configuredNits = configuredNits
        self.peakNits = peakNits
        self.sliderMaxNits = sliderMaxNits
        self.source = source
        self.lutActive = lutActive
        self.sliderEnabled = sliderEnabled
        self.sliderLocked = sliderLocked
        self.sliderForced = sliderForced
    }
}

public struct RDNA4HdrRefWhiteStateSnapshot: Codable, Equatable, Sendable {
    public let version: UInt32
    public let bootArgNits: Int
    public let sliderAllowed: Bool
    public let sliderMode: Int
    public let heads: [RDNA4HdrRefWhiteHeadSnapshot]

    public init(
        version: UInt32,
        bootArgNits: Int,
        sliderAllowed: Bool,
        sliderMode: Int? = nil,
        heads: [RDNA4HdrRefWhiteHeadSnapshot]
    ) {
        self.version = version
        self.bootArgNits = bootArgNits
        self.sliderAllowed = sliderAllowed
        self.sliderMode = sliderMode ?? (sliderAllowed ? 1 : 0)
        self.heads = heads
    }
}

public struct GarnetHdrRefWhiteIoregSnapshot: Codable, Equatable, Sendable {
    public let available: Bool
    public let effectiveNits: Int
    public let bootArgNits: Int
    public let sliderEnabled: Bool
    public let sliderMode: Int

    public init(
        available: Bool = false,
        effectiveNits: Int = GarnetHdrRefWhiteControl.defaultNits,
        bootArgNits: Int = 0,
        sliderEnabled: Bool = true,
        sliderMode: Int? = nil
    ) {
        self.available = available
        self.effectiveNits = effectiveNits
        self.bootArgNits = bootArgNits
        self.sliderEnabled = sliderEnabled
        self.sliderMode = sliderMode ?? (sliderEnabled ? 1 : 0)
    }
}

public enum GarnetHdrRefWhiteError: Error, LocalizedError, Equatable {
    case invalidValue(String)
    case outOfRange(String)

    public var errorDescription: String? {
        switch self {
        case .invalidValue(let msg): return msg
        case .outOfRange(let msg): return msg
        }
    }
}

public enum GarnetHdrRefWhiteControl {
    public static let abiVersion: UInt32 = 1
    public static let selHdrRefWhiteGet: UInt32 = 26
    public static let selHdrRefWhiteSet: UInt32 = 27
    public static let requestStructSize = 16
    public static let headStateStructSize = 40
    public static let stateHeaderSize = 16
    public static let stateStructSize = 176
    public static let maxHeads = 4
    public static let displayAll: UInt32 = 0xFF
    public static let defaultNits = 203
    public static let minNits = 80
    public static let maxNits = 1000

    // Must match GarnetUserClientABI.h RDNA4_HDR_REFWHITE_FLAG_* bit positions exactly.
    public static let flagHdrActive: UInt32 = 1 << 0
    public static let flagSliderEnabled: UInt32 = 1 << 1
    public static let flagSliderLocked: UInt32 = 1 << 2
    public static let flagOnline: UInt32 = 1 << 3
    public static let flagLutActive: UInt32 = 1 << 4
    public static let flagSliderForced: UInt32 = 1 << 5

    public static func sourceLabel(for code: UInt32) -> String {
        switch code {
        case 0: return "default"
        case 1: return "bootarg"
        case 2: return "live"
        case 3: return "slider"
        default: return "unknown-\(code)"
        }
    }

    public static func normalizeBootArgNits(_ raw: Int) -> Int {
        if raw == 0 || raw == defaultNits {
            return 0
        }
        return min(max(raw, minNits), maxNits)
    }

    public static func parseBootArgNits(_ raw: String?) -> Int {
        guard let raw, let parsed = Int(raw.trimmingCharacters(in: .whitespacesAndNewlines)) else {
            return 0
        }
        if parsed <= 0 {
            return 0
        }
        return normalizeBootArgNits(parsed)
    }

    public static func parseRefWhiteArg(_ raw: String) throws -> Int {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if trimmed == "auto" || trimmed == "default" || trimmed == "bypass" || trimmed == "0" {
            return 0
        }
        var numeric = trimmed
        if numeric.hasSuffix("nits") {
            numeric = String(numeric.dropLast(4)).trimmingCharacters(in: .whitespaces)
        } else if numeric.hasSuffix("nit") {
            numeric = String(numeric.dropLast(3)).trimmingCharacters(in: .whitespaces)
        }
        guard let value = Int(numeric) else {
            throw GarnetHdrRefWhiteError.invalidValue(
                "Invalid HDR reference white '\(raw)'; expected auto or \(minNits)..\(maxNits) nits"
            )
        }
        guard value >= minNits && value <= maxNits else {
            throw GarnetHdrRefWhiteError.outOfRange(
                "HDR reference white \(value) nits is out of range (expected auto or \(minNits)..\(maxNits) nits)"
            )
        }
        return value
    }

    public static func parseDisplayTarget(_ raw: String) throws -> UInt32 {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if trimmed == "all" || trimmed == "*" {
            return displayAll
        }
        guard let idx = Int(trimmed), idx >= 0, idx < maxHeads else {
            throw GarnetHdrRefWhiteError.invalidValue(
                "Invalid --display '\(raw)'; expected 0..\(maxHeads - 1) or all"
            )
        }
        return UInt32(idx)
    }

    public static func encodeRequest(displayIndex: UInt32, refWhiteNits: Int) -> [UInt8] {
        var buf = [UInt8](repeating: 0, count: requestStructSize)
        let nitsVal: UInt32 = (refWhiteNits == 0)
            ? 0
            : UInt32(min(max(refWhiteNits, minNits), maxNits))
        writeLE32(&buf, offset: 0, value: abiVersion)
        writeLE32(&buf, offset: 4, value: displayIndex)
        writeLE32(&buf, offset: 8, value: nitsVal)
        writeLE32(&buf, offset: 12, value: 0)
        return buf
    }

    public static func decodeState(_ bytes: [UInt8]) -> RDNA4HdrRefWhiteStateSnapshot? {
        guard bytes.count >= stateStructSize else { return nil }
        let version = readLE32(bytes, offset: 0)
        let bootArgNits = Int(readLE32(bytes, offset: 4))
        let rawSliderMode = Int(readLE32(bytes, offset: 8))
        let sliderMode = (rawSliderMode == 0) ? 0 : ((rawSliderMode == 2) ? 2 : 1)
        let sliderAllowed = sliderMode != 0
        let rawCount = Int(readLE32(bytes, offset: 12))
        let count = min(max(rawCount, 0), maxHeads)

        var heads: [RDNA4HdrRefWhiteHeadSnapshot] = []
        heads.reserveCapacity(count)
        for i in 0..<count {
            let base = stateHeaderSize + i * headStateStructSize
            let dispIdx = Int(readLE32(bytes, offset: base + 0))
            let online = readLE32(bytes, offset: base + 4) != 0
            let hdrActive = readLE32(bytes, offset: base + 8) != 0
            let effNits = Int(readLE32(bytes, offset: base + 12))
            let cfgNits = Int(readLE32(bytes, offset: base + 16))
            let peakNits = Int(readLE32(bytes, offset: base + 20))
            let sliderMaxNits = Int(readLE32(bytes, offset: base + 24))
            let source = sourceLabel(for: readLE32(bytes, offset: base + 28))
            let flags = readLE32(bytes, offset: base + 32)
            heads.append(RDNA4HdrRefWhiteHeadSnapshot(
                displayIndex: dispIdx,
                online: online || ((flags & flagOnline) != 0),
                hdrActive: hdrActive || ((flags & flagHdrActive) != 0),
                effectiveNits: effNits,
                configuredNits: cfgNits,
                peakNits: peakNits,
                sliderMaxNits: sliderMaxNits,
                source: source,
                lutActive: (flags & flagLutActive) != 0,
                sliderEnabled: (flags & flagSliderEnabled) != 0,
                sliderLocked: (flags & flagSliderLocked) != 0,
                sliderForced: (flags & flagSliderForced) != 0
            ))
        }
        return RDNA4HdrRefWhiteStateSnapshot(
            version: version,
            bootArgNits: bootArgNits,
            sliderAllowed: sliderAllowed,
            sliderMode: sliderMode,
            heads: heads
        )
    }

    public static func collectIoregSnapshot(env: GarnetEnvironment) -> GarnetHdrRefWhiteIoregSnapshot {
        let driverIoreg = env.runner.run("/usr/sbin/ioreg", ["-rc", "GarnetDriver", "-d", "2"]).stdout
        return parseIoregSnapshot(driverIoreg: driverIoreg)
    }

    public static func parseIoregSnapshot(driverIoreg: String) -> GarnetHdrRefWhiteIoregSnapshot {
        let eff = parseIntProperty(key: "Garnet,HdrRefWhiteNits", in: driverIoreg)
        let bootArg = parseIntProperty(key: "Garnet,HdrRefWhiteBootArgNits", in: driverIoreg)
        let slider = parseBoolProperty(key: "Garnet,HdrSliderEnabled", in: driverIoreg)
        let rawMode = parseIntProperty(key: "Garnet,HdrSliderMode", in: driverIoreg)
        let resolvedMode: Int
        if let rawMode {
            resolvedMode = (rawMode == 0) ? 0 : ((rawMode == 2) ? 2 : 1)
        } else {
            resolvedMode = (slider ?? true) ? 1 : 0
        }
        let available = (eff != nil || bootArg != nil || slider != nil || rawMode != nil)
        return GarnetHdrRefWhiteIoregSnapshot(
            available: available,
            effectiveNits: eff ?? defaultNits,
            bootArgNits: bootArg ?? 0,
            sliderEnabled: slider ?? (resolvedMode != 0),
            sliderMode: resolvedMode
        )
    }

    private static func writeLE32(_ buf: inout [UInt8], offset: Int, value: UInt32) {
        buf[offset] = UInt8(value & 0xFF)
        buf[offset + 1] = UInt8((value >> 8) & 0xFF)
        buf[offset + 2] = UInt8((value >> 16) & 0xFF)
        buf[offset + 3] = UInt8((value >> 24) & 0xFF)
    }

    private static func readLE32(_ buf: [UInt8], offset: Int) -> UInt32 {
        UInt32(buf[offset])
            | (UInt32(buf[offset + 1]) << 8)
            | (UInt32(buf[offset + 2]) << 16)
            | (UInt32(buf[offset + 3]) << 24)
    }

    private static func parseIntProperty(key: String, in text: String) -> Int? {
        let escaped = NSRegularExpression.escapedPattern(for: key)
        let pattern = "\"\(escaped)\"\\s*=\\s*([0-9]+)"
        guard let re = try? NSRegularExpression(pattern: pattern),
              let m = re.firstMatch(in: text, range: NSRange(text.startIndex..., in: text)),
              let r = Range(m.range(at: 1), in: text) else {
            return nil
        }
        return Int(text[r])
    }

    private static func parseBoolProperty(key: String, in text: String) -> Bool? {
        let escaped = NSRegularExpression.escapedPattern(for: key)
        let pattern = "\"\(escaped)\"\\s*=\\s*(Yes|No|true|false|1|0)"
        guard let re = try? NSRegularExpression(pattern: pattern, options: [.caseInsensitive]),
              let m = re.firstMatch(in: text, range: NSRange(text.startIndex..., in: text)),
              let r = Range(m.range(at: 1), in: text) else {
            return nil
        }
        switch text[r].lowercased() {
        case "yes", "true", "1": return true
        case "no", "false", "0": return false
        default: return nil
        }
    }
}
