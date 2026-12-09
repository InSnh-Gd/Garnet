import Foundation

public enum GarnetFanMode: UInt32, Codable, Equatable, Sendable {
    case auto = 0
    case manual = 1
    case override = 2

    public var key: String {
        switch self {
        case .auto: return "auto"
        case .manual: return "manual"
        case .override: return "override"
        }
    }

    public var displayLabel: String {
        switch self {
        case .auto: return "Auto (Firmware Curve)"
        case .manual: return "Manual (Floor Curve)"
        case .override: return "Thermal Override (Auto Failsafe)"
        }
    }

    public static func from(name: String) -> GarnetFanMode {
        switch name.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() {
        case "1", "manual": return .manual
        case "2", "override": return .override
        default: return .auto
        }
    }
}

public enum GarnetFanSource: UInt32, Codable, Equatable, Sendable {
    case none = 0
    case cli = 1
    case app = 2
    case smc = 3

    public var key: String {
        switch self {
        case .none: return "none"
        case .cli: return "cli"
        case .app: return "app"
        case .smc: return "smc"
        }
    }

    public static func from(name: String) -> GarnetFanSource {
        switch name.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() {
        case "1", "cli": return .cli
        case "2", "app": return .app
        case "3", "smc": return .smc
        default: return .none
        }
    }
}

public struct RDNA4FanStateSnapshot: Codable, Equatable, Sendable {
    public let version: UInt32
    public let mode: UInt32
    public let source: UInt32
    public let userPct: UInt32
    public let appliedMinPct: UInt32
    public let limitMinPct: UInt32
    public let limitMaxPct: UInt32
    public let overrideActive: Bool
    public let allowed: Bool
    public let fanRPM: UInt32
    public let fanPWMPct: UInt32
    public let reasonCode: UInt32

    public var modeEnum: GarnetFanMode {
        GarnetFanMode(rawValue: mode) ?? .auto
    }

    public var sourceEnum: GarnetFanSource {
        GarnetFanSource(rawValue: source) ?? .none
    }

    public var reasonDescription: String {
        GarnetFanControl.reasonLabel(for: reasonCode)
    }
}

public struct GarnetFanSnapshot: Codable, Equatable, Sendable {
    public let available: Bool
    public let mode: String
    public let source: String
    public let userPct: Int
    public let appliedMinPct: Int
    public let limitMinPct: Int
    public let limitMaxPct: Int
    public let overrideActive: Bool
    public let allowed: Bool
    public let reason: String?
    public let fanRPM: Int?
    public let fanPWMPct: Int?
    public let observedMaxRPM: Int?

    public init(
        available: Bool,
        mode: String = "auto",
        source: String = "none",
        userPct: Int = 0,
        appliedMinPct: Int = 0,
        limitMinPct: Int = 0,
        limitMaxPct: Int = 100,
        overrideActive: Bool = false,
        allowed: Bool = false,
        reason: String? = nil,
        fanRPM: Int? = nil,
        fanPWMPct: Int? = nil,
        observedMaxRPM: Int? = nil
    ) {
        self.available = available
        self.mode = mode
        self.source = source
        self.userPct = userPct
        self.appliedMinPct = appliedMinPct
        self.limitMinPct = limitMinPct
        self.limitMaxPct = limitMaxPct
        self.overrideActive = overrideActive
        self.allowed = allowed
        self.reason = reason
        self.fanRPM = fanRPM
        self.fanPWMPct = fanPWMPct
        self.observedMaxRPM = observedMaxRPM
    }

    public var sliderBounds: ClosedRange<Int> {
        GarnetFanControl.clampedSliderRange(limitMinPct: limitMinPct, limitMaxPct: limitMaxPct)
    }

    public var modeDisplayLabel: String {
        if !allowed {
            if let r = reason, !r.isEmpty, r != "ok", r != "none" {
                return "Read-only (\(r))"
            }
            return "Read-only"
        }
        if overrideActive || mode == "override" {
            return GarnetFanMode.override.displayLabel
        }
        return GarnetFanMode.from(name: mode).displayLabel
    }
}

public struct ParsedFanTarget: Equatable, Sendable {
    public let pwmPct: Int
    public let approximateFromRPM: Bool
    public let requestedRPM: Int?
    public let referenceMaxRPM: Int?
}

