// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// ExternalDisplayControl.swift: Pure-Swift GarnetCore API for hardware DDC/CI
// external display discovery and control via IOKit (never fakes software
// brightness) and Tier 2 CoreAudio HAL plug-in lifecycle management.

import Foundation
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif
#if canImport(IOKit)
import CoreFoundation
import IOKit
import IOKit.graphics
#endif

// MARK: - Hardware DDC/CI External Display Types

public enum ExternalDisplayControlKind: String, CaseIterable, Codable, Equatable, Hashable, Sendable {
    case brightness = "brightness"
    case contrast = "contrast"
    case speakerVolume = "speaker-volume"
    case audioMute = "audio-mute-and-screen-blank"

    public var parameterKey: String { rawValue }

    public var vcpCode: UInt8 {
        switch self {
        case .brightness: return 0x10
        case .contrast: return 0x12
        case .speakerVolume: return 0x62
        case .audioMute: return 0x8D
        }
    }
}

public struct ExternalDisplayParameterRange: Codable, Equatable, Sendable {
    public let min: Int32
    public let max: Int32
    public let value: Int32

    public init(min: Int32, max: Int32, value: Int32) {
        self.min = min
        self.max = max
        self.value = value
    }

    public var isValid: Bool {
        max > min
    }

    public func contains(_ candidate: Int32) -> Bool {
        isValid && candidate >= min && candidate <= max
    }

    public func normalizedFraction() -> Double {
        guard isValid else { return 0.0 }
        let clamped = Swift.min(Swift.max(value, min), max)
        return Double(clamped - min) / Double(max - min)
    }

    public func scaledValue(forFraction fraction: Double) -> Int32? {
        guard isValid, fraction.isFinite, fraction >= 0.0, fraction <= 1.0 else {
            return nil
        }
        let span = Double(max - min)
        let scaled = Double(min) + (span * fraction).rounded()
        let clamped = Swift.min(Swift.max(Int64(scaled), Int64(min)), Int64(max))
        return Int32(clamped)
    }
}

public struct ExternalDisplayInfo: Codable, Equatable, Sendable {
    public let registryID: UInt64
    public let productName: String
    public let framebufferClassName: String
    public let hasGarnetI2CInterface: Bool
    public let hasGarnetParameterHandler: Bool
    public let parameters: [ExternalDisplayControlKind: ExternalDisplayParameterRange]

    public init(
        registryID: UInt64,
        productName: String,
        framebufferClassName: String,
        hasGarnetI2CInterface: Bool,
        hasGarnetParameterHandler: Bool,
        parameters: [ExternalDisplayControlKind: ExternalDisplayParameterRange]
    ) {
        self.registryID = registryID
        self.productName = productName
        self.framebufferClassName = framebufferClassName
        self.hasGarnetI2CInterface = hasGarnetI2CInterface
        self.hasGarnetParameterHandler = hasGarnetParameterHandler
        self.parameters = parameters
    }

    public var supportsHardwareDDC: Bool {
        (hasGarnetI2CInterface || hasGarnetParameterHandler) && !parameters.isEmpty
    }

    public func range(for control: ExternalDisplayControlKind) -> ExternalDisplayParameterRange? {
        guard let r = parameters[control], r.isValid else { return nil }
        return r
    }

    public var supportsBrightness: Bool { range(for: .brightness) != nil }
    public var supportsContrast: Bool { range(for: .contrast) != nil }
    public var supportsSpeakerVolume: Bool { range(for: .speakerVolume) != nil }
    public var supportsAudioMute: Bool { range(for: .audioMute) != nil }
}

public enum ExternalDisplayControlError: Error, Equatable, CustomStringConvertible, Sendable {
    case unsupportedPlatform(String)
    case displayNotFound(UInt64)
    case hardwareDDCUnsupported(displayID: UInt64, control: ExternalDisplayControlKind)
    case valueOutOfBounds(control: ExternalDisplayControlKind, value: Int32, min: Int32, max: Int32)
    case invalidFraction(Double)
    case ioKitFailure(operation: String, kernReturn: Int32)
    case invalidBundle(String)
    case symlinkRefused(String)
    case permissionDenied(String)
    case commandFailed(command: String, exitCode: Int32, stderr: String)

