import Foundation

public enum DisplayRotationAngle: Int, Codable, CaseIterable, Sendable {
    case deg0 = 0
    case deg90 = 90
    case deg180 = 180
    case deg270 = 270

    /// IOGraphics kIOFBSetTransform probe option bit (bit 10).
    public static let kIOFBSetTransformProbeOption: UInt32 = 0x00000400

    public static func parse(_ raw: String) -> DisplayRotationAngle? {
        var s = raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if s == "standard" || s == "normal" {
            return .deg0
        }
        if s.hasSuffix("deg") {
            s = String(s.dropLast(3)).trimmingCharacters(in: .whitespacesAndNewlines)
        } else if s.hasSuffix("°") {
            s = String(s.dropLast(1)).trimmingCharacters(in: .whitespacesAndNewlines)
        }
        switch s {
        case "0": return .deg0
        case "90": return .deg90
        case "180": return .deg180
        case "270": return .deg270
        default: return nil
        }
    }

    public static func normalizeDegrees(_ degrees: Double) -> Int {
        guard degrees.isFinite else { return 0 }
        let rem = degrees.truncatingRemainder(dividingBy: 360.0)
        let rounded = Int(rem.rounded())
        return ((rounded % 360) + 360) % 360
    }

    /// Low-byte kIOFBRotateFlags transform bits (0x00, 0x30, 0x60, 0x50).
    public var iofbTransformFlags: UInt32 {
        switch self {
        case .deg0: return 0x00
        case .deg90: return 0x30
        case .deg180: return 0x60
        case .deg270: return 0x50
        }
    }

    /// Full IOServiceRequestProbe options mask: kIOFBSetTransform | (flags << 16).
    public var iofbProbeOptions: UInt32 {
        Self.kIOFBSetTransformProbeOption | (iofbTransformFlags << 16)
    }

    public static func probeOptionsSupportRotation(_ value: UInt32?) -> Bool {
        ((value ?? 0) & kIOFBSetTransformProbeOption) != 0
    }
}

public struct OnlineDisplaySnapshot: Codable, Equatable, Sendable {
    public let index: Int
    public let displayID: UInt32
    public let displayIDHex: String
    public let isMain: Bool
    public let width: Int
    public let height: Int
    public let rotationDegrees: Int
    public let canRotate: Bool
    public let framebufferClass: String?

    public static func formatDisplayIDHex(_ displayID: UInt32) -> String {
        let hex = String(displayID, radix: 16, uppercase: false)
        let padded = hex.count < 8 ? String(repeating: "0", count: 8 - hex.count) + hex : hex
        return "0x" + padded
    }

    public init(
        index: Int,
        displayID: UInt32,
        displayIDHex: String? = nil,
        isMain: Bool,
        width: Int,
        height: Int,
        rotationDegrees: Int,
        canRotate: Bool,
        framebufferClass: String? = nil
    ) {
        self.index = index
        self.displayID = displayID
        self.displayIDHex = displayIDHex ?? Self.formatDisplayIDHex(displayID)
        self.isMain = isMain
        self.width = width
        self.height = height
        self.rotationDegrees = rotationDegrees
        self.canRotate = canRotate
        self.framebufferClass = framebufferClass
    }
}

public enum DisplayTargetError: Error, LocalizedError, Equatable, Sendable {
    case noOnlineDisplays
    case invalidSelector(String)
    case displayNotFound(String)

    public var errorDescription: String? {
        switch self {
        case .noOnlineDisplays:
            return "No online displays found"
        case .invalidSelector(let raw):
            return "Invalid display selector '\(raw)' (expected main, primary, display index, or hex/decimal display ID)"
        case .displayNotFound(let raw):
            return "No online display matched '\(raw)'"
        }
    }
}

public enum DisplayTargetSelector: Equatable, Sendable {
    case main
    case hexDisplayID(UInt32)
    case indexOrDecimalDisplayID(UInt64)

    public static func parse(_ selector: String?) throws -> DisplayTargetSelector {
        guard let selector else { return .main }
        let raw = selector.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !raw.isEmpty else {
            throw DisplayTargetError.invalidSelector(selector)
        }
        let lower = raw.lowercased()
        if lower == "main" || lower == "primary" {
            return .main
        }
        if lower.hasPrefix("0x") {
            let hexBody = String(lower.dropFirst(2))
            guard !hexBody.isEmpty,
                  hexBody.allSatisfy({ $0.isASCII && $0.isHexDigit }),
                  let id = UInt32(hexBody, radix: 16) else {
                throw DisplayTargetError.invalidSelector(raw)
            }
            return .hexDisplayID(id)
        }
        if raw.allSatisfy({ $0.isASCII && $0.isNumber }), let value = UInt64(raw) {
            return .indexOrDecimalDisplayID(value)
        }
        throw DisplayTargetError.invalidSelector(raw)
    }

    public static func resolveTarget(_ selector: String?, in displays: [OnlineDisplaySnapshot]) throws -> OnlineDisplaySnapshot {
        let parsed = try parse(selector)
        guard !displays.isEmpty else {
            throw DisplayTargetError.noOnlineDisplays
        }
        switch parsed {
        case .main:
            return displays.first(where: { $0.isMain }) ?? displays[0]
        case .hexDisplayID(let id):
            if let match = displays.first(where: { $0.displayID == id }) {
                return match
            }
            throw DisplayTargetError.displayNotFound(selector ?? OnlineDisplaySnapshot.formatDisplayIDHex(id))
        case .indexOrDecimalDisplayID(let value):
            if value < UInt64(displays.count) {
                let idx = Int(value)
                if let match = displays.first(where: { $0.index == idx }) {
                    return match
                }
                return displays[idx]
            }
            if value <= UInt64(UInt32.max) {
                let id = UInt32(value)
                if let match = displays.first(where: { $0.displayID == id }) {
                    return match
                }
            }
            throw DisplayTargetError.displayNotFound(selector ?? String(value))
        }
    }
}
