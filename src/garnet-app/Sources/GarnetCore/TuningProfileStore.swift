import Foundation
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif

public enum GarnetTuningProfileError: Error, CustomStringConvertible, Equatable, Sendable {
    case invalidProfile(String)
    case invalidArguments(String)
    case symlinkRefused(String)
    case permissionDenied(String)
    case ioFailed(String)

    public var description: String {
        switch self {
        case .invalidProfile(let msg): return "Invalid tuning profile: \(msg)"
        case .invalidArguments(let msg): return msg
        case .symlinkRefused(let path): return "Refusing symbolic-link path: \(path)"
        case .permissionDenied(let msg): return "Permission denied: \(msg)"
        case .ioFailed(let msg): return "Tuning profile I/O error: \(msg)"
        }
    }
}

public struct GarnetGpuIdentity: Codable, Equatable, Sendable {
    public let gpuIndex: Int
    public let pciVendorID: UInt32?
    public let pciDeviceID: UInt32?
    public let pciRevisionID: UInt32?
    public let pciLocation: String?
    public let boardModel: String?

    public init(
        gpuIndex: Int,
        pciVendorID: UInt32? = nil,
        pciDeviceID: UInt32? = nil,
        pciRevisionID: UInt32? = nil,
        pciLocation: String? = nil,
        boardModel: String? = nil
    ) {
        self.gpuIndex = gpuIndex
        self.pciVendorID = pciVendorID
        self.pciDeviceID = pciDeviceID
        self.pciRevisionID = pciRevisionID
        self.pciLocation = pciLocation?.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty == false
            ? pciLocation?.trimmingCharacters(in: .whitespacesAndNewlines)
            : nil
        self.boardModel = boardModel?.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty == false
            ? boardModel?.trimmingCharacters(in: .whitespacesAndNewlines)
            : nil
    }

    public var normalizedPciLocation: String? {
        pciLocation?.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
    }

    public var pciIDString: String? {
        guard let v = pciVendorID, let d = pciDeviceID else { return nil }
        if let r = pciRevisionID {
            return String(format: "%04x:%04x (rev 0x%02x)", v, d, r)
        }
        return String(format: "%04x:%04x", v, d)
    }

    public var displayLabel: String {
        var parts: [String] = ["GPU \(gpuIndex)"]
        if let model = boardModel, !model.isEmpty {
            parts.append(model)
        }
        if let pci = pciIDString {
            parts.append("[\(pci)]")
        }
        if let loc = pciLocation, !loc.isEmpty {
            parts.append("@ \(loc)")
        }
        return parts.joined(separator: " ")
    }
}

public struct GarnetZeroRpmSettings: Codable, Equatable, Sendable {
    public let enable: Bool
    public let stopTempC: Int?
    public let hysteresisC: Int

    public init(enable: Bool, stopTempC: Int? = nil, hysteresisC: Int = 0) {
        self.enable = enable
        self.stopTempC = stopTempC
        self.hysteresisC = hysteresisC
    }
}

public struct GarnetGpuTuningProfile: Codable, Equatable, Sendable {
    public let gpu: GarnetGpuIdentity
    public let fanCurve: GarnetFanCurve?
    public let fanFloorPct: Int?
    public let zeroRpm: GarnetZeroRpmSettings?
    public let pptOffsetPct: Int?

    public init(
        gpu: GarnetGpuIdentity,
        fanCurve: GarnetFanCurve? = nil,
        fanFloorPct: Int? = nil,
        zeroRpm: GarnetZeroRpmSettings? = nil,
        pptOffsetPct: Int? = nil
    ) {
        self.gpu = gpu
        self.fanCurve = fanCurve
        self.fanFloorPct = fanFloorPct
        self.zeroRpm = zeroRpm
        self.pptOffsetPct = pptOffsetPct
    }

    public var isEmpty: Bool {
        fanCurve == nil && fanFloorPct == nil && zeroRpm == nil && pptOffsetPct == nil
    }
}

public struct GarnetTuningProfileFile: Codable, Equatable, Sendable {
    public static let currentSchemaVersion = 1

    public let schemaVersion: Int
    public let updatedISO8601: String
    public let profiles: [GarnetGpuTuningProfile]

    public init(
        schemaVersion: Int = GarnetTuningProfileFile.currentSchemaVersion,
        updatedISO8601: String = "",
        profiles: [GarnetGpuTuningProfile]
    ) {
        self.schemaVersion = schemaVersion
        self.updatedISO8601 = updatedISO8601
        self.profiles = profiles
    }
}

public struct GarnetTuningProfilePatch: Equatable, Sendable {
    public enum FieldChange<T: Equatable & Sendable>: Equatable, Sendable {
        case unchanged
        case set(T)
        case clear
    }

    public var fanCurve: FieldChange<GarnetFanCurve>
    public var fanFloorPct: FieldChange<Int>
    public var zeroRpm: FieldChange<GarnetZeroRpmSettings>
    public var pptOffsetPct: FieldChange<Int>

    public init(
        fanCurve: FieldChange<GarnetFanCurve> = .unchanged,
        fanFloorPct: FieldChange<Int> = .unchanged,
        zeroRpm: FieldChange<GarnetZeroRpmSettings> = .unchanged,
        pptOffsetPct: FieldChange<Int> = .unchanged
    ) {
        self.fanCurve = fanCurve
        self.fanFloorPct = fanFloorPct
        self.zeroRpm = zeroRpm
        self.pptOffsetPct = pptOffsetPct
    }
}

public struct GarnetFanDaemonStatus: Codable, Equatable, Sendable {
    public let label: String
    public let plistPath: String
    public let installed: Bool
    public let loaded: Bool
    public let isSymlink: Bool
    public let runAtLoad: Bool?
    public let programArguments: [String]

    public init(
        label: String,
        plistPath: String,
        installed: Bool,
        loaded: Bool,
        isSymlink: Bool,
        runAtLoad: Bool?,
        programArguments: [String]
    ) {
        self.label = label
        self.plistPath = plistPath
        self.installed = installed
        self.loaded = loaded
        self.isSymlink = isSymlink
        self.runAtLoad = runAtLoad
        self.programArguments = programArguments
    }
}