    public var description: String {
        switch self {
        case .unsupportedPlatform(let msg):
            return "External display hardware control unavailable on this platform: \(msg)"
        case .displayNotFound(let id):
            return String(format: "External display registry entry 0x%llx not found.", id)
        case .hardwareDDCUnsupported(let id, let control):
            return String(
                format: "Display 0x%llx does not advertise hardware DDC/CI control '%@' (fail-closed; software dimming is never substituted).",
                id,
                control.parameterKey
            )
        case .valueOutOfBounds(let control, let value, let minVal, let maxVal):
            return "Value \(value) for '\(control.parameterKey)' is outside hardware bounds [\(minVal)...\(maxVal)]."
        case .invalidFraction(let frac):
            return "Normalized control fraction \(frac) is outside [0.0...1.0]."
        case .ioKitFailure(let op, let kr):
            return String(format: "IOKit operation '%@' failed (kern_return_t=0x%08x).", op, UInt32(bitPattern: kr))
        case .invalidBundle(let msg):
            return "Invalid CoreAudio HAL bundle: \(msg)"
        case .symlinkRefused(let path):
            return "Refusing symbolic-link path: \(path)"
        case .permissionDenied(let msg):
            return "Administrator privileges required: \(msg)"
        case .commandFailed(let cmd, let code, let err):
            return "Command '\(cmd)' failed with exit code \(code): \(err)"
        }
    }
}

// MARK: - Backend Protocol & IOKit Implementation

public protocol ExternalDisplayBackend: Sendable {
    func discoverDisplays() throws -> [ExternalDisplayInfo]
    func readParameter(displayRegistryID: UInt64, control: ExternalDisplayControlKind) throws -> ExternalDisplayParameterRange
    func writeParameter(displayRegistryID: UInt64, control: ExternalDisplayControlKind, value: Int32) throws
}

public struct IOKitExternalDisplayBackend: ExternalDisplayBackend {
    public init() {}

    public func discoverDisplays() throws -> [ExternalDisplayInfo] {
#if canImport(IOKit)
        var iter: io_iterator_t = 0
        guard let matching = IOServiceMatching("AppleDisplay") else {
            throw ExternalDisplayControlError.ioKitFailure(operation: "IOServiceMatching(AppleDisplay)", kernReturn: -1)
        }
        let kr = IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iter)
        guard kr == KERN_SUCCESS else {
            throw ExternalDisplayControlError.ioKitFailure(operation: "IOServiceGetMatchingServices", kernReturn: kr)
        }
        defer { IOObjectRelease(iter) }

        var results: [ExternalDisplayInfo] = []
        while true {
            let svc = IOIteratorNext(iter)
            if svc == 0 { break }
            defer { IOObjectRelease(svc) }

            var regID: UInt64 = 0
            guard IORegistryEntryGetRegistryEntryID(svc, &regID) == KERN_SUCCESS, regID != 0 else {
                continue
            }

            let fb = Self.findAncestorFramebuffer(for: svc)
            defer {
                if fb != 0 { IOObjectRelease(fb) }
            }

            let fbClass = fb != 0 ? Self.ioClassName(of: fb) : ""
            let isGarnetFb = Self.isGarnetFramebufferClass(fbClass)
            let hasI2C = fb != 0 && Self.hasDescendantService(of: fb, conformingTo: "GarnetI2CInterface")
            let hasParamHandler = fb != 0 && Self.hasDescendantService(of: fb, conformingTo: "GarnetDisplayParameterHandler")

            guard isGarnetFb || hasI2C || hasParamHandler else {
                continue
            }

            let params = Self.copyDisplayParameters(for: svc)
            let name = Self.extractPreferredDisplayName(for: svc) ?? String(format: "External Display (0x%llx)", regID)

            results.append(
                ExternalDisplayInfo(
                    registryID: regID,
                    productName: name,
                    framebufferClassName: fbClass,
                    hasGarnetI2CInterface: hasI2C,
                    hasGarnetParameterHandler: hasParamHandler,
                    parameters: params
                )
            )
        }
        return results
#else
        throw ExternalDisplayControlError.unsupportedPlatform("IOKit framework unavailable")
#endif
    }

    public func readParameter(
        displayRegistryID: UInt64,
        control: ExternalDisplayControlKind
    ) throws -> ExternalDisplayParameterRange {
#if canImport(IOKit)
        let svc = try Self.lookupDisplayService(registryID: displayRegistryID)
        defer { IOObjectRelease(svc) }

        let params = Self.copyDisplayParameters(for: svc)
        guard let range = params[control], range.isValid else {
            throw ExternalDisplayControlError.hardwareDDCUnsupported(
                displayID: displayRegistryID,
                control: control
            )
        }
        return range
#else
        throw ExternalDisplayControlError.unsupportedPlatform("IOKit framework unavailable")
#endif
    }

    public func writeParameter(
        displayRegistryID: UInt64,
        control: ExternalDisplayControlKind,
        value: Int32
    ) throws {
#if canImport(IOKit)
        let svc = try Self.lookupDisplayService(registryID: displayRegistryID)
        defer { IOObjectRelease(svc) }

        let rawDict = Self.copyRawParameterDictionary(for: svc)
        let params = Self.parseParameters(from: rawDict)
        guard let range = params[control], range.isValid else {
            throw ExternalDisplayControlError.hardwareDDCUnsupported(
                displayID: displayRegistryID,
                control: control
            )
        }
        guard range.contains(value) else {
            throw ExternalDisplayControlError.valueOutOfBounds(
                control: control,
                value: value,
                min: range.min,
                max: range.max
            )
        }

        let kr = IODisplaySetIntegerParameter(svc, IOOptionBits(0), control.parameterKey as CFString, value)
        guard kr == KERN_SUCCESS else {
            throw ExternalDisplayControlError.ioKitFailure(
                operation: "IODisplaySetIntegerParameter(\(control.parameterKey))",
                kernReturn: kr
            )
        }

        if control == .brightness, rawDict["commit"] != nil {
            _ = IODisplaySetIntegerParameter(svc, IOOptionBits(0), "commit" as CFString, 1)
        }
#else
        throw ExternalDisplayControlError.unsupportedPlatform("IOKit framework unavailable")
#endif
    }