public enum GarnetFanControlError: Error, LocalizedError, Equatable {
    case invalidTarget(String)
    case outOfRange(String)

    public var errorDescription: String? {
        switch self {
        case .invalidTarget(let msg): return msg
        case .outOfRange(let msg): return msg
        }
    }
}

public enum GarnetFanControl {
    public static let ucABIVersion: UInt32 = 7
    public static let selFanGet: UInt32 = 22
    public static let selFanSet: UInt32 = 23
    public static let fanStateStructSize = 64
    public static let fanRequestStructSize = 16
    public static let flagLease: UInt32 = 1 << 0
    public static let defaultEstimatedMaxRPM = 3000

    public static func reasonLabel(for code: UInt32) -> String {
        switch code {
        case 0: return "ok"
        case 1: return "disabled-by-boot-arg"
        case 2: return "unverified-smu-if"
        case 3: return "od-unsupported"
        case 4: return "pmfw-reject"
        case 5: return "thermal-override"
        case 6: return "telemetry-stale"
        case 7: return "power-transition"
        case 8: return "smu-offline"
        default: return "code-\(code)"
        }
    }

    public static func clampedSliderRange(limitMinPct: Int, limitMaxPct: Int) -> ClosedRange<Int> {
        let lo = max(0, min(100, limitMinPct))
        let hi = max(lo, min(100, limitMaxPct > 0 ? limitMaxPct : 100))
        return lo...hi
    }

    public static func parseFanTarget(_ raw: String, observedMaxRPM: Int? = nil) throws -> ParsedFanTarget {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else {
            throw GarnetFanControlError.invalidTarget("Fan target cannot be empty; pass <0-100>% (for example 50%)")
        }
        let lower = trimmed.lowercased()
        if lower.hasSuffix("%") {
            let numStr = String(lower.dropLast()).trimmingCharacters(in: .whitespaces)
            guard let pct = Int(numStr) else {
                throw GarnetFanControlError.invalidTarget("Invalid PWM percentage '\(raw)'; expected an integer 0-100%")
            }
            guard (0...100).contains(pct) else {
                throw GarnetFanControlError.outOfRange("PWM percentage \(pct)% is out of range (must be 0-100%)")
            }
            return ParsedFanTarget(pwmPct: pct, approximateFromRPM: false, requestedRPM: nil, referenceMaxRPM: nil)
        }
        if lower.hasSuffix("rpm") {
            let numStr = String(lower.dropLast(3)).trimmingCharacters(in: .whitespaces)
            guard let rpm = Int(numStr) else {
                throw GarnetFanControlError.invalidTarget("Invalid RPM value '\(raw)'; expected an integer followed by rpm")
            }
            guard rpm >= 0 && rpm <= 20_000 else {
                throw GarnetFanControlError.outOfRange("RPM value \(rpm) is out of range (0-20000)")
            }
            let maxRPM = (observedMaxRPM ?? 0) > 0 ? observedMaxRPM! : defaultEstimatedMaxRPM
            let pct: Int
            if rpm == 0 {
                pct = 0
            } else {
                pct = min(100, max(0, (rpm * 100 + maxRPM / 2) / maxRPM))
            }
            return ParsedFanTarget(pwmPct: pct, approximateFromRPM: true, requestedRPM: rpm, referenceMaxRPM: maxRPM)
        }
        throw GarnetFanControlError.invalidTarget("Unsupported fan target '\(raw)'; specify a percentage such as 50% (or an approximate RPM such as 1500rpm)")
    }

    public static func encodeFanRequest(mode: GarnetFanMode, pct: Int, lease: Bool) -> [UInt8] {
        let clampedPct = UInt32(max(0, min(100, pct)))
        let flags: UInt32 = lease ? flagLease : 0
        var buf = [UInt8](repeating: 0, count: fanRequestStructSize)
        writeLE32(&buf, offset: 0, value: ucABIVersion)
        writeLE32(&buf, offset: 4, value: mode.rawValue)
        writeLE32(&buf, offset: 8, value: clampedPct)
        writeLE32(&buf, offset: 12, value: flags)
        return buf
    }