public struct GarnetTuningSavedStatus: Codable, Equatable, Sendable {
    public let profilePath: String
    public let profileExists: Bool
    public let profileLoadError: String?
    public let profileFile: GarnetTuningProfileFile?
    public let daemon: GarnetFanDaemonStatus

    public init(
        profilePath: String,
        profileExists: Bool,
        profileLoadError: String?,
        profileFile: GarnetTuningProfileFile?,
        daemon: GarnetFanDaemonStatus
    ) {
        self.profilePath = profilePath
        self.profileExists = profileExists
        self.profileLoadError = profileLoadError
        self.profileFile = profileFile
        self.daemon = daemon
    }
}

public enum FanCLIAction: Equatable, Sendable {
    case help
    case status(gpuIndex: Int?, json: Bool)
    case set(targetRaw: String, lease: Bool, save: Bool, gpuIndex: Int?, profilePath: String?)
    case curve(
        curveRaw: String,
        zeroRpm: Bool?,
        stopTempC: Int?,
        hysteresisC: Int?,
        lease: Bool,
        save: Bool,
        gpuIndex: Int?,
        profilePath: String?
    )
    case zeroRpm(
        enable: Bool,
        stopTempC: Int?,
        hysteresisC: Int?,
        save: Bool,
        gpuIndex: Int?,
        profilePath: String?
    )
    case ppt(valueRaw: String, save: Bool, gpuIndex: Int?, profilePath: String?)
    case auto(save: Bool, gpuIndex: Int?, profilePath: String?)
    case reset(gpuIndex: Int?, profilePath: String?)
    case savedStatus(profilePath: String?, json: Bool)
    case applySaved(gpuIndex: Int?, waitSeconds: Int, dryRun: Bool, profilePath: String?)
    case clearSaved(gpuIndex: Int?, profilePath: String?, json: Bool)
}