#if canImport(IOKit)
    private static func lookupDisplayService(registryID: UInt64) throws -> io_service_t {
        guard let matching = IORegistryEntryIDMatching(registryID) else {
            throw ExternalDisplayControlError.displayNotFound(registryID)
        }
        let svc = IOServiceGetMatchingService(kIOMainPortDefault, matching)
        guard svc != 0 else {
            throw ExternalDisplayControlError.displayNotFound(registryID)
        }
        return svc
    }

    private static func findAncestorFramebuffer(for service: io_service_t) -> io_registry_entry_t {
        var cur: io_registry_entry_t = service
        IOObjectRetain(cur)
        for _ in 0..<6 {
            var parent: io_registry_entry_t = 0
            let kr = IORegistryEntryGetParentEntry(cur, kIOServicePlane, &parent)
            IOObjectRelease(cur)
            guard kr == KERN_SUCCESS, parent != 0 else {
                return 0
            }
            if IOObjectConformsTo(parent, "IOFramebuffer") != 0 {
                return parent
            }
            cur = parent
        }
        IOObjectRelease(cur)
        return 0
    }

    private static func ioClassName(of entry: io_registry_entry_t) -> String {
        if let cfName = IOObjectCopyClass(entry)?.takeRetainedValue() as String? {
            return cfName
        }
        return ""
    }

    private static func isGarnetFramebufferClass(_ name: String) -> Bool {
        name == "AMDGarnetPrimaryFramebuffer" || name == "GarnetFramebuffer"
    }

    private static func hasDescendantService(of root: io_registry_entry_t, conformingTo className: String) -> Bool {
        var iter: io_iterator_t = 0
        guard IORegistryEntryGetChildIterator(root, kIOServicePlane, &iter) == KERN_SUCCESS else {
            return false
        }
        defer { IOObjectRelease(iter) }

        while true {
            let child = IOIteratorNext(iter)
            if child == 0 { break }
            defer { IOObjectRelease(child) }
            if IOObjectConformsTo(child, className) != 0 {
                return true
            }
        }
        return false
    }

    private static func copyRawParameterDictionary(for svc: io_service_t) -> [String: Any] {
        var unmanagedParams: Unmanaged<CFDictionary>?
        let kr = IODisplayCopyParameters(svc, IOOptionBits(0), &unmanagedParams)
        guard kr == KERN_SUCCESS, let cfDict = unmanagedParams?.takeRetainedValue() else {
            return [:]
        }
        return (cfDict as NSDictionary) as? [String: Any] ?? [:]
    }

    private static func parseParameters(from raw: [String: Any]) -> [ExternalDisplayControlKind: ExternalDisplayParameterRange] {
        var parsed: [ExternalDisplayControlKind: ExternalDisplayParameterRange] = [:]
        for kind in ExternalDisplayControlKind.allCases {
            guard let entry = raw[kind.parameterKey] as? [String: Any],
                  let minNum = entry["min"] as? NSNumber,
                  let maxNum = entry["max"] as? NSNumber else {
                continue
            }
            let minVal = minNum.int32Value
            let maxVal = maxNum.int32Value
            guard maxVal > minVal else { continue }
            let curVal = (entry["value"] as? NSNumber)?.int32Value ?? minVal
            parsed[kind] = ExternalDisplayParameterRange(min: minVal, max: maxVal, value: curVal)
        }
        return parsed
    }

    private static func copyDisplayParameters(for svc: io_service_t) -> [ExternalDisplayControlKind: ExternalDisplayParameterRange] {
        parseParameters(from: copyRawParameterDictionary(for: svc))
    }

    private static func extractPreferredDisplayName(for svc: io_service_t) -> String? {
        guard let info = IODisplayCreateInfoDictionary(svc, IOOptionBits(kIODisplayOnlyPreferredName))?.takeRetainedValue() as? [String: Any],
              let names = info[kDisplayProductName] as? [String: String] else {
            return nil
        }
        for (_, candidate) in names.sorted(by: { $0.key < $1.key }) {
            let trimmed = candidate.trimmingCharacters(in: .whitespacesAndNewlines)
            if !trimmed.isEmpty {
                return trimmed
            }
        }
        return nil
    }