    public static func decodeFanState(_ bytes: [UInt8]) -> RDNA4FanStateSnapshot? {
        guard bytes.count >= fanStateStructSize else { return nil }
        return RDNA4FanStateSnapshot(
            version: readLE32(bytes, offset: 0),
            mode: readLE32(bytes, offset: 4),
            source: readLE32(bytes, offset: 8),
            userPct: readLE32(bytes, offset: 12),
            appliedMinPct: readLE32(bytes, offset: 16),
            limitMinPct: readLE32(bytes, offset: 20),
            limitMaxPct: readLE32(bytes, offset: 24),
            overrideActive: readLE32(bytes, offset: 28) != 0,
            allowed: readLE32(bytes, offset: 32) != 0,
            fanRPM: readLE32(bytes, offset: 36),
            fanPWMPct: readLE32(bytes, offset: 40),
            reasonCode: readLE32(bytes, offset: 44)
        )
    }

    public static func buildCLIArgsForSet(pct: Int, lease: Bool = false) -> [String] {
        let clamped = max(0, min(100, pct))
        var args = ["fan", "set", "\(clamped)%"]
        if lease {
            args.append("--lease")
        }
        return args
    }

    public static func buildCLIArgsForAuto() -> [String] {
        ["fan", "auto"]
    }

    /// Unprivileged status reader backed by Garnet,Fan and PerformanceStatistics in IORegistry.
    public static func readSnapshot(env: HostEnvironment) -> GarnetFanSnapshot {
        let driverIoreg = env.runner.run("/usr/sbin/ioreg", ["-rc", "GarnetDriver", "-d", "2"]).stdout
        let accelIoreg = env.runner.run("/usr/sbin/ioreg", ["-rc", "GarnetAccelerator", "-d", "2"]).stdout
        return parseIoregFanSnapshot(driverIoreg: driverIoreg, accelIoreg: accelIoreg)
    }