public enum FanCLIArgs {
    public static func parse(_ args: [String]) throws -> FanCLIAction {
        guard let sub = args.first else {
            throw GarnetTuningProfileError.invalidArguments(
                "fan requires a subcommand: status, set, curve, zero-rpm, ppt, auto, reset, saved-status, apply-saved, or clear-saved"
            )
        }
        if sub == "-h" || sub == "--help" || sub == "help" {
            return .help
        }
        let rest = Array(args.dropFirst())
        switch sub {
        case "status":
            var gpuIndex: Int?
            var json = false
            var i = 0
            while i < rest.count {
                let a = rest[i]
                if a == "-h" || a == "--help" { return .help }
                else if a == "--json" { json = true; i += 1 }
                else if a == "--gpu" {
                    gpuIndex = try parseGpuFlag(rest, index: i, cmd: "fan status"); i += 2
                } else {
                    throw GarnetTuningProfileError.invalidArguments("garnetctl fan status: unknown argument '\(a)'")
                }
            }
            return .status(gpuIndex: gpuIndex, json: json)

        case "set":
            var targetRaw: String?
            var lease = false
            var save = false
            var gpuIndex: Int?
            var profilePath: String?
            var i = 0
            while i < rest.count {
                let a = rest[i]
                if a == "-h" || a == "--help" { return .help }
                else if a == "--lease" { lease = true; i += 1 }
                else if a == "--save" { save = true; i += 1 }
                else if a == "--gpu" {
                    gpuIndex = try parseGpuFlag(rest, index: i, cmd: "fan set"); i += 2
                } else if a == "--profile-path" {
                    profilePath = try parseValueFlag(rest, index: i, flag: "--profile-path", cmd: "fan set"); i += 2
                } else if a.hasPrefix("--") {
                    throw GarnetTuningProfileError.invalidArguments("garnetctl fan set: unknown flag '\(a)'")
                } else if targetRaw == nil {
                    targetRaw = a; i += 1
                } else {
                    throw GarnetTuningProfileError.invalidArguments("garnetctl fan set: unexpected argument '\(a)'")
                }
            }
            guard let raw = targetRaw else {
                throw GarnetTuningProfileError.invalidArguments("garnetctl fan set: missing target percentage (for example: garnetctl fan set 50%)")
            }
            if lease && save {
                throw GarnetTuningProfileError.invalidArguments("garnetctl fan set: --lease and --save cannot be combined")
            }
            return .set(targetRaw: raw, lease: lease, save: save, gpuIndex: gpuIndex, profilePath: profilePath)

        case "curve":
            var curveRaw: String?
            var zeroRpmOpt: Bool?
            var stopTempOpt: Int?
            var hystOpt: Int?
            var lease = false
            var save = false
            var gpuIndex: Int?
            var profilePath: String?
            var i = 0
            while i < rest.count {
                let a = rest[i]
                if a == "-h" || a == "--help" { return .help }
                else if a == "--lease" { lease = true; i += 1 }
                else if a == "--save" { save = true; i += 1 }
                else if a == "--gpu" {
                    gpuIndex = try parseGpuFlag(rest, index: i, cmd: "fan curve"); i += 2
                } else if a == "--profile-path" {
                    profilePath = try parseValueFlag(rest, index: i, flag: "--profile-path", cmd: "fan curve"); i += 2
                } else if a == "--zero-rpm" {
                    let val = try parseValueFlag(rest, index: i, flag: "--zero-rpm", cmd: "fan curve")
                    switch val.lowercased() {
                    case "on", "1", "true": zeroRpmOpt = true
                    case "off", "0", "false": zeroRpmOpt = false
                    default:
                        throw GarnetTuningProfileError.invalidArguments("garnetctl fan curve: --zero-rpm must be on or off")
                    }
                    i += 2
                } else if a == "--stop-temp" {
                    let val = try parseValueFlag(rest, index: i, flag: "--stop-temp", cmd: "fan curve")
                    guard let v = Int(val) else {
                        throw GarnetTuningProfileError.invalidArguments("garnetctl fan curve: --stop-temp requires an integer temperature in C")
                    }
                    stopTempOpt = v; i += 2
                } else if a == "--hysteresis" {
                    let val = try parseValueFlag(rest, index: i, flag: "--hysteresis", cmd: "fan curve")
                    guard let v = Int(val) else {
                        throw GarnetTuningProfileError.invalidArguments("garnetctl fan curve: --hysteresis requires an integer value in C")
                    }
                    hystOpt = v; i += 2
                } else if a.hasPrefix("--") {
                    throw GarnetTuningProfileError.invalidArguments("garnetctl fan curve: unknown flag '\(a)'")
                } else if curveRaw == nil {
                    curveRaw = a; i += 1
                } else {
                    throw GarnetTuningProfileError.invalidArguments("garnetctl fan curve: unexpected argument '\(a)'")
                }
            }
            guard let raw = curveRaw else {
                throw GarnetTuningProfileError.invalidArguments("garnetctl fan curve: missing 5-point curve spec (for example: 40:25,55:35,70:55,80:75,90:100)")
            }
            if lease && save {
                throw GarnetTuningProfileError.invalidArguments("garnetctl fan curve: --lease and --save cannot be combined")
            }
            return .curve(
                curveRaw: raw,
                zeroRpm: zeroRpmOpt,
                stopTempC: stopTempOpt,
                hysteresisC: hystOpt,
                lease: lease,
                save: save,
                gpuIndex: gpuIndex,
                profilePath: profilePath
            )

        case "zero-rpm":
            var enableOpt: Bool?
            var stopTempOpt: Int?
            var hystOpt: Int?
            var save = false
            var gpuIndex: Int?
            var profilePath: String?
            var i = 0
            while i < rest.count {
                let a = rest[i]
                if a == "-h" || a == "--help" { return .help }
                else if a == "--save" { save = true; i += 1 }
                else if a == "--gpu" {
                    gpuIndex = try parseGpuFlag(rest, index: i, cmd: "fan zero-rpm"); i += 2
                } else if a == "--profile-path" {
                    profilePath = try parseValueFlag(rest, index: i, flag: "--profile-path", cmd: "fan zero-rpm"); i += 2
                } else if a == "--stop-temp" {
                    let val = try parseValueFlag(rest, index: i, flag: "--stop-temp", cmd: "fan zero-rpm")
                    guard let v = Int(val) else {
                        throw GarnetTuningProfileError.invalidArguments("garnetctl fan zero-rpm: --stop-temp requires an integer temperature in C")
                    }
                    stopTempOpt = v; i += 2
                } else if a == "--hysteresis" {
                    let val = try parseValueFlag(rest, index: i, flag: "--hysteresis", cmd: "fan zero-rpm")
                    guard let v = Int(val) else {
                        throw GarnetTuningProfileError.invalidArguments("garnetctl fan zero-rpm: --hysteresis requires an integer value in C")
                    }
                    hystOpt = v; i += 2
                } else if a.hasPrefix("--") {
                    throw GarnetTuningProfileError.invalidArguments("garnetctl fan zero-rpm: unknown flag '\(a)'")
                } else if enableOpt == nil {
                    switch a.lowercased() {
                    case "on", "1", "true": enableOpt = true
                    case "off", "0", "false": enableOpt = false
                    default:
                        throw GarnetTuningProfileError.invalidArguments("garnetctl fan zero-rpm: expected on or off (got '\(a)')")
                    }
                    i += 1
                } else {
                    throw GarnetTuningProfileError.invalidArguments("garnetctl fan zero-rpm: unexpected argument '\(a)'")
                }
            }
            guard let enable = enableOpt else {
                throw GarnetTuningProfileError.invalidArguments("garnetctl fan zero-rpm: missing mode (expected on or off)")
            }
            return .zeroRpm(
                enable: enable,
                stopTempC: stopTempOpt,
                hysteresisC: hystOpt,
                save: save,
                gpuIndex: gpuIndex,
                profilePath: profilePath
            )

        case "ppt":
            return try parsePptArgs(rest)

        case "auto":
            var save = false
            var gpuIndex: Int?
            var profilePath: String?
            var i = 0
            while i < rest.count {
                let a = rest[i]
                if a == "-h" || a == "--help" { return .help }
                else if a == "--save" { save = true; i += 1 }
                else if a == "--gpu" {
                    gpuIndex = try parseGpuFlag(rest, index: i, cmd: "fan auto"); i += 2
                } else if a == "--profile-path" {
                    profilePath = try parseValueFlag(rest, index: i, flag: "--profile-path", cmd: "fan auto"); i += 2
                } else {
                    throw GarnetTuningProfileError.invalidArguments("garnetctl fan auto: unknown argument '\(a)'")
                }
            }
            return .auto(save: save, gpuIndex: gpuIndex, profilePath: profilePath)

        case "reset":
            var gpuIndex: Int?
            var profilePath: String?
            var i = 0
            while i < rest.count {
                let a = rest[i]
                if a == "-h" || a == "--help" { return .help }
                else if a == "--gpu" {
                    gpuIndex = try parseGpuFlag(rest, index: i, cmd: "fan reset"); i += 2
                } else if a == "--profile-path" {
                    profilePath = try parseValueFlag(rest, index: i, flag: "--profile-path", cmd: "fan reset"); i += 2
                } else {
                    throw GarnetTuningProfileError.invalidArguments("garnetctl fan reset: unknown argument '\(a)'")
                }
            }
            return .reset(gpuIndex: gpuIndex, profilePath: profilePath)

        case "saved-status":
            var profilePath: String?
            var json = false
            var i = 0
            while i < rest.count {
                let a = rest[i]
                if a == "-h" || a == "--help" { return .help }
                else if a == "--json" { json = true; i += 1 }
                else if a == "--profile-path" {
                    profilePath = try parseValueFlag(rest, index: i, flag: "--profile-path", cmd: "fan saved-status"); i += 2
                } else {
                    throw GarnetTuningProfileError.invalidArguments("garnetctl fan saved-status: unknown argument '\(a)'")
                }
            }
            return .savedStatus(profilePath: profilePath, json: json)

        case "apply-saved":
            var gpuIndex: Int?
            var waitSeconds = 0
            var dryRun = false
            var profilePath: String?
            var i = 0
            while i < rest.count {
                let a = rest[i]
                if a == "-h" || a == "--help" { return .help }
                else if a == "--dry-run" { dryRun = true; i += 1 }
                else if a == "--gpu" {
                    gpuIndex = try parseGpuFlag(rest, index: i, cmd: "fan apply-saved"); i += 2
                } else if a == "--wait-seconds" {
                    let val = try parseValueFlag(rest, index: i, flag: "--wait-seconds", cmd: "fan apply-saved")
                    guard let secs = Int(val), (0...120).contains(secs) else {
                        throw GarnetTuningProfileError.invalidArguments("garnetctl fan apply-saved: --wait-seconds must be an integer 0..120")
                    }
                    waitSeconds = secs; i += 2
                } else if a == "--profile-path" {
                    profilePath = try parseValueFlag(rest, index: i, flag: "--profile-path", cmd: "fan apply-saved"); i += 2
                } else {
                    throw GarnetTuningProfileError.invalidArguments("garnetctl fan apply-saved: unknown argument '\(a)'")
                }
            }
            return .applySaved(gpuIndex: gpuIndex, waitSeconds: waitSeconds, dryRun: dryRun, profilePath: profilePath)

        case "clear-saved":
            var gpuIndex: Int?
            var profilePath: String?
            var json = false
            var i = 0
            while i < rest.count {
                let a = rest[i]
                if a == "-h" || a == "--help" { return .help }
                else if a == "--json" { json = true; i += 1 }
                else if a == "--gpu" {
                    gpuIndex = try parseGpuFlag(rest, index: i, cmd: "fan clear-saved"); i += 2
                } else if a == "--profile-path" {
                    profilePath = try parseValueFlag(rest, index: i, flag: "--profile-path", cmd: "fan clear-saved"); i += 2
                } else {
                    throw GarnetTuningProfileError.invalidArguments("garnetctl fan clear-saved: unknown argument '\(a)'")
                }
            }
            return .clearSaved(gpuIndex: gpuIndex, profilePath: profilePath, json: json)

        default:
            throw GarnetTuningProfileError.invalidArguments("garnetctl fan: unknown subcommand '\(sub)'")
        }
    }