#endif
}

// MARK: - High-Level External Display Controller

public final class ExternalDisplayController: @unchecked Sendable {
    private let backend: ExternalDisplayBackend

    public init(backend: ExternalDisplayBackend = IOKitExternalDisplayBackend()) {
        self.backend = backend
    }

    public func discoverExternalDisplays() throws -> [ExternalDisplayInfo] {
        try backend.discoverDisplays()
    }

    public func readParameter(
        displayRegistryID: UInt64,
        control: ExternalDisplayControlKind
    ) throws -> ExternalDisplayParameterRange {
        try backend.readParameter(displayRegistryID: displayRegistryID, control: control)
    }

    public func setValue(
        displayRegistryID: UInt64,
        control: ExternalDisplayControlKind,
        value: Int32
    ) throws {
        try backend.writeParameter(displayRegistryID: displayRegistryID, control: control, value: value)
    }

    public func setNormalizedFraction(
        displayRegistryID: UInt64,
        control: ExternalDisplayControlKind,
        fraction: Double
    ) throws -> Int32 {
        guard fraction.isFinite, fraction >= 0.0, fraction <= 1.0 else {
            throw ExternalDisplayControlError.invalidFraction(fraction)
        }
        let range = try backend.readParameter(displayRegistryID: displayRegistryID, control: control)
        guard let scaled = range.scaledValue(forFraction: fraction) else {
            throw ExternalDisplayControlError.invalidFraction(fraction)
        }
        try backend.writeParameter(displayRegistryID: displayRegistryID, control: control, value: scaled)
        return scaled
    }
}

// MARK: - Tier 2 CoreAudio HAL Plug-In Lifecycle Manager

public struct CoreAudioKickstartCommand: Codable, Equatable, Sendable {
    public let executable: String
    public let arguments: [String]

    public init(
        executable: String = "/bin/launchctl",
        arguments: [String] = ["kickstart", "-kp", "system/com.apple.audio.coreaudiod"]
    ) {
        self.executable = executable
        self.arguments = arguments
    }

    public var renderedCommandLine: String {
        ([executable] + arguments).joined(separator: " ")
    }
}

public struct DisplayAudioHALStatus: Codable, Equatable, Sendable {
    public let installed: Bool
    public let installPath: String
    public let bundleValid: Bool
    public let ownershipValid: Bool
    public let permissionsValid: Bool
    public let symlinkClean: Bool
    public let bundleVersion: String?
    public let issues: [String]

    public var isHealthy: Bool {
        installed && bundleValid && ownershipValid && permissionsValid && symlinkClean && issues.isEmpty
    }
}

public struct DisplayAudioHALOptions: Sendable {
    public let dryRun: Bool
    public let restartCoreAudio: Bool
    public let allowNonRootSandbox: Bool
    public let verifyCodeSignature: Bool

    public init(
        dryRun: Bool = false,
        restartCoreAudio: Bool = true,
        allowNonRootSandbox: Bool = false,
        verifyCodeSignature: Bool = true
    ) {
        self.dryRun = dryRun
        self.restartCoreAudio = restartCoreAudio
        self.allowNonRootSandbox = allowNonRootSandbox
        self.verifyCodeSignature = verifyCodeSignature
    }
}

public struct DisplayAudioHALActionPlan: Codable, Equatable, Sendable {
    public let action: String
    public let dryRun: Bool
    public let executed: Bool
    public let sourceBundlePath: String?
    public let targetBundlePath: String
    public let kickstartCommand: CoreAudioKickstartCommand
    public let coreAudioRestarted: Bool
    public let message: String
}

