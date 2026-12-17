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

public struct GarnetFanCurvePoint: Codable, Equatable, Sendable {
    public let tempC: Int
    public let pwmPct: Int

    public init(tempC: Int, pwmPct: Int) {
        self.tempC = tempC
        self.pwmPct = pwmPct
    }
}

public struct GarnetFanCurve: Codable, Equatable, Sendable {
    public static let pointCount = 5
    public let points: [GarnetFanCurvePoint]

    public init(points: [GarnetFanCurvePoint]) {
        self.points = points
    }

    public func formatSpec() -> String {
        points.map { "\($0.tempC):\($0.pwmPct)" }.joined(separator: ",")
    }
}

public struct GarnetOdSnapshot: Codable, Equatable, Sendable {
    public let available: Bool
    public let allowed: Bool
    public let pptAllowed: Bool
    public let fanCurveSupported: Bool
    public let zeroRpmSupported: Bool
    public let pptSupported: Bool
    public let fanMode: String
    public let customCurve: Bool
    public let curvePoints: [GarnetFanCurvePoint]
    public let pwmMinPct: Int
    public let pwmMaxPct: Int
    public let tempMinC: Int
    public let tempMaxC: Int
    public let zeroRpmEnable: Bool
    public let zeroRpmStopTempC: Int
    public let zeroRpmHysteresisC: Int
    public let baselineZeroRpmStopTempC: Int
    public let pptActive: Bool
    public let pptOffsetPct: Int
    public let pptMinPct: Int
    public let pptMaxPct: Int
    public let pptBaselinePct: Int
    public let s3ReapplyCount: Int
    public let reason: String?

    public init(
        available: Bool = false,
        allowed: Bool = false,
        pptAllowed: Bool = false,
        fanCurveSupported: Bool = false,
        zeroRpmSupported: Bool = false,
        pptSupported: Bool = false,
        fanMode: String = "auto",
        customCurve: Bool = false,
        curvePoints: [GarnetFanCurvePoint] = [],
        pwmMinPct: Int = 0,
        pwmMaxPct: Int = 100,
        tempMinC: Int = 0,
        tempMaxC: Int = 100,
        zeroRpmEnable: Bool = false,
        zeroRpmStopTempC: Int = 0,
        zeroRpmHysteresisC: Int = 0,
        baselineZeroRpmStopTempC: Int = 0,
        pptActive: Bool = false,
        pptOffsetPct: Int = 0,
        pptMinPct: Int = 0,
        pptMaxPct: Int = 0,
        pptBaselinePct: Int = 0,
        s3ReapplyCount: Int = 0,
        reason: String? = nil
    ) {
        self.available = available
        self.allowed = allowed
        self.pptAllowed = pptAllowed
        self.fanCurveSupported = fanCurveSupported
        self.zeroRpmSupported = zeroRpmSupported
        self.pptSupported = pptSupported
        self.fanMode = fanMode
        self.customCurve = customCurve
        self.curvePoints = curvePoints
        self.pwmMinPct = pwmMinPct
        self.pwmMaxPct = pwmMaxPct
        self.tempMinC = tempMinC
        self.tempMaxC = tempMaxC
        self.zeroRpmEnable = zeroRpmEnable
        self.zeroRpmStopTempC = zeroRpmStopTempC
        self.zeroRpmHysteresisC = zeroRpmHysteresisC
        self.baselineZeroRpmStopTempC = baselineZeroRpmStopTempC
        self.pptActive = pptActive
        self.pptOffsetPct = pptOffsetPct
        self.pptMinPct = pptMinPct
        self.pptMaxPct = pptMaxPct
        self.pptBaselinePct = pptBaselinePct
        self.s3ReapplyCount = s3ReapplyCount
        self.reason = reason
    }
}