    public static func parsePptArgs(_ args: [String]) throws -> FanCLIAction {
        var valueRaw: String?
        var save = false
        var gpuIndex: Int?
        var profilePath: String?
        var i = 0
        while i < args.count {
            let a = args[i]
            if a == "-h" || a == "--help" { return .help }
            else if a == "--save" { save = true; i += 1 }
            else if a == "--gpu" {
                gpuIndex = try parseGpuFlag(args, index: i, cmd: "fan ppt"); i += 2
            } else if a == "--profile-path" {
                profilePath = try parseValueFlag(args, index: i, flag: "--profile-path", cmd: "fan ppt"); i += 2
            } else if a.hasPrefix("--") {
                throw GarnetTuningProfileError.invalidArguments("garnetctl fan ppt: unknown flag '\(a)'")
            } else if valueRaw == nil {
                valueRaw = a; i += 1
            } else {
                throw GarnetTuningProfileError.invalidArguments("garnetctl fan ppt: unexpected argument '\(a)'")
            }
        }
        guard let raw = valueRaw else {
            throw GarnetTuningProfileError.invalidArguments("garnetctl fan ppt: missing offset percentage or reset (for example: garnetctl fan ppt -10%)")
        }
        return .ppt(valueRaw: raw, save: save, gpuIndex: gpuIndex, profilePath: profilePath)
    }

    private static func parseValueFlag(_ args: [String], index: Int, flag: String, cmd: String) throws -> String {
        guard index + 1 < args.count else {
            throw GarnetTuningProfileError.invalidArguments("garnetctl \(cmd): missing value for \(flag)")
        }
        return args[index + 1]
    }

    private static func parseGpuFlag(_ args: [String], index: Int, cmd: String) throws -> Int {
        let raw = try parseValueFlag(args, index: index, flag: "--gpu", cmd: cmd)
        guard let idx = Int(raw), (0...GarnetTuningProfileStore.maxGpuIndex).contains(idx) else {
            throw GarnetTuningProfileError.invalidArguments("garnetctl \(cmd): --gpu must be an integer 0..\(GarnetTuningProfileStore.maxGpuIndex)")
        }
        return idx
    }
}

public enum GarnetTuningProfileStore {
    public static let maxProfileBytes = 65536
    public static let maxGpuIndex = 15
    public static let staticTempMinC = 0
    public static let staticTempMaxC = 115
    public static let staticPwmMinPct = 0
    public static let staticPwmMaxPct = 100
    public static let staticPptMinPct = -50
    public static let staticPptMaxPct = 50
    public static let defaultBootWaitSeconds = 30

    public static func resolvedProfilePath(
        env: HostEnvironment = HostEnvironment(),
        explicitPath: String? = nil
    ) -> String {
        if let explicitPath, !explicitPath.isEmpty {
            return explicitPath
        }
        return env.url(forSystemPath: GarnetPaths.tuningProfilePath).path
    }

    public static func resolvedDaemonPlistPath(env: HostEnvironment = HostEnvironment()) -> String {
        env.url(forSystemPath: GarnetPaths.fanProfileDaemonPath).path
    }

    public static func defaultCLIPath(env: HostEnvironment = HostEnvironment()) -> String {
        let fm = FileManager.default
        let selfContained = env.url(forSystemPath: GarnetPaths.selfContainedCLIPath).path
        if fm.isExecutableFile(atPath: selfContained) {
            return GarnetPaths.selfContainedCLIPath
        }
        let usrLocal = env.url(forSystemPath: GarnetPaths.usrLocalCLIPath).path
        if fm.isExecutableFile(atPath: usrLocal) {
            return GarnetPaths.usrLocalCLIPath
        }
        return GarnetPaths.selfContainedCLIPath
    }