public final class DisplayAudioHALManager: @unchecked Sendable {
    public static let halPlugInsDir = "/Library/Audio/Plug-Ins/HAL"
    public static let driverBundleName = "GarnetDisplayAudio.driver"
    public static let driverBundlePath = halPlugInsDir + "/" + driverBundleName
    public static let driverBundleID = "org.garnet.GarnetDisplayAudio"
    public static let driverExecutableName = "GarnetDisplayAudio"
    public static let driverExecutableRelPath = "Contents/MacOS/GarnetDisplayAudio"
    public static let driverInfoPlistRelPath = "Contents/Info.plist"
    public static let kickstartCommand = CoreAudioKickstartCommand()

    private let rootURL: URL
    private let runner: CommandRunning

    public init(rootURL: URL = URL(fileURLWithPath: "/"), runner: CommandRunning = ProcessCommandRunner()) {
        self.rootURL = rootURL
        self.runner = runner
    }

    public var halDirectoryURL: URL {
        resolvedURL(forAbsolutePath: Self.halPlugInsDir)
    }

    public var targetBundleURL: URL {
        resolvedURL(forAbsolutePath: Self.driverBundlePath)
    }

    public func status(requireRootOwnership: Bool? = nil) -> DisplayAudioHALStatus {
        let enforceRoot = requireRootOwnership ?? isLiveRoot
        let bundleURL = targetBundleURL
        var issues: [String] = []

        var rootStat = stat()
        if lstat(bundleURL.path, &rootStat) != 0 {
            return DisplayAudioHALStatus(
                installed: false,
                installPath: bundleURL.path,
                bundleValid: false,
                ownershipValid: false,
                permissionsValid: false,
                symlinkClean: true,
                bundleVersion: nil,
                issues: ["CoreAudio HAL plug-in not installed at \(bundleURL.path)"]
            )
        }

        var symlinkClean = true
        if !ancestorsFreeOfSymlinks(upTo: bundleURL) {
            symlinkClean = false
            issues.append("Symlink detected in parent directory chain of \(bundleURL.path)")
        }
        if (rootStat.st_mode & S_IFMT) == S_IFLNK || (rootStat.st_mode & S_IFMT) != S_IFDIR {
            symlinkClean = false
            issues.append("\(bundleURL.path) is a symlink or non-directory")
        }

        let (bundleValid, version, bundleIssues) = validateBundleStructure(at: bundleURL)
        issues.append(contentsOf: bundleIssues)

        let (ownerOK, permOK, treeSymlinkOK, treeIssues) = auditBundleTreeSecurity(
            at: bundleURL,
            requireRootOwnership: enforceRoot
        )
        if !treeSymlinkOK {
            symlinkClean = false
        }
        issues.append(contentsOf: treeIssues)

        return DisplayAudioHALStatus(
            installed: true,
            installPath: bundleURL.path,
            bundleValid: bundleValid,
            ownershipValid: ownerOK,
            permissionsValid: permOK,
            symlinkClean: symlinkClean,
            bundleVersion: version,
            issues: issues
        )
    }