public struct RDNA4OdStateSnapshot: Codable, Equatable, Sendable {
    public let version: UInt32
    public let capsMask: UInt32
    public let fanMode: UInt32
    public let fanCustomCurve: Bool
    public let source: UInt32
    public let allowed: Bool
    public let overrideActive: Bool
    public let reasonCode: UInt32
    public let validationErrorCode: UInt32
    public let fanRPM: UInt32
    public let fanPWMPct: UInt32
    public let socketPowerW: UInt32
    public let boardPowerW: UInt32
    public let s3ReapplyCount: UInt32
    public let curvePoints: [GarnetFanCurvePoint]
    public let limitPwmMin: Int
    public let limitPwmMax: Int
    public let limitTempMinC: Int
    public let limitTempMaxC: Int
    public let zeroRpmEnable: Bool
    public let zeroRpmStopTempC: Int
    public let zeroRpmHysteresisC: Int
    public let baselineZeroRpmStopTempC: Int
    public let pptOffsetPct: Int
    public let pptMinPct: Int
    public let pptMaxPct: Int
    public let pptBaselinePct: Int
    public let pptActive: Bool
    public let pptAllowed: Bool
    public let smuDriverIfVersion: UInt32
    public let smuVersionId: UInt32

    public var fanCurveSupported: Bool { (capsMask & GarnetFanControl.odCapFanCurve) != 0 }
    public var zeroRpmSupported: Bool { (capsMask & GarnetFanControl.odCapZeroRpm) != 0 }
    public var pptSupported: Bool { (capsMask & GarnetFanControl.odCapPpt) != 0 }
    public var modeEnum: GarnetFanMode { GarnetFanMode(rawValue: fanMode) ?? .auto }
    public var sourceEnum: GarnetFanSource { GarnetFanSource(rawValue: source) ?? .none }
    public var reasonDescription: String { GarnetFanControl.reasonLabel(for: reasonCode) }
    public var smuVersionLabel: String {
        switch smuVersionId {
        case 1: return "SMU 14.0.2 (Navi 44)"
        case 2: return "SMU 14.0.3 (Navi 48)"
        default: return "unknown"
        }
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
    public let od: GarnetOdSnapshot?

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
        observedMaxRPM: Int? = nil,
        od: GarnetOdSnapshot? = nil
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
        self.od = od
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
    public static let ucABIVersion: UInt32 = 8
    public static let odABIVersion: UInt32 = 1
    public static let selFanGet: UInt32 = 22
    public static let selFanSet: UInt32 = 23
    public static let selOdGet: UInt32 = 24
    public static let selOdSet: UInt32 = 25
    public static let fanStateStructSize = 64
    public static let fanRequestStructSize = 16
    public static let odRequestStructSize = 48
    public static let odStateStructSize = 128
    public static let flagLease: UInt32 = 1 << 0
    public static let flagSourceApp: UInt32 = 1 << 1
    public static let odCapFanCurve: UInt32 = 1 << 0
    public static let odCapZeroRpm: UInt32 = 1 << 1
    public static let odCapPpt: UInt32 = 1 << 2
    public static let odOpResetStock: UInt32 = 0
    public static let odOpSetFanCurve: UInt32 = 1
    public static let odOpSetZeroRpm: UInt32 = 2
    public static let odOpSetPpt: UInt32 = 3
    public static let odOpSetAll: UInt32 = 4
    public static let odFlagLease: UInt32 = 1 << 0
    public static let odFlagSourceApp: UInt32 = 1 << 1
    public static let odFlagHasFanCurve: UInt32 = 1 << 2
    public static let odFlagFanAuto: UInt32 = 1 << 3
    public static let odFlagHasZeroRpm: UInt32 = 1 << 4
    public static let odFlagHasPpt: UInt32 = 1 << 5
    public static let odFlagPptResetStock: UInt32 = 1 << 6
    public static let maxZeroRpmHysteresisC = 25
    public static let safeZeroRpmStopMaxC = 85
    public static let defaultEstimatedMaxRPM = 3000

    public static func reasonLabel(for code: UInt32) -> String {
        switch code {
        case 0: return "ok"
        case 1: return "disabled-bootarg"
        case 2: return "smu-offline"
        case 3: return "unverified-if-ver"
        case 4: return "pptable-read-failed"
        case 5: return "pptable-layout-mismatch"
        case 6: return "od-unsupported"
        case 7: return "od-read-failed"
        case 8: return "pmfw-reject"
        case 9: return "suspended"
        case 10: return "hung"
        case 11: return "stale-telemetry"
        case 12: return "thermal-override"
        case 13: return "no-baseline"
        default: return "code-\(code)"
        }
    }

    public static func parseFanCurveSpec(_ raw: String) throws -> GarnetFanCurve {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else {
            throw GarnetFanControlError.invalidTarget("Fan curve cannot be empty; pass 5 comma-separated temp:pwm pairs (for example 40:25,55:35,70:55,80:75,90:100)")
        }
        let parts = trimmed.split(separator: ",", omittingEmptySubsequences: false)
        guard parts.count == GarnetFanCurve.pointCount else {
            throw GarnetFanControlError.invalidTarget("Fan curve must contain exactly \(GarnetFanCurve.pointCount) temp:pwm points (got \(parts.count))")
        }
        var points: [GarnetFanCurvePoint] = []
        points.reserveCapacity(GarnetFanCurve.pointCount)
        for (idx, part) in parts.enumerated() {
            let pair = part.trimmingCharacters(in: .whitespaces).split(separator: ":", omittingEmptySubsequences: false)
            guard pair.count == 2 else {
                throw GarnetFanControlError.invalidTarget("Invalid fan curve point #\(idx + 1) '\(part)'; expected tempC:pwmPct")
            }
            var tStr = pair[0].trimmingCharacters(in: .whitespaces)
            var pStr = pair[1].trimmingCharacters(in: .whitespaces)
            if tStr.lowercased().hasSuffix("c") { tStr = String(tStr.dropLast()).trimmingCharacters(in: .whitespaces) }
            if pStr.hasSuffix("%") { pStr = String(pStr.dropLast()).trimmingCharacters(in: .whitespaces) }
            guard let t = Int(tStr), let p = Int(pStr) else {
                throw GarnetFanControlError.invalidTarget("Non-integer values in fan curve point #\(idx + 1) '\(part)'")
            }
            points.append(GarnetFanCurvePoint(tempC: t, pwmPct: p))
        }
        return GarnetFanCurve(points: points)
    }

    public static func validateFanCurve(
        _ curve: GarnetFanCurve,
        tempMin: Int,
        tempMax: Int,
        pwmMin: Int,
        pwmMax: Int
    ) throws {
        guard curve.points.count == GarnetFanCurve.pointCount else {
            throw GarnetFanControlError.invalidTarget("Fan curve requires exactly \(GarnetFanCurve.pointCount) points")
        }
        guard tempMin < tempMax, pwmMin <= pwmMax, pwmMax <= 100 else {
            throw GarnetFanControlError.outOfRange("Hardware fan curve limits are unavailable or invalid")
        }
        for i in 0..<curve.points.count {
            let pt = curve.points[i]
            if pt.tempC < tempMin || pt.tempC > tempMax {
                throw GarnetFanControlError.outOfRange("Point #\(i + 1) temperature \(pt.tempC)C is outside live hardware bounds (\(tempMin)..\(tempMax)C)")
            }
            if pt.pwmPct < pwmMin || pt.pwmPct > pwmMax {
                throw GarnetFanControlError.outOfRange("Point #\(i + 1) PWM \(pt.pwmPct)% is outside live hardware bounds (\(pwmMin)..\(pwmMax)%)")
            }
            if i > 0 {
                let prev = curve.points[i - 1]
                if pt.tempC <= prev.tempC {
                    throw GarnetFanControlError.invalidTarget("Fan curve temperatures must be strictly increasing (point #\(i + 1) \(pt.tempC)C <= \(prev.tempC)C)")
                }
                if pt.pwmPct < prev.pwmPct {
                    throw GarnetFanControlError.invalidTarget("Fan curve PWM percentages must be monotonically non-decreasing (point #\(i + 1) \(pt.pwmPct)% < \(prev.pwmPct)%)")
                }
            }
        }
    }

    public static func validateZeroRpm(
        enable: Bool,
        stopTempC: Int?,
        hysteresisC: Int,
        tempMin: Int,
        tempMax: Int,
        curveStartTempC: Int?
    ) throws {
        guard hysteresisC >= 0 && hysteresisC <= maxZeroRpmHysteresisC else {
            throw GarnetFanControlError.outOfRange("Zero-RPM hysteresis \(hysteresisC)C must be 0..\(maxZeroRpmHysteresisC)C")
        }
        let safeMax = min(tempMax, safeZeroRpmStopMaxC)
        if let stop = stopTempC {
            guard stop >= tempMin && stop <= safeMax else {
                throw GarnetFanControlError.outOfRange("Zero-RPM stop temperature \(stop)C is outside safe hardware bounds (\(tempMin)..\(safeMax)C)")
            }
            if enable, let startT = curveStartTempC, stop + hysteresisC > startT {
                throw GarnetFanControlError.outOfRange("Zero-RPM stopTemp (\(stop)C) + hysteresis (\(hysteresisC)C) exceeds curve start temperature (\(startT)C)")
            }
        } else if enable, hysteresisC > 0, let startT = curveStartTempC {
            let derived = startT - hysteresisC
            guard derived >= tempMin && derived <= safeMax else {
                throw GarnetFanControlError.outOfRange("Derived Zero-RPM stop temperature (\(derived)C) is outside safe hardware bounds (\(tempMin)..\(safeMax)C)")
            }
        }
    }

    public static func parsePptOffsetPct(_ raw: String) throws -> Int {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else {
            throw GarnetFanControlError.invalidTarget("PPT offset cannot be empty; pass a signed percentage such as -15%, 0%, +10%, or reset")
        }
        let numStr = trimmed.hasSuffix("%")
            ? String(trimmed.dropLast()).trimmingCharacters(in: .whitespaces)
            : trimmed
        guard let pct = Int(numStr) else {
            throw GarnetFanControlError.invalidTarget("Invalid PPT offset '\(raw)'; expected a signed integer percentage such as -15% or +10%")
        }
        return pct
    }

    public static func validatePptOffsetPct(_ pct: Int, minPct: Int, maxPct: Int) throws {
        guard minPct < maxPct else {
            throw GarnetFanControlError.outOfRange("PPT power limit control is not supported by this GPU's hardware limits")
        }
        guard pct >= minPct && pct <= maxPct else {
            throw GarnetFanControlError.outOfRange("PPT offset \(pct)% is outside live hardware bounds (\(minPct)%..\(maxPct)%)")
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

    public static func encodeOdRequest(
        op: UInt32,
        flags: UInt32 = 0,
        curve: GarnetFanCurve? = nil,
        zeroRpmEnable: Bool = false,
        zeroRpmStopTempC: Int = 0,
        zeroRpmHysteresisC: Int = 0,
        pptOffsetPct: Int = 0
    ) -> [UInt8] {
        var buf = [UInt8](repeating: 0, count: odRequestStructSize)
        writeLE32(&buf, offset: 0, value: odABIVersion)
        writeLE32(&buf, offset: 4, value: op)
        writeLE32(&buf, offset: 8, value: flags)
        if let curve {
            let cnt = min(curve.points.count, GarnetFanCurve.pointCount)
            writeLE32(&buf, offset: 12, value: UInt32(curve.points.count))
            for i in 0..<cnt {
                buf[16 + i] = UInt8(max(0, min(255, curve.points[i].tempC)))
                buf[24 + i] = UInt8(max(0, min(255, curve.points[i].pwmPct)))
            }
        }
        buf[32] = zeroRpmEnable ? 1 : 0
        buf[33] = UInt8(max(0, min(255, zeroRpmStopTempC)))
        buf[34] = UInt8(max(0, min(255, zeroRpmHysteresisC)))
        buf[35] = 0
        let clampedPpt = Int16(max(Int(Int16.min), min(Int(Int16.max), pptOffsetPct)))
        writeLE16(&buf, offset: 36, value: UInt16(bitPattern: clampedPpt))
        return buf
    }

    public static func decodeOdState(_ bytes: [UInt8]) -> RDNA4OdStateSnapshot? {
        guard bytes.count >= odStateStructSize else { return nil }
        var pts: [GarnetFanCurvePoint] = []
        pts.reserveCapacity(GarnetFanCurve.pointCount)
        for i in 0..<GarnetFanCurve.pointCount {
            pts.append(GarnetFanCurvePoint(tempC: Int(bytes[56 + i]), pwmPct: Int(bytes[64 + i])))
        }
        return RDNA4OdStateSnapshot(
            version: readLE32(bytes, offset: 0),
            capsMask: readLE32(bytes, offset: 4),
            fanMode: readLE32(bytes, offset: 8),
            fanCustomCurve: readLE32(bytes, offset: 12) != 0,
            source: readLE32(bytes, offset: 16),
            allowed: readLE32(bytes, offset: 20) != 0,
            overrideActive: readLE32(bytes, offset: 24) != 0,
            reasonCode: readLE32(bytes, offset: 28),
            validationErrorCode: readLE32(bytes, offset: 32),
            fanRPM: readLE32(bytes, offset: 36),
            fanPWMPct: readLE32(bytes, offset: 40),
            socketPowerW: readLE32(bytes, offset: 44),
            boardPowerW: readLE32(bytes, offset: 48),
            s3ReapplyCount: readLE32(bytes, offset: 52),
            curvePoints: pts,
            limitPwmMin: Int(bytes[72]),
            limitPwmMax: Int(bytes[73]),
            limitTempMinC: Int(bytes[74]),
            limitTempMaxC: Int(bytes[75]),
            zeroRpmEnable: bytes[76] != 0,
            zeroRpmStopTempC: Int(bytes[77]),
            zeroRpmHysteresisC: Int(bytes[78]),
            baselineZeroRpmStopTempC: Int(bytes[79]),
            pptOffsetPct: Int(Int16(bitPattern: readLE16(bytes, offset: 80))),
            pptMinPct: Int(Int16(bitPattern: readLE16(bytes, offset: 82))),
            pptMaxPct: Int(Int16(bitPattern: readLE16(bytes, offset: 84))),
            pptBaselinePct: Int(Int16(bitPattern: readLE16(bytes, offset: 86))),
            pptActive: readLE32(bytes, offset: 88) != 0,
            pptAllowed: readLE32(bytes, offset: 92) != 0,
            smuDriverIfVersion: readLE32(bytes, offset: 96),
            smuVersionId: readLE32(bytes, offset: 100)
        )
    }

    public static func buildCLIArgsForSet(
        pct: Int,
        lease: Bool = false,
        save: Bool = false,
        gpuIndex: Int? = nil
    ) -> [String] {
        let clamped = max(0, min(100, pct))
        var args = ["fan", "set", "\(clamped)%"]
        if lease {
            args.append("--lease")
        }
        if save {
            args.append("--save")
        }
        if let gpuIndex {
            args.append(contentsOf: ["--gpu", "\(gpuIndex)"])
        }
        return args
    }

    public static func buildCLIArgsForAuto(save: Bool = false, gpuIndex: Int? = nil) -> [String] {
        var args = ["fan", "auto"]
        if save {
            args.append("--save")
        }
        if let gpuIndex {
            args.append(contentsOf: ["--gpu", "\(gpuIndex)"])
        }
        return args
    }

    public static func buildCLIArgsForCurve(
        _ curve: GarnetFanCurve,
        zeroRpm: Bool? = nil,
        stopTempC: Int? = nil,
        hysteresisC: Int? = nil,
        lease: Bool = false,
        save: Bool = false,
        gpuIndex: Int? = nil
    ) -> [String] {
        var args = ["fan", "curve", curve.formatSpec()]
        if let zeroRpm {
            args.append(contentsOf: ["--zero-rpm", zeroRpm ? "on" : "off"])
        }
        if let stopTempC {
            args.append(contentsOf: ["--stop-temp", "\(stopTempC)"])
        }
        if let hysteresisC {
            args.append(contentsOf: ["--hysteresis", "\(hysteresisC)"])
        }
        if lease {
            args.append("--lease")
        }
        if save {
            args.append("--save")
        }
        if let gpuIndex {
            args.append(contentsOf: ["--gpu", "\(gpuIndex)"])
        }
        return args
    }

    public static func buildCLIArgsForZeroRpm(
        enable: Bool,
        stopTempC: Int? = nil,
        hysteresisC: Int? = nil,
        save: Bool = false,
        gpuIndex: Int? = nil
    ) -> [String] {
        var args = ["fan", "zero-rpm", enable ? "on" : "off"]
        if let stopTempC {
            args.append(contentsOf: ["--stop-temp", "\(stopTempC)"])
        }
        if let hysteresisC {
            args.append(contentsOf: ["--hysteresis", "\(hysteresisC)"])
        }
        if save {
            args.append("--save")
        }
        if let gpuIndex {
            args.append(contentsOf: ["--gpu", "\(gpuIndex)"])
        }
        return args
    }

    public static func buildCLIArgsForPpt(
        offsetPct: Int,
        save: Bool = false,
        gpuIndex: Int? = nil
    ) -> [String] {
        let prefix = offsetPct > 0 ? "+" : ""
        var args = ["fan", "ppt", "\(prefix)\(offsetPct)%"]
        if save {
            args.append("--save")
        }
        if let gpuIndex {
            args.append(contentsOf: ["--gpu", "\(gpuIndex)"])
        }
        return args
    }

    public static func buildCLIArgsForPptReset(save: Bool = false, gpuIndex: Int? = nil) -> [String] {
        var args = ["fan", "ppt", "reset"]
        if save {
            args.append("--save")
        }
        if let gpuIndex {
            args.append(contentsOf: ["--gpu", "\(gpuIndex)"])
        }
        return args
    }

    public static func buildCLIArgsForResetStock(gpuIndex: Int? = nil) -> [String] {
        var args = ["fan", "reset"]
        if let gpuIndex {
            args.append(contentsOf: ["--gpu", "\(gpuIndex)"])
        }
        return args
    }

    public static func buildCLIArgsForApplySaved(
        gpuIndex: Int? = nil,
        waitSeconds: Int? = nil
    ) -> [String] {
        var args = ["fan", "apply-saved"]
        if let waitSeconds, waitSeconds > 0 {
            args.append(contentsOf: ["--wait-seconds", "\(waitSeconds)"])
        }
        if let gpuIndex {
            args.append(contentsOf: ["--gpu", "\(gpuIndex)"])
        }
        return args
    }

    public static func buildCLIArgsForClearSaved(gpuIndex: Int? = nil) -> [String] {
        var args = ["fan", "clear-saved"]
        if let gpuIndex {
            args.append(contentsOf: ["--gpu", "\(gpuIndex)"])
        }
        return args
    }

    public static func buildCLIArgsForSavedStatus(json: Bool = false) -> [String] {
        json ? ["fan", "saved-status", "--json"] : ["fan", "saved-status"]
    }

    /// Unprivileged status reader backed by Garnet,Fan, Garnet,OverDrive, and PerformanceStatistics in IORegistry.
    public static func readSnapshot(env: HostEnvironment) -> GarnetFanSnapshot {
        let driverIoreg = env.runner.run("/usr/sbin/ioreg", ["-rc", "GarnetDriver", "-d", "2"]).stdout
        let accelIoreg = env.runner.run("/usr/sbin/ioreg", ["-rc", "GarnetAccelerator", "-d", "2"]).stdout
        return parseIoregFanSnapshot(driverIoreg: driverIoreg, accelIoreg: accelIoreg)
    }

    public static func parseIoregOdSnapshot(driverIoreg: String) -> GarnetOdSnapshot? {
        guard let odBody = extractDictionaryBody(named: "Garnet,OverDrive", from: driverIoreg) else {
            return nil
        }
        let allowed = parseDictBool(key: "allowed", in: odBody) ?? false
        let pptAllowed = parseDictBool(key: "pptAllowed", in: odBody) ?? false
        let fanCurveSupported = parseDictBool(key: "fanCurveSupported", in: odBody) ?? false
        let zeroRpmSupported = parseDictBool(key: "zeroRpmSupported", in: odBody) ?? false
        let pptSupported = parseDictBool(key: "pptSupported", in: odBody) ?? false
        let fanMode = parseDictString(key: "fanMode", in: odBody).map { GarnetFanMode.from(name: $0).key } ?? "auto"
        let customCurve = parseDictBool(key: "customCurve", in: odBody) ?? false
        let tempList = parseCsvInts(parseDictString(key: "curveTempC", in: odBody))
        let pwmList = parseCsvInts(parseDictString(key: "curvePwmPct", in: odBody))
        var pts: [GarnetFanCurvePoint] = []
        if tempList.count == GarnetFanCurve.pointCount && pwmList.count == GarnetFanCurve.pointCount {
            for i in 0..<GarnetFanCurve.pointCount {
                pts.append(GarnetFanCurvePoint(tempC: tempList[i], pwmPct: pwmList[i]))
            }
        }
        let pwmMinPct = parseDictInt(key: "pwmMinPct", in: odBody) ?? 0
        let pwmMaxPct = parseDictInt(key: "pwmMaxPct", in: odBody) ?? 100
        let tempMinC = parseDictInt(key: "tempMinC", in: odBody) ?? 0
        let tempMaxC = parseDictInt(key: "tempMaxC", in: odBody) ?? 100
        let zeroRpmEnable = parseDictBool(key: "zeroRpmEnable", in: odBody) ?? false
        let zeroRpmStopTempC = parseDictInt(key: "zeroRpmStopTempC", in: odBody) ?? 0
        let zeroRpmHysteresisC = parseDictInt(key: "zeroRpmHysteresisC", in: odBody) ?? 0
        let baselineZeroRpmStopTempC = parseDictInt(key: "baselineZeroRpmStopTempC", in: odBody) ?? 0
        let pptActive = parseDictBool(key: "pptActive", in: odBody) ?? false
        let pptOffsetPct = parseDictSignedInt32(key: "pptOffsetPct", in: odBody) ?? 0
        let pptMinPct = parseDictSignedInt32(key: "pptMinPct", in: odBody) ?? 0
        let pptMaxPct = parseDictSignedInt32(key: "pptMaxPct", in: odBody) ?? 0
        let pptBaselinePct = parseDictSignedInt32(key: "pptBaselinePct", in: odBody) ?? 0
        let s3ReapplyCount = parseDictInt(key: "s3ReapplyCount", in: odBody) ?? 0
        let reason = parseDictString(key: "reason", in: odBody)

        return GarnetOdSnapshot(
            available: true,
            allowed: allowed,
            pptAllowed: pptAllowed,
            fanCurveSupported: fanCurveSupported,
            zeroRpmSupported: zeroRpmSupported,
            pptSupported: pptSupported,
            fanMode: fanMode,
            customCurve: customCurve,
            curvePoints: pts,
            pwmMinPct: pwmMinPct,
            pwmMaxPct: pwmMaxPct,
            tempMinC: tempMinC,
            tempMaxC: tempMaxC,
            zeroRpmEnable: zeroRpmEnable,
            zeroRpmStopTempC: zeroRpmStopTempC,
            zeroRpmHysteresisC: zeroRpmHysteresisC,
            baselineZeroRpmStopTempC: baselineZeroRpmStopTempC,
            pptActive: pptActive,
            pptOffsetPct: pptOffsetPct,
            pptMinPct: pptMinPct,
            pptMaxPct: pptMaxPct,
            pptBaselinePct: pptBaselinePct,
            s3ReapplyCount: s3ReapplyCount,
            reason: reason
        )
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

        let odSnap = parseIoregOdSnapshot(driverIoreg: driverIoreg)
        let available = foundFanDict || odSnap != nil || fanRPM != nil || fanPWMPct != nil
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
            observedMaxRPM: observedMaxRPM,
            od: odSnap
        )
    }

    private static func writeLE16(_ buf: inout [UInt8], offset: Int, value: UInt16) {
        buf[offset] = UInt8(value & 0xFF)
        buf[offset + 1] = UInt8((value >> 8) & 0xFF)
    }

    private static func readLE16(_ buf: [UInt8], offset: Int) -> UInt16 {
        UInt16(buf[offset]) | (UInt16(buf[offset + 1]) << 8)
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

    private static func parseCsvInts(_ raw: String?) -> [Int] {
        guard let raw, !raw.isEmpty else { return [] }
        return raw.split(separator: ",").compactMap { Int($0.trimmingCharacters(in: .whitespaces)) }
    }

    private static func parseDictSignedInt32(key: String, in body: String) -> Int? {
        let escaped = NSRegularExpression.escapedPattern(for: key)
        let pattern = "\"\(escaped)\"\\s*=\\s*(-?[0-9]+)"
        guard let re = try? NSRegularExpression(pattern: pattern),
              let m = re.firstMatch(in: body, range: NSRange(body.startIndex..., in: body)),
              let r = Range(m.range(at: 1), in: body) else {
            return nil
        }
        let s = String(body[r])
        if let signed = Int64(s) {
            if signed > Int64(Int32.max) && signed <= Int64(UInt32.max) {
                return Int(Int32(bitPattern: UInt32(truncatingIfNeeded: signed)))
            }
            return Int(signed)
        }
        // macOS ioreg formats 32-bit OSNumber values with bit 31 set as sign-extended unsigned 64-bit
        // (e.g. -30 -> 18446744073709551586), which overflows Int64(s).
        if let unsigned64 = UInt64(s) {
            return Int(Int32(bitPattern: UInt32(truncatingIfNeeded: unsigned64)))
        }
        return nil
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