    public static func validateGpuProfile(_ profile: GarnetGpuTuningProfile) throws {
        guard (0...maxGpuIndex).contains(profile.gpu.gpuIndex) else {
            throw GarnetTuningProfileError.invalidProfile(
                "GPU index \(profile.gpu.gpuIndex) is out of bounds (expected 0..\(maxGpuIndex))"
            )
        }
        if let loc = profile.gpu.pciLocation, (loc.contains("\0") || loc.count > 64) {
            throw GarnetTuningProfileError.invalidProfile("Invalid PCI location string for GPU \(profile.gpu.gpuIndex)")
        }
        guard !profile.isEmpty else {
            throw GarnetTuningProfileError.invalidProfile("GPU \(profile.gpu.gpuIndex) tuning profile contains no settings")
        }
        if profile.fanCurve != nil && profile.fanFloorPct != nil {
            throw GarnetTuningProfileError.invalidProfile(
                "GPU \(profile.gpu.gpuIndex) profile cannot set both fanCurve and fanFloorPct"
            )
        }
        if let curve = profile.fanCurve {
            do {
                try GarnetFanControl.validateFanCurve(
                    curve,
                    tempMin: staticTempMinC,
                    tempMax: staticTempMaxC,
                    pwmMin: staticPwmMinPct,
                    pwmMax: staticPwmMaxPct
                )
            } catch {
                throw GarnetTuningProfileError.invalidProfile("GPU \(profile.gpu.gpuIndex) fan curve invalid: \(error.localizedDescription)")
            }
        }
        if let floorPct = profile.fanFloorPct {
            guard (1...100).contains(floorPct) else {
                throw GarnetTuningProfileError.invalidProfile(
                    "GPU \(profile.gpu.gpuIndex) fanFloorPct \(floorPct)% is outside 1..100%"
                )
            }
        }
        if let zr = profile.zeroRpm {
            do {
                try GarnetFanControl.validateZeroRpm(
                    enable: zr.enable,
                    stopTempC: zr.stopTempC,
                    hysteresisC: zr.hysteresisC,
                    tempMin: staticTempMinC,
                    tempMax: staticTempMaxC,
                    curveStartTempC: profile.fanCurve?.points.first?.tempC
                )
            } catch {
                throw GarnetTuningProfileError.invalidProfile("GPU \(profile.gpu.gpuIndex) Zero-RPM invalid: \(error.localizedDescription)")
            }
        }
        if let ppt = profile.pptOffsetPct {
            do {
                try GarnetFanControl.validatePptOffsetPct(ppt, minPct: staticPptMinPct, maxPct: staticPptMaxPct)
            } catch {
                throw GarnetTuningProfileError.invalidProfile("GPU \(profile.gpu.gpuIndex) PPT offset invalid: \(error.localizedDescription)")
            }
        }
    }

    public static func validateProfileFile(_ file: GarnetTuningProfileFile) throws {
        guard file.schemaVersion == GarnetTuningProfileFile.currentSchemaVersion else {
            throw GarnetTuningProfileError.invalidProfile(
                "Unsupported tuning profile schemaVersion \(file.schemaVersion) (expected \(GarnetTuningProfileFile.currentSchemaVersion))"
            )
        }
        guard !file.profiles.isEmpty else {
            throw GarnetTuningProfileError.invalidProfile("Tuning profile file contains zero GPU entries")
        }
        var seenIndices: Set<Int> = []
        var seenLocations: Set<String> = []
        for entry in file.profiles {
            try validateGpuProfile(entry)
            guard seenIndices.insert(entry.gpu.gpuIndex).inserted else {
                throw GarnetTuningProfileError.invalidProfile("Duplicate tuning profile for GPU index \(entry.gpu.gpuIndex)")
            }
            if let loc = entry.gpu.normalizedPciLocation, !loc.isEmpty {
                guard seenLocations.insert(loc).inserted else {
                    throw GarnetTuningProfileError.invalidProfile("Duplicate tuning profile for PCI location \(loc)")
                }
            }
        }
    }

    public static func matchProfile(
        for liveGpu: GarnetGpuIdentity,
        in file: GarnetTuningProfileFile
    ) -> GarnetGpuTuningProfile? {
        func pciIDsCompatible(saved: GarnetGpuIdentity, live: GarnetGpuIdentity) -> Bool {
            if let sv = saved.pciVendorID, let lv = live.pciVendorID, sv != lv {
                return false
            }
            if let sd = saved.pciDeviceID, let ld = live.pciDeviceID, sd != ld {
                return false
            }
            return true
        }

        // 1. Exact PCI location match (resilient to multi-GPU index renumbering).
        if let liveLoc = liveGpu.normalizedPciLocation, !liveLoc.isEmpty {
            if let locMatch = file.profiles.first(where: { $0.gpu.normalizedPciLocation == liveLoc }) {
                return pciIDsCompatible(saved: locMatch.gpu, live: liveGpu) ? locMatch : nil
            }
        }

        // 2. Fallback to GPU index match only when PCI location and PCI IDs do not conflict.
        if let idxMatch = file.profiles.first(where: { $0.gpu.gpuIndex == liveGpu.gpuIndex }) {
            if let savedLoc = idxMatch.gpu.normalizedPciLocation,
               let liveLoc = liveGpu.normalizedPciLocation,
               !savedLoc.isEmpty && !liveLoc.isEmpty && savedLoc != liveLoc {
                return nil
            }
            return pciIDsCompatible(saved: idxMatch.gpu, live: liveGpu) ? idxMatch : nil
        }

        return nil
    }