    public func install(
        from sourceBundleURL: URL,
        options: DisplayAudioHALOptions = DisplayAudioHALOptions()
    ) throws -> DisplayAudioHALActionPlan {
        if !options.allowNonRootSandbox && isLiveRoot && geteuid() != 0 {
            throw ExternalDisplayControlError.permissionDenied(
                "Installing \(Self.driverBundlePath) requires root privileges (uid 0)."
            )
        }

        // Refuse symlinks on source bundle and validate full bundle structure before touching disk.
        try assertNoSymlinksInTree(at: sourceBundleURL)
        let (bundleValid, _, bundleIssues) = validateBundleStructure(at: sourceBundleURL)
        guard bundleValid else {
            throw ExternalDisplayControlError.invalidBundle(bundleIssues.joined(separator: "; "))
        }

        if options.verifyCodeSignature {
            let cs = runner.run("/usr/bin/codesign", ["--verify", "--deep", "--strict", sourceBundleURL.path])
            guard cs.exitCode == 0 else {
                throw ExternalDisplayControlError.invalidBundle(
                    "codesign verification failed for \(sourceBundleURL.path): \(cs.stderr.trimmingCharacters(in: .whitespacesAndNewlines))"
                )
            }
        }

        let destDir = halDirectoryURL
        let destBundle = targetBundleURL
        try assertAncestorsFreeOfSymlinks(upTo: destDir)
        if pathExistsLstat(destBundle.path) {
            try assertNotSymlink(destBundle)
        }

        if options.dryRun {
            return DisplayAudioHALActionPlan(
                action: "install",
                dryRun: true,
                executed: false,
                sourceBundlePath: sourceBundleURL.path,
                targetBundlePath: destBundle.path,
                kickstartCommand: Self.kickstartCommand,
                coreAudioRestarted: false,
                message: "Dry-run: validated \(sourceBundleURL.path) for atomic 0755 root:wheel install to \(destBundle.path)."
            )
        }

        let fm = FileManager.default
        try ensureDirectoryChainSafe(destDir, enforceRootOwner: !options.allowNonRootSandbox && isLiveRoot)

        let stagingURL = destDir.appendingPathComponent(".\(Self.driverBundleName).staging.\(UUID().uuidString)")
        let backupURL = destDir.appendingPathComponent(".\(Self.driverBundleName).backup.\(UUID().uuidString)")

        defer {
            if pathExistsLstat(stagingURL.path) {
                try? fm.removeItem(at: stagingURL)
            }
        }

        try fm.copyItem(at: sourceBundleURL, to: stagingURL)
        try assertNoSymlinksInTree(at: stagingURL)
        try normalizeBundlePermissions(
            at: stagingURL,
            enforceRootOwner: !options.allowNonRootSandbox && isLiveRoot
        )

        var movedOldToBackup = false
        do {
            if pathExistsLstat(destBundle.path) {
                try assertNotSymlink(destBundle)
                try fm.moveItem(at: destBundle, to: backupURL)
                movedOldToBackup = true
            }
            try fm.moveItem(at: stagingURL, to: destBundle)
            if movedOldToBackup {
                try? fm.removeItem(at: backupURL)
            }
        } catch {
            if movedOldToBackup && pathExistsLstat(backupURL.path) && !pathExistsLstat(destBundle.path) {
                try? fm.moveItem(at: backupURL, to: destBundle)
            }
            throw error
        }

        let post = status(requireRootOwnership: !options.allowNonRootSandbox && isLiveRoot)
        guard post.isHealthy else {
            throw ExternalDisplayControlError.invalidBundle(
                "Post-install verification failed: \(post.issues.joined(separator: "; "))"
            )
        }

        var restarted = false
        if options.restartCoreAudio && isLiveRoot {
            try kickstartCoreAudio()
            restarted = true
        }

        return DisplayAudioHALActionPlan(
            action: "install",
            dryRun: false,
            executed: true,
            sourceBundlePath: sourceBundleURL.path,
            targetBundlePath: destBundle.path,
            kickstartCommand: Self.kickstartCommand,
            coreAudioRestarted: restarted,
            message: "Installed \(Self.driverBundleName) to \(destBundle.path) (0755/0644 verified)."
        )
    }

    public func uninstall(
        options: DisplayAudioHALOptions = DisplayAudioHALOptions()
    ) throws -> DisplayAudioHALActionPlan {
        if !options.allowNonRootSandbox && isLiveRoot && geteuid() != 0 {
            throw ExternalDisplayControlError.permissionDenied(
                "Removing \(Self.driverBundlePath) requires root privileges (uid 0)."
            )
        }

        let destBundle = targetBundleURL
        try assertAncestorsFreeOfSymlinks(upTo: halDirectoryURL)

        let existed = pathExistsLstat(destBundle.path)
        if existed {
            try assertNotSymlink(destBundle)
        }

        if options.dryRun {
            return DisplayAudioHALActionPlan(
                action: "uninstall",
                dryRun: true,
                executed: false,
                sourceBundlePath: nil,
                targetBundlePath: destBundle.path,
                kickstartCommand: Self.kickstartCommand,
                coreAudioRestarted: false,
                message: existed
                    ? "Dry-run: would remove \(destBundle.path) and kickstart coreaudiod."
                    : "Dry-run: \(destBundle.path) is already absent."
            )
        }

        if existed {
            try FileManager.default.removeItem(at: destBundle)
        }

        var restarted = false
        if existed && options.restartCoreAudio && isLiveRoot {
            try kickstartCoreAudio()
            restarted = true
        }

        return DisplayAudioHALActionPlan(
            action: "uninstall",
            dryRun: false,
            executed: true,
            sourceBundlePath: nil,
            targetBundlePath: destBundle.path,
            kickstartCommand: Self.kickstartCommand,
            coreAudioRestarted: restarted,
            message: existed
                ? "Removed \(destBundle.path)."
                : "\(destBundle.path) was already absent."
        )
    }