    public static func parseIoregFanSnapshot(driverIoreg: String, accelIoreg: String) -> GarnetFanSnapshot {
        var foundFanDict = false
        var mode = "auto"
        var source = "none"
        var userPct = 0
        var appliedMinPct = 0
        var limitMinPct = 0
        var limitMaxPct = 100
        var overrideActive = false
        var allowed = false
        var reason: String?
        var observedMaxRPM: Int?
        var fanRPM: Int?
        var fanPWMPct: Int?

        if let fanBody = extractDictionaryBody(named: "Garnet,Fan", from: driverIoreg) {
            foundFanDict = true
            if let v = parseDictString(key: "mode", in: fanBody) {
                mode = GarnetFanMode.from(name: v).key
            } else if let n = parseDictInt(key: "mode", in: fanBody) {
                mode = (GarnetFanMode(rawValue: UInt32(max(0, n))) ?? .auto).key
            }
            if let v = parseDictString(key: "source", in: fanBody) {
                source = GarnetFanSource.from(name: v).key
            } else if let n = parseDictInt(key: "source", in: fanBody) {
                source = (GarnetFanSource(rawValue: UInt32(max(0, n))) ?? .none).key
            }
            if let v = parseDictInt(key: "pct", in: fanBody) {
                userPct = max(0, min(100, v))
            }
            if let v = parseDictInt(key: "appliedMinPct", in: fanBody) {
                appliedMinPct = max(0, min(100, v))
            }
            if let v = parseDictInt(key: "limitMinPct", in: fanBody) {
                limitMinPct = max(0, min(100, v))
            }
            if let v = parseDictInt(key: "limitMaxPct", in: fanBody), v > 0 {
                limitMaxPct = max(0, min(100, v))
            }
            if let b = parseDictBool(key: "override", in: fanBody) {
                overrideActive = b
            }
            if let b = parseDictBool(key: "allowed", in: fanBody) {
                allowed = b
            }
            if let r = parseDictString(key: "reason", in: fanBody), !r.isEmpty {
                reason = r
            } else if let rc = parseDictInt(key: "reason", in: fanBody) {
                reason = reasonLabel(for: UInt32(max(0, rc)))
            }
            if let maxRpm = parseDictInt(key: "rpmEstMax", in: fanBody), maxRpm > 0 {
                observedMaxRPM = maxRpm
            }
        }

        if let perfBody = extractDictionaryBody(named: "PerformanceStatistics", from: accelIoreg)
            ?? extractDictionaryBody(named: "PerformanceStatistics", from: driverIoreg) {
            if let rpm = parseDictInt(key: "Fan Speed(RPM)", in: perfBody) {
                fanRPM = rpm
            }
            if let pwm = parseDictInt(key: "Fan Speed(%)", in: perfBody) {
                fanPWMPct = pwm
            }
        }

        // Fall back to Garnet,Thermal summary line ("52 C, fan 1400 RPM (45%)") if PerformanceStatistics lacked RPM.
        if fanRPM == nil || fanPWMPct == nil {
            for rawLine in driverIoreg.components(separatedBy: .newlines) {
                if rawLine.contains("\"Garnet,Thermal\"") {
                    if fanRPM == nil, let rpm = firstRegexInt(pattern: #"(\d+)\s*RPM"#, in: rawLine) {
                        fanRPM = rpm
                    }
                    if fanPWMPct == nil, let pwm = firstRegexInt(pattern: #"(\d+)\s*%"#, in: rawLine) {
                        fanPWMPct = pwm
                    }
                    break
                }
            }
        }

        let available = foundFanDict || fanRPM != nil || fanPWMPct != nil
        return GarnetFanSnapshot(
            available: available,
            mode: mode,
            source: source,
            userPct: userPct,
            appliedMinPct: appliedMinPct,
            limitMinPct: limitMinPct,
            limitMaxPct: limitMaxPct,
            overrideActive: overrideActive,
            allowed: allowed,
            reason: reason,
            fanRPM: fanRPM,
            fanPWMPct: fanPWMPct,
            observedMaxRPM: observedMaxRPM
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

    private static func extractDictionaryBody(named name: String, from text: String) -> String? {
        let needle = "\"\(name)\""
        guard let keyRange = text.range(of: needle) else { return nil }
        guard let openBrace = text[keyRange.upperBound...].firstIndex(of: "{") else { return nil }
        var depth = 0
        var idx = openBrace
        while idx < text.endIndex {
            let ch = text[idx]
            if ch == "{" {
                depth += 1
            } else if ch == "}" {
                depth -= 1
                if depth == 0 {
                    return String(text[text.index(after: openBrace)..<idx])
                }
            }
            idx = text.index(after: idx)
        }
        return nil
    }

    private static func parseDictString(key: String, in body: String) -> String? {
        let escaped = NSRegularExpression.escapedPattern(for: key)
        let pattern = "\"\(escaped)\"\\s*=\\s*\"([^\"]*)\""
        guard let re = try? NSRegularExpression(pattern: pattern),
              let m = re.firstMatch(in: body, range: NSRange(body.startIndex..., in: body)),
              let r = Range(m.range(at: 1), in: body) else {
            return nil
        }
        return String(body[r])
    }

    private static func parseDictInt(key: String, in body: String) -> Int? {
        let escaped = NSRegularExpression.escapedPattern(for: key)
        let pattern = "\"\(escaped)\"\\s*=\\s*(-?[0-9]+)"
        guard let re = try? NSRegularExpression(pattern: pattern),
              let m = re.firstMatch(in: body, range: NSRange(body.startIndex..., in: body)),
              let r = Range(m.range(at: 1), in: body) else {
            return nil
        }
        return Int(body[r])
    }

    private static func parseDictBool(key: String, in body: String) -> Bool? {
        let escaped = NSRegularExpression.escapedPattern(for: key)
        let pattern = "\"\(escaped)\"\\s*=\\s*(Yes|No|true|false|1|0)"
        guard let re = try? NSRegularExpression(pattern: pattern, options: [.caseInsensitive]),
              let m = re.firstMatch(in: body, range: NSRange(body.startIndex..., in: body)),
              let r = Range(m.range(at: 1), in: body) else {
            return nil
        }
        switch body[r].lowercased() {
        case "yes", "true", "1": return true
        case "no", "false", "0": return false
        default: return nil
        }
    }

    private static func firstRegexInt(pattern: String, in text: String) -> Int? {
        guard let re = try? NSRegularExpression(pattern: pattern),
              let m = re.firstMatch(in: text, range: NSRange(text.startIndex..., in: text)),
              let r = Range(m.range(at: 1), in: text) else {
            return nil
        }
        return Int(text[r])
    }
}