    public static func load(
        from path: String? = nil,
        env: HostEnvironment = HostEnvironment(),
        requireRootOwnership: Bool? = nil
    ) throws -> GarnetTuningProfileFile? {
        let targetPath = resolvedProfilePath(env: env, explicitPath: path)
        let enforceRoot = requireRootOwnership ?? (env.sysRoot.path == "/")

        let parentPath = (targetPath as NSString).deletingLastPathComponent
        var parentSt = stat()
        if !parentPath.isEmpty, lstat(parentPath, &parentSt) == 0, (parentSt.st_mode & S_IFMT) == S_IFLNK {
            throw GarnetTuningProfileError.symlinkRefused(parentPath)
        }

        let fd = open(targetPath, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)
        if fd < 0 {
            let err = errno
            if err == ENOENT { return nil }
            if err == ELOOP { throw GarnetTuningProfileError.symlinkRefused(targetPath) }
            throw GarnetTuningProfileError.ioFailed("Cannot open \(targetPath): errno \(err)")
        }
        defer { _ = close(fd) }

        var st = stat()
        guard fstat(fd, &st) == 0 else {
            throw GarnetTuningProfileError.ioFailed("fstat failed on \(targetPath): errno \(errno)")
        }
        guard (st.st_mode & S_IFMT) == S_IFREG else {
            throw GarnetTuningProfileError.invalidProfile("Tuning profile path is not a regular file: \(targetPath)")
        }
        if enforceRoot {
            guard st.st_uid == 0 else {
                throw GarnetTuningProfileError.permissionDenied("Tuning profile must be owned by root (uid=0): \(targetPath)")
            }
            guard (st.st_mode & 0o022) == 0 else {
                throw GarnetTuningProfileError.permissionDenied("Tuning profile must not be group/world writable: \(targetPath)")
            }
        }
        guard st.st_size > 0 && st.st_size <= maxProfileBytes else {
            throw GarnetTuningProfileError.invalidProfile("Tuning profile file size out of range (\(st.st_size) bytes)")
        }

        var data = Data()
        var buf = [UInt8](repeating: 0, count: 4096)
        while true {
            let n = read(fd, &buf, buf.count)
            if n < 0 {
                if errno == EINTR { continue }
                throw GarnetTuningProfileError.ioFailed("Read failed on \(targetPath): errno \(errno)")
            }
            if n == 0 { break }
            data.append(contentsOf: buf[0..<n])
        }

        let decoded: GarnetTuningProfileFile
        do {
            decoded = try JSONDecoder().decode(GarnetTuningProfileFile.self, from: data)
        } catch {
            throw GarnetTuningProfileError.invalidProfile("Malformed tuning profile JSON at \(targetPath): \(error)")
        }
        try validateProfileFile(decoded)
        return decoded
    }

    public static func save(
        _ file: GarnetTuningProfileFile,
        to path: String? = nil,
        env: HostEnvironment = HostEnvironment(),
        requireRootOwnership: Bool? = nil
    ) throws {
        try validateProfileFile(file)
        let targetPath = resolvedProfilePath(env: env, explicitPath: path)
        let enforceRoot = requireRootOwnership ?? (env.sysRoot.path == "/")
        if enforceRoot && env.effectiveUID != 0 {
            throw GarnetTuningProfileError.permissionDenied("Saving system tuning profile requires root privileges")
        }

        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        let data: Data
        do {
            data = try encoder.encode(file)
        } catch {
            throw GarnetTuningProfileError.ioFailed("Failed encoding tuning profile JSON: \(error)")
        }
        try writeAtomicallyNoFollow(data, to: targetPath, mode: 0o644)
    }

    @discardableResult
    public static func upsert(
        gpu: GarnetGpuIdentity,
        patch: GarnetTuningProfilePatch,
        env: HostEnvironment = HostEnvironment(),
        profilePath: String? = nil,
        cliPath: String? = nil,
        installDaemon: Bool = true,
        requireRootOwnership: Bool? = nil
    ) throws -> GarnetTuningProfileFile? {
        let enforceRoot = requireRootOwnership ?? (env.sysRoot.path == "/")
        if enforceRoot && env.effectiveUID != 0 {
            throw GarnetTuningProfileError.permissionDenied("Updating system tuning profile requires root privileges")
        }
        let targetPath = resolvedProfilePath(env: env, explicitPath: profilePath)
        let existing = try load(from: targetPath, env: env, requireRootOwnership: enforceRoot)

        var profiles = existing?.profiles ?? []
        let matchIdx: Int? = {
            if let loc = gpu.normalizedPciLocation, !loc.isEmpty,
               let idx = profiles.firstIndex(where: { $0.gpu.normalizedPciLocation == loc }) {
                return idx
            }
            return profiles.firstIndex(where: { $0.gpu.gpuIndex == gpu.gpuIndex })
        }()

        let prev = matchIdx.map { profiles[$0] }
        var nextCurve = prev?.fanCurve
        var nextFloor = prev?.fanFloorPct
        var nextZero = prev?.zeroRpm
        var nextPpt = prev?.pptOffsetPct

        switch patch.fanCurve {
        case .unchanged: break
        case .set(let c):
            nextCurve = c
            nextFloor = nil
        case .clear:
            nextCurve = nil
        }

        switch patch.fanFloorPct {
        case .unchanged: break
        case .set(let f):
            nextFloor = f
            nextCurve = nil
        case .clear:
            nextFloor = nil
        }

        switch patch.zeroRpm {
        case .unchanged: break
        case .set(let z):
            nextZero = z
        case .clear:
            nextZero = nil
        }

        switch patch.pptOffsetPct {
        case .unchanged: break
        case .set(let p):
            nextPpt = p
        case .clear:
            nextPpt = nil
        }

        let mergedGpu = GarnetGpuIdentity(
            gpuIndex: gpu.gpuIndex,
            pciVendorID: gpu.pciVendorID ?? prev?.gpu.pciVendorID,
            pciDeviceID: gpu.pciDeviceID ?? prev?.gpu.pciDeviceID,
            pciRevisionID: gpu.pciRevisionID ?? prev?.gpu.pciRevisionID,
            pciLocation: gpu.pciLocation ?? prev?.gpu.pciLocation,
            boardModel: gpu.boardModel ?? prev?.gpu.boardModel
        )
        let merged = GarnetGpuTuningProfile(
            gpu: mergedGpu,
            fanCurve: nextCurve,
            fanFloorPct: nextFloor,
            zeroRpm: nextZero,
            pptOffsetPct: nextPpt
        )

        if merged.isEmpty {
            if let idx = matchIdx {
                profiles.remove(at: idx)
            }
        } else {
            try validateGpuProfile(merged)
            if let idx = matchIdx {
                profiles[idx] = merged
            } else {
                profiles.append(merged)
            }
        }

        if profiles.isEmpty {
            try unlinkIfRegular(targetPath)
            if installDaemon {
                _ = try uninstallLaunchDaemon(env: env, requireRootOwnership: enforceRoot)
            }
            return nil
        }

        profiles.sort { $0.gpu.gpuIndex < $1.gpu.gpuIndex }
        let updated = GarnetTuningProfileFile(
            schemaVersion: GarnetTuningProfileFile.currentSchemaVersion,
            updatedISO8601: ISO8601DateFormatter().string(from: Date()),
            profiles: profiles
        )
        try save(updated, to: targetPath, env: env, requireRootOwnership: enforceRoot)
        if installDaemon {
            _ = try installLaunchDaemon(cliPath: cliPath, env: env, requireRootOwnership: enforceRoot)
        }
        return updated
    }