    public func kickstartCoreAudio() throws {
        let cmd = Self.kickstartCommand
        let res = runner.run(cmd.executable, cmd.arguments)
        guard res.exitCode == 0 else {
            throw ExternalDisplayControlError.commandFailed(
                command: cmd.renderedCommandLine,
                exitCode: res.exitCode,
                stderr: res.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
            )
        }
    }

    // MARK: - Private Security & Validation Helpers

    private var isLiveRoot: Bool {
        rootURL.standardizedFileURL.path == "/"
    }

    private func resolvedURL(forAbsolutePath absPath: String) -> URL {
        let trimmed = absPath.hasPrefix("/") ? String(absPath.dropFirst()) : absPath
        return rootURL.appendingPathComponent(trimmed)
    }

    private func pathExistsLstat(_ path: String) -> Bool {
        var st = stat()
        return lstat(path, &st) == 0
    }

    private func assertNotSymlink(_ url: URL) throws {
        var st = stat()
        if lstat(url.path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFLNK {
            throw ExternalDisplayControlError.symlinkRefused(url.path)
        }
    }

    private func ancestorsFreeOfSymlinks(upTo target: URL) -> Bool {
        let stdTarget = target.standardizedFileURL.path
        let stdRoot = rootURL.standardizedFileURL.path
        let components = target.standardizedFileURL.pathComponents
        var cursor = URL(fileURLWithPath: "/")
        for comp in components where comp != "/" {
            cursor.appendPathComponent(comp)
            // Skip checking above sandbox root (e.g. /var -> /private/var on macOS temp dirs).
            if !isLiveRoot && !cursor.path.hasPrefix(stdRoot) && cursor.path != stdRoot {
                continue
            }
            var st = stat()
            if lstat(cursor.path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFLNK {
                return false
            }
            if cursor.path == stdTarget { break }
        }
        return true
    }

    private func assertAncestorsFreeOfSymlinks(upTo target: URL) throws {
        guard ancestorsFreeOfSymlinks(upTo: target) else {
            throw ExternalDisplayControlError.symlinkRefused(target.path)
        }
    }

    private func assertNoSymlinksInTree(at root: URL) throws {
        var rootSt = stat()
        guard lstat(root.path, &rootSt) == 0 else {
            throw ExternalDisplayControlError.invalidBundle("Bundle path does not exist: \(root.path)")
        }
        if (rootSt.st_mode & S_IFMT) == S_IFLNK {
            throw ExternalDisplayControlError.symlinkRefused(root.path)
        }
        guard (rootSt.st_mode & S_IFMT) == S_IFDIR else {
            throw ExternalDisplayControlError.invalidBundle("Bundle path is not a directory: \(root.path)")
        }

        if let enumerator = FileManager.default.enumerator(
            at: root,
            includingPropertiesForKeys: nil,
            options: [.skipsHiddenFiles]
        ) {
            for case let itemURL as URL in enumerator {
                try assertNotSymlink(itemURL)
            }
        }
    }

    private func validateBundleStructure(at bundleURL: URL) -> (Bool, String?, [String]) {
        var issues: [String] = []

        let plistURL = bundleURL.appendingPathComponent(Self.driverInfoPlistRelPath)
        let execURL = bundleURL.appendingPathComponent(Self.driverExecutableRelPath)

        var plistSt = stat()
        if lstat(plistURL.path, &plistSt) != 0 || (plistSt.st_mode & S_IFMT) != S_IFREG {
            issues.append("Missing or invalid \(Self.driverInfoPlistRelPath)")
        }

        var execSt = stat()
        if lstat(execURL.path, &execSt) != 0 || (execSt.st_mode & S_IFMT) != S_IFREG {
            issues.append("Missing or invalid executable \(Self.driverExecutableRelPath)")
        }

        var version: String?
        if let data = try? Data(contentsOf: plistURL),
           let plist = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any] {
            let bid = plist["CFBundleIdentifier"] as? String
            if bid != Self.driverBundleID {
                issues.append("Unexpected CFBundleIdentifier '\(bid ?? "nil")' (expected '\(Self.driverBundleID)')")
            }
            let execName = plist["CFBundleExecutable"] as? String
            if execName != Self.driverExecutableName {
                issues.append("Unexpected CFBundleExecutable '\(execName ?? "nil")' (expected '\(Self.driverExecutableName)')")
            }
            if plist["CFPlugInFactories"] == nil || plist["CFPlugInTypes"] == nil {
                issues.append("Info.plist missing CFPlugInFactories/CFPlugInTypes entries")
            }
            version = (plist["CFBundleShortVersionString"] as? String) ?? (plist["CFBundleVersion"] as? String)
        } else {
            issues.append("Unable to parse \(Self.driverInfoPlistRelPath)")
        }

        return (issues.isEmpty, version, issues)
    }

    private func auditBundleTreeSecurity(
        at bundleURL: URL,
        requireRootOwnership: Bool
    ) -> (ownerOK: Bool, permOK: Bool, symlinkOK: Bool, issues: [String]) {
        var ownerOK = true
        var permOK = true
        var symlinkOK = true
        var issues: [String] = []

        func inspect(_ url: URL, mustBeExec: Bool) {
            var st = stat()
            guard lstat(url.path, &st) == 0 else {
                permOK = false
                issues.append("Failed to stat \(url.lastPathComponent)")
                return
            }
            let ftype = st.st_mode & S_IFMT
            if ftype == S_IFLNK {
                symlinkOK = false
                issues.append("Symlink refused inside bundle: \(url.path)")
                return
            }
            if requireRootOwnership && (st.st_uid != 0 || st.st_gid != 0) {
                ownerOK = false
                issues.append("\(url.lastPathComponent) owned by \(st.st_uid):\(st.st_gid) (expected 0:0 root:wheel)")
            }
            let mode = st.st_mode & 0o7777
            if (mode & 0o022) != 0 {
                permOK = false
                issues.append(String(format: "%@ is group/world-writable (0%o)", url.lastPathComponent, mode))
            }
            if ftype == S_IFDIR || mustBeExec {
                if (mode & 0o555) != 0o555 {
                    permOK = false
                    issues.append(String(format: "%@ missing 0755 read/exec bits (0%o)", url.lastPathComponent, mode))
                }
            } else if ftype == S_IFREG {
                if (mode & 0o444) != 0o444 {
                    permOK = false
                    issues.append(String(format: "%@ missing 0644 read bits (0%o)", url.lastPathComponent, mode))
                }
            }
        }

        let execPath = bundleURL.appendingPathComponent(Self.driverExecutableRelPath).standardizedFileURL.path
        inspect(bundleURL, mustBeExec: false)
        if let enumerator = FileManager.default.enumerator(at: bundleURL, includingPropertiesForKeys: nil) {
            for case let itemURL as URL in enumerator {
                let isExec = itemURL.standardizedFileURL.path == execPath
                inspect(itemURL, mustBeExec: isExec)
            }
        }

        return (ownerOK, permOK, symlinkOK, issues)
    }

    private func ensureDirectoryChainSafe(_ dirURL: URL, enforceRootOwner: Bool) throws {
        try assertAncestorsFreeOfSymlinks(upTo: dirURL)
        if !pathExistsLstat(dirURL.path) {
            try FileManager.default.createDirectory(at: dirURL, withIntermediateDirectories: true)
            _ = chmod(dirURL.path, 0o755)
            if enforceRootOwner {
                _ = chown(dirURL.path, 0, 0)
            }
        } else {
            try assertNotSymlink(dirURL)
        }
    }

    private func normalizeBundlePermissions(at bundleURL: URL, enforceRootOwner: Bool) throws {
        let execPath = bundleURL.appendingPathComponent(Self.driverExecutableRelPath).standardizedFileURL.path
        var targets: [URL] = [bundleURL]
        if let enumerator = FileManager.default.enumerator(at: bundleURL, includingPropertiesForKeys: nil) {
            for case let itemURL as URL in enumerator {
                targets.append(itemURL)
            }
        }
        for url in targets {
            var st = stat()
            guard lstat(url.path, &st) == 0 else {
                throw ExternalDisplayControlError.invalidBundle("Unable to stat staged entry \(url.path)")
            }
            if (st.st_mode & S_IFMT) == S_IFLNK {
                throw ExternalDisplayControlError.symlinkRefused(url.path)
            }
            let isDir = (st.st_mode & S_IFMT) == S_IFDIR
            let isExec = url.standardizedFileURL.path == execPath
            let desiredMode: mode_t = (isDir || isExec) ? 0o755 : 0o644
            guard chmod(url.path, desiredMode) == 0 else {
                throw ExternalDisplayControlError.permissionDenied(
                    "chmod 0\(String(desiredMode, radix: 8)) failed on \(url.path) (errno=\(errno))"
                )
            }
            if enforceRootOwner {
                guard chown(url.path, 0, 0) == 0 else {
                    throw ExternalDisplayControlError.permissionDenied(
                        "chown root:wheel failed on \(url.path) (errno=\(errno))"
                    )
                }
            }
        }
    }
}