    @discardableResult
    public static func clear(
        gpuIndex: Int? = nil,
        env: HostEnvironment = HostEnvironment(),
        profilePath: String? = nil,
        uninstallDaemonIfEmpty: Bool = true,
        requireRootOwnership: Bool? = nil
    ) throws -> (removedProfileFile: Bool, remainingProfiles: Int, daemon: GarnetFanDaemonStatus) {
        let enforceRoot = requireRootOwnership ?? (env.sysRoot.path == "/")
        if enforceRoot && env.effectiveUID != 0 {
            throw GarnetTuningProfileError.permissionDenied("Clearing system tuning profile requires root privileges")
        }
        let targetPath = resolvedProfilePath(env: env, explicitPath: profilePath)

        if let targetGpu = gpuIndex {
            guard (0...maxGpuIndex).contains(targetGpu) else {
                throw GarnetTuningProfileError.invalidArguments("Invalid GPU index \(targetGpu)")
            }
            if let existing = try load(from: targetPath, env: env, requireRootOwnership: enforceRoot) {
                let remaining = existing.profiles.filter { $0.gpu.gpuIndex != targetGpu }
                if !remaining.isEmpty {
                    let updated = GarnetTuningProfileFile(
                        schemaVersion: GarnetTuningProfileFile.currentSchemaVersion,
                        updatedISO8601: ISO8601DateFormatter().string(from: Date()),
                        profiles: remaining
                    )
                    try save(updated, to: targetPath, env: env, requireRootOwnership: enforceRoot)
                    return (false, remaining.count, daemonStatus(env: env))
                }
            }
        }

        let removed = try unlinkIfRegular(targetPath)
        let daemon: GarnetFanDaemonStatus
        if uninstallDaemonIfEmpty {
            daemon = try uninstallLaunchDaemon(env: env, requireRootOwnership: enforceRoot)
        } else {
            daemon = daemonStatus(env: env)
        }
        return (removed, 0, daemon)
    }

    // MARK: - Root LaunchDaemon (com.garnet.fan-profile.plist)

    public static func generateLaunchDaemonPlist(
        cliPath: String = GarnetPaths.selfContainedCLIPath,
        waitSeconds: Int = defaultBootWaitSeconds
    ) throws -> Data {
        let cleanCLI = cliPath.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !cleanCLI.isEmpty,
              cleanCLI.hasPrefix("/"),
              !cleanCLI.contains("\0"),
              !cleanCLI.split(separator: "/").contains("..") else {
            throw GarnetTuningProfileError.invalidArguments("LaunchDaemon CLI path must be a clean absolute path: \(cliPath)")
        }
        let clampedWait = max(0, min(120, waitSeconds))
        var programArgs = [cleanCLI, "fan", "apply-saved"]
        if clampedWait > 0 {
            programArgs.append(contentsOf: ["--wait-seconds", "\(clampedWait)"])
        }
        let dict: [String: Any] = [
            "Label": GarnetPaths.fanProfileDaemonLabel,
            "ProgramArguments": programArgs,
            "RunAtLoad": true,
            "KeepAlive": false,
            "StandardOutPath": GarnetPaths.fanProfileLogPath,
            "StandardErrorPath": GarnetPaths.fanProfileLogPath
        ]
        do {
            return try PropertyListSerialization.data(fromPropertyList: dict, format: .xml, options: 0)
        } catch {
            throw GarnetTuningProfileError.ioFailed("Failed encoding LaunchDaemon plist: \(error)")
        }
    }

    public static func daemonStatus(env: HostEnvironment = HostEnvironment()) -> GarnetFanDaemonStatus {
        let plistPath = resolvedDaemonPlistPath(env: env)
        var st = stat()
        let exists = lstat(plistPath, &st) == 0
        let isSym = exists && (st.st_mode & S_IFMT) == S_IFLNK
        let isReg = exists && (st.st_mode & S_IFMT) == S_IFREG

        var runAtLoad: Bool?
        var progArgs: [String] = []
        if isReg,
           let data = try? Data(contentsOf: URL(fileURLWithPath: plistPath)),
           let dict = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any] {
            runAtLoad = dict["RunAtLoad"] as? Bool
            progArgs = (dict["ProgramArguments"] as? [String]) ?? []
        }

        let loaded: Bool
        if env.sysRoot.path == "/" && isReg {
            loaded = env.runner.run("/bin/launchctl", ["print", "system/\(GarnetPaths.fanProfileDaemonLabel)"], timeoutSeconds: 5).exitCode == 0
        } else {
            loaded = false
        }

        return GarnetFanDaemonStatus(
            label: GarnetPaths.fanProfileDaemonLabel,
            plistPath: plistPath,
            installed: isReg,
            loaded: loaded,
            isSymlink: isSym,
            runAtLoad: runAtLoad,
            programArguments: progArgs
        )
    }

    @discardableResult
    public static func installLaunchDaemon(
        cliPath: String? = nil,
        waitSeconds: Int = defaultBootWaitSeconds,
        env: HostEnvironment = HostEnvironment(),
        requireRootOwnership: Bool? = nil
    ) throws -> GarnetFanDaemonStatus {
        let enforceRoot = requireRootOwnership ?? (env.sysRoot.path == "/")
        if enforceRoot && env.effectiveUID != 0 {
            throw GarnetTuningProfileError.permissionDenied("Installing \(GarnetPaths.fanProfileDaemonLabel) requires root privileges")
        }
        let plistPath = resolvedDaemonPlistPath(env: env)
        let resolvedCLI = cliPath ?? defaultCLIPath(env: env)
        let plistData = try generateLaunchDaemonPlist(cliPath: resolvedCLI, waitSeconds: waitSeconds)

        let logDirPath = env.url(forSystemPath: GarnetPaths.logsDir).path
        var logSt = stat()
        if lstat(logDirPath, &logSt) != 0 {
            try? FileManager.default.createDirectory(atPath: logDirPath, withIntermediateDirectories: true)
        }

        try writeAtomicallyNoFollow(plistData, to: plistPath, mode: 0o644)
        if env.sysRoot.path == "/" && env.effectiveUID == 0 {
            _ = env.runner.run("/usr/sbin/chown", ["root:wheel", plistPath], timeoutSeconds: 5)
            // Ensure service is not disabled in launchd overrides for next boot without recursively invoking RunAtLoad now.
            _ = env.runner.run("/bin/launchctl", ["enable", "system/\(GarnetPaths.fanProfileDaemonLabel)"], timeoutSeconds: 5)
        }
        return daemonStatus(env: env)
    }

    @discardableResult
    public static func uninstallLaunchDaemon(
        env: HostEnvironment = HostEnvironment(),
        requireRootOwnership: Bool? = nil
    ) throws -> GarnetFanDaemonStatus {
        let enforceRoot = requireRootOwnership ?? (env.sysRoot.path == "/")
        if enforceRoot && env.effectiveUID != 0 {
            throw GarnetTuningProfileError.permissionDenied("Removing \(GarnetPaths.fanProfileDaemonLabel) requires root privileges")
        }
        if env.sysRoot.path == "/" {
            _ = env.runner.run("/bin/launchctl", ["bootout", "system/\(GarnetPaths.fanProfileDaemonLabel)"], timeoutSeconds: 5)
        }
        let plistPath = resolvedDaemonPlistPath(env: env)
        _ = try unlinkIfRegular(plistPath)
        return daemonStatus(env: env)
    }

    public static func collectSavedStatus(
        env: HostEnvironment = HostEnvironment(),
        profilePath: String? = nil,
        requireRootOwnership: Bool? = nil
    ) -> GarnetTuningSavedStatus {
        let targetPath = resolvedProfilePath(env: env, explicitPath: profilePath)
        var st = stat()
        let exists = lstat(targetPath, &st) == 0
        var file: GarnetTuningProfileFile?
        var loadError: String?
        do {
            file = try load(from: targetPath, env: env, requireRootOwnership: requireRootOwnership)
        } catch {
            loadError = "\(error)"
        }
        return GarnetTuningSavedStatus(
            profilePath: targetPath,
            profileExists: exists,
            profileLoadError: loadError,
            profileFile: file,
            daemon: daemonStatus(env: env)
        )
    }

    // MARK: - Low-level safe file helpers

    private static func writeAtomicallyNoFollow(_ data: Data, to path: String, mode: mode_t) throws {
        let parentPath = (path as NSString).deletingLastPathComponent
        var parentSt = stat()
        if lstat(parentPath, &parentSt) == 0 {
            if (parentSt.st_mode & S_IFMT) == S_IFLNK {
                throw GarnetTuningProfileError.symlinkRefused(parentPath)
            }
            guard (parentSt.st_mode & S_IFMT) == S_IFDIR else {
                throw GarnetTuningProfileError.ioFailed("Parent is not a directory: \(parentPath)")
            }
        } else {
            do {
                try FileManager.default.createDirectory(atPath: parentPath, withIntermediateDirectories: true)
            } catch {
                throw GarnetTuningProfileError.ioFailed("Cannot create directory \(parentPath): \(error)")
            }
        }

        var existingSt = stat()
        if lstat(path, &existingSt) == 0 {
            if (existingSt.st_mode & S_IFMT) == S_IFLNK {
                throw GarnetTuningProfileError.symlinkRefused(path)
            }
            guard (existingSt.st_mode & S_IFMT) == S_IFREG else {
                throw GarnetTuningProfileError.ioFailed("Refusing to overwrite non-regular file: \(path)")
            }
        }

        let tmpPath = path + ".tmp.\(UUID().uuidString)"
        let fd = open(tmpPath, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode)
        guard fd >= 0 else {
            throw GarnetTuningProfileError.ioFailed("Cannot create temp file \(tmpPath): errno \(errno)")
        }
        var committed = false
        defer {
            _ = close(fd)
            if !committed {
                _ = unlink(tmpPath)
            }
        }

        try data.withUnsafeBytes { rawBuf in
            guard let base = rawBuf.baseAddress else { return }
            var written = 0
            while written < rawBuf.count {
                let n = write(fd, base.advanced(by: written), rawBuf.count - written)
                if n < 0 {
                    if errno == EINTR { continue }
                    throw GarnetTuningProfileError.ioFailed("Write failed on \(tmpPath): errno \(errno)")
                }
                written += n
            }
        }
        _ = fsync(fd)
        guard rename(tmpPath, path) == 0 else {
            throw GarnetTuningProfileError.ioFailed("Atomic rename to \(path) failed: errno \(errno)")
        }
        committed = true
    }

    @discardableResult
    private static func unlinkIfRegular(_ path: String) throws -> Bool {
        var st = stat()
        if lstat(path, &st) != 0 {
            if errno == ENOENT { return false }
            throw GarnetTuningProfileError.ioFailed("Cannot stat \(path): errno \(errno)")
        }
        if (st.st_mode & S_IFMT) == S_IFLNK {
            throw GarnetTuningProfileError.symlinkRefused(path)
        }
        guard (st.st_mode & S_IFMT) == S_IFREG else {
            throw GarnetTuningProfileError.ioFailed("Refusing to remove non-regular path: \(path)")
        }
        guard unlink(path) == 0 else {
            if errno == ENOENT { return false }
            throw GarnetTuningProfileError.ioFailed("Cannot remove \(path): errno \(errno)")
        }
        return true
    }
}
