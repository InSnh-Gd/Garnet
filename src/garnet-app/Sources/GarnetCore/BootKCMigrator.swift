import Foundation
import CryptoKit

public enum BootKCMigrationError: Error, CustomStringConvertible, Equatable, Sendable {
    case unsupportedDarwinVersion(Int)
    case invalidDarwinRelease(String)
    case missingRequiredKext(String)
    case duplicatePayloadArtifact(String)
    case invalidDigestFormat(artifact: String, value: String)
    case payloadDigestMismatch(artifact: String, expected: String, actual: String)
    case payloadVerificationFailed(String)
    case missingRecoverEFI
    case missingDualSlotRollbackBackup
    case sfRestrictedBlocksLegacyPurge(currentCSRHex: String, legacyPaths: [String])
    case invalidStepOrder(String)
    case invalidOpenCorePlist(String)

    public var description: String {
        switch self {
        case .unsupportedDarwinVersion(let major):
            return "Unsupported Darwin major version \(major); Pure BootKC requires Darwin 24 (macOS 15) or Darwin 25 (macOS 26)"
        case .invalidDarwinRelease(let raw):
            return "Invalid Darwin kernel release string: \(raw)"
        case .missingRequiredKext(let name):
            return "BootKC payload missing required kext artifact: \(name)"
        case .duplicatePayloadArtifact(let name):
            return "Duplicate BootKC payload artifact digest entry: \(name)"
        case .invalidDigestFormat(let artifact, let value):
            return "Invalid SHA-256 digest for \(artifact): \(value)"
        case .payloadDigestMismatch(let artifact, let expected, let actual):
            return "SHA-256 mismatch for \(artifact): expected \(expected), got \(actual)"
        case .payloadVerificationFailed(let msg):
            return "BootKC payload verification failed: \(msg)"
        case .missingRecoverEFI:
            return "GarnetRecover.efi must exist on the ESP before migrating to Pure BootKC"
        case .missingDualSlotRollbackBackup:
            return "Dual-slot rollback backup must exist on the ESP before mutating OpenCore or SIP"
        case .sfRestrictedBlocksLegacyPurge(let csrHex, let paths):
            return "Cannot purge legacy /Library/Extensions entries (\(paths.joined(separator: ", "))) while csr-active-config is 0x\(csrHex); unrestricted-FS bit (0x0002) is required before tightening SIP to 0x00000000"
        case .invalidStepOrder(let msg):
            return "Migration step ordering violation: \(msg)"
        case .invalidOpenCorePlist(let msg):
            return "Invalid OpenCore config.plist: \(msg)"
        }
    }
}

public struct BootKCKextSpec: Codable, Equatable, Sendable {
    public let bundleName: String
    public let executablePath: String
    public let plistPath: String
    public let comment: String
    public let optional: Bool

    public init(
        bundleName: String,
        executablePath: String,
        plistPath: String = "Contents/Info.plist",
        comment: String,
        optional: Bool = false
    ) {
        self.bundleName = bundleName
        self.executablePath = executablePath
        self.plistPath = plistPath
        self.comment = comment
        self.optional = optional
    }
}

public struct BootKCPayloadDigest: Codable, Equatable, Sendable {
    public let artifactName: String
    public let expectedSHA256: String
    public let actualSHA256: String

    public init(artifactName: String, expectedSHA256: String, actualSHA256: String) {
        self.artifactName = artifactName
        self.expectedSHA256 = expectedSHA256
        self.actualSHA256 = actualSHA256
    }
}

public struct BootKCESPRecoveryState: Codable, Equatable, Sendable {
    public let recoverEFIPresent: Bool
    public let dualSlotRollbackBackupPresent: Bool
    public let rollbackSlotPath: String

    public init(
        recoverEFIPresent: Bool,
        dualSlotRollbackBackupPresent: Bool,
        rollbackSlotPath: String = "EFI/OC/.garnet-prev"
    ) {
        self.recoverEFIPresent = recoverEFIPresent
        self.dualSlotRollbackBackupPresent = dualSlotRollbackBackupPresent
        self.rollbackSlotPath = rollbackSlotPath
    }
}

public enum BootKCMigrationStepKind: String, Codable, Equatable, Sendable {
    case preflightVerify = "preflight-verify"
    case verifyRollbackSlot = "verify-rollback-slot"
    case purgeLegacyAuxKC = "purge-legacy-auxkc"
    case stageBootKCKexts = "stage-bootkc-kexts"
    case patchOpenCoreConfig = "patch-opencore-config"
    case tightenSip = "tighten-sip"
}

public struct BootKCMigrationStep: Codable, Equatable, Sendable {
    public let kind: BootKCMigrationStepKind
    public let summary: String
    public let targetPaths: [String]
    public let mutatesSystem: Bool

    public init(
        kind: BootKCMigrationStepKind,
        summary: String,
        targetPaths: [String] = [],
        mutatesSystem: Bool
    ) {
        self.kind = kind
        self.summary = summary
        self.targetPaths = targetPaths
        self.mutatesSystem = mutatesSystem
    }
}

public struct BootArgScrubResult: Codable, Equatable, Sendable {
    public let before: String
    public let after: String
    public let removed: [String]
    public let preserved: [String]

    public init(before: String, after: String, removed: [String], preserved: [String]) {
        self.before = before
        self.after = after
        self.removed = removed
        self.preserved = preserved
    }
}

public struct BootKCConfigDiffEntry: Codable, Equatable, Sendable {
    public let section: String
    public let keyPath: String
    public let before: String
    public let after: String

    public init(section: String, keyPath: String, before: String, after: String) {
        self.section = section
        self.keyPath = keyPath
        self.before = before
        self.after = after
    }
}

public struct BootKCOpenCorePatchResult: Equatable, Sendable {
    public let patchedPlistData: Data
    public let kernelAddOrder: [String]
    public let uefiDrivers: [String]
    public let bootArgs: BootArgScrubResult
    public let csrBeforeHex: String?
    public let csrAfterHex: String
    public let diffs: [BootKCConfigDiffEntry]

    public init(
        patchedPlistData: Data,
        kernelAddOrder: [String],
        uefiDrivers: [String],
        bootArgs: BootArgScrubResult,
        csrBeforeHex: String?,
        csrAfterHex: String,
        diffs: [BootKCConfigDiffEntry]
    ) {
        self.patchedPlistData = patchedPlistData
        self.kernelAddOrder = kernelAddOrder
        self.uefiDrivers = uefiDrivers
        self.bootArgs = bootArgs
        self.csrBeforeHex = csrBeforeHex
        self.csrAfterHex = csrAfterHex
        self.diffs = diffs
    }
}

public struct BootKCMigrationInput: Equatable, Sendable {
    public let darwinMajor: Int
    public let currentCSRConfig: UInt32
    public let payloadDigests: [BootKCPayloadDigest]
    public let includeOptionalAudioKext: Bool
    public let espRecovery: BootKCESPRecoveryState
    public let legacyAuxKCExtensionPaths: [String]
    public let staleAuxKCPresent: Bool
    public let openCoreConfigData: Data
    public let dryRun: Bool

    public init(
        darwinMajor: Int,
        currentCSRConfig: UInt32 = OpenCoreValidator.requiredCSRMask,
        payloadDigests: [BootKCPayloadDigest],
        includeOptionalAudioKext: Bool = false,
        espRecovery: BootKCESPRecoveryState,
        legacyAuxKCExtensionPaths: [String] = [
            GarnetPaths.extensionsDir + "/Garnet.kext",
            GarnetPaths.extensionsDir + "/GarnetAccel.kext"
        ],
        staleAuxKCPresent: Bool = true,
        openCoreConfigData: Data,
        dryRun: Bool = true
    ) {
        self.darwinMajor = darwinMajor
        self.currentCSRConfig = currentCSRConfig
        self.payloadDigests = payloadDigests
        self.includeOptionalAudioKext = includeOptionalAudioKext
        self.espRecovery = espRecovery
        self.legacyAuxKCExtensionPaths = legacyAuxKCExtensionPaths
        self.staleAuxKCPresent = staleAuxKCPresent
        self.openCoreConfigData = openCoreConfigData
        self.dryRun = dryRun
    }
}

public struct BootKCMigrationPlan: Equatable, Sendable {
    public let dryRun: Bool
    public let darwinMajor: Int
    public let macOSLabel: String
    public let steps: [BootKCMigrationStep]
    public let verifiedArtifacts: [String]
    public let legacyPathsToPurge: [String]
    public let bootKCKextsToStage: [String]
    public let openCorePatch: BootKCOpenCorePatchResult
    public let diffSummary: [String]

    public init(
        dryRun: Bool,
        darwinMajor: Int,
        macOSLabel: String,
        steps: [BootKCMigrationStep],
        verifiedArtifacts: [String],
        legacyPathsToPurge: [String],
        bootKCKextsToStage: [String],
        openCorePatch: BootKCOpenCorePatchResult,
        diffSummary: [String]
    ) {
        self.dryRun = dryRun
        self.darwinMajor = darwinMajor
        self.macOSLabel = macOSLabel
        self.steps = steps
        self.verifiedArtifacts = verifiedArtifacts
        self.legacyPathsToPurge = legacyPathsToPurge
        self.bootKCKextsToStage = bootKCKextsToStage
        self.openCorePatch = openCorePatch
        self.diffSummary = diffSummary
    }
}

public enum BootKCMigrator {
    public static let supportedDarwinMajors: ClosedRange<Int> = 24...25
    public static let bootKCMinKernel = "24.0.0"
    public static let bootKCMaxKernel = "25.99.99"
    public static let fullSipCSRConfig: UInt32 = 0x00000000
    public static let csrAllowUnrestrictedFSBit: UInt32 = 0x0002
    public static let recoverDriverFilename = OpenCoreValidator.recoverToolFilename

    public static let coreBootKCKexts: [BootKCKextSpec] = [
        BootKCKextSpec(
            bundleName: "GarnetPCIBarCompat.kext",
            executablePath: "Contents/MacOS/GarnetPCIBarCompat",
            comment: "Garnet Full-BAR PCI compatibility (BootKC)"
        ),
        BootKCKextSpec(
            bundleName: "Garnet.kext",
            executablePath: "Contents/MacOS/Garnet",
            comment: "Garnet RDNA 4 core driver (BootKC)"
        ),
        BootKCKextSpec(
            bundleName: "GarnetAccel.kext",
            executablePath: "Contents/MacOS/GarnetAccel",
            comment: "Garnet acceleration trampoline (BootKC)"
        )
    ]

    public static let optionalAudioKext = BootKCKextSpec(
        bundleName: "GarnetAudio.kext",
        executablePath: "Contents/MacOS/GarnetAudio",
        comment: "Garnet display audio support (BootKC optional)",
        optional: true
    )

    public static func activeBootKCKexts(includeOptionalAudioKext: Bool) -> [BootKCKextSpec] {
        includeOptionalAudioKext ? coreBootKCKexts + [optionalAudioKext] : coreBootKCKexts
    }

    public static func parseDarwinMajor(from kernelRelease: String) throws -> Int {
        let parts = kernelRelease
            .trimmingCharacters(in: .whitespacesAndNewlines)
            .split(separator: ".", omittingEmptySubsequences: false)
        guard !parts.isEmpty,
              let major = Int(parts[0]),
              major > 0,
              parts.allSatisfy({ !$0.isEmpty && $0.utf8.allSatisfy { $0 >= 48 && $0 <= 57 } }) else {
            throw BootKCMigrationError.invalidDarwinRelease(kernelRelease)
        }
        return major
    }

    public static func validateDarwinMajor(_ major: Int) throws -> String {
        switch major {
        case 24: return "macOS 15 Sequoia"
        case 25: return "macOS 26 Tahoe"
        default: throw BootKCMigrationError.unsupportedDarwinVersion(major)
        }
    }

    public static func verifyPayloadBundle(
        digests: [BootKCPayloadDigest],
        includeOptionalAudioKext: Bool = false
    ) throws -> [String] {
        var verifiedByName: [String: String] = [:]
        for item in digests {
            guard verifiedByName[item.artifactName] == nil else {
                throw BootKCMigrationError.duplicatePayloadArtifact(item.artifactName)
            }
            let expected = item.expectedSHA256.lowercased()
            let actual = item.actualSHA256.lowercased()
            guard isValidSHA256Hex(expected) else {
                throw BootKCMigrationError.invalidDigestFormat(artifact: item.artifactName, value: item.expectedSHA256)
            }
            guard isValidSHA256Hex(actual) else {
                throw BootKCMigrationError.invalidDigestFormat(artifact: item.artifactName, value: item.actualSHA256)
            }
            guard expected == actual else {
                throw BootKCMigrationError.payloadDigestMismatch(artifact: item.artifactName, expected: expected, actual: actual)
            }
            verifiedByName[item.artifactName] = actual
        }

        try verifyRequiredKextCoverage(verifiedArtifacts: Array(verifiedByName.keys), includeOptionalAudioKext: includeOptionalAudioKext)
        return verifiedByName.keys.sorted()
    }

    public static func verifyPayloadDirectory(
        _ payloadURL: URL,
        sumsText: String? = nil,
        includeOptionalAudioKext: Bool = false
    ) throws -> [String] {
        let report: SHA256VerificationReport
        do {
            report = try ChannelReleaseManager.verifySHA256Sums(in: payloadURL, sumsText: sumsText)
        } catch {
            throw BootKCMigrationError.payloadVerificationFailed("\(error)")
        }
        try verifyRequiredKextCoverage(verifiedArtifacts: report.verifiedFiles, includeOptionalAudioKext: includeOptionalAudioKext)
        return report.verifiedFiles
    }

    public static func validateStepOrder(_ steps: [BootKCMigrationStep]) throws {
        try validateStepOrder(kinds: steps.map(\.kind))
    }

    public static func validateStepOrder(kinds: [BootKCMigrationStepKind]) throws {
        guard !kinds.isEmpty else {
            throw BootKCMigrationError.invalidStepOrder("Migration plan must not be empty")
        }
        guard let preflightIdx = kinds.firstIndex(of: .preflightVerify) else {
            throw BootKCMigrationError.invalidStepOrder("Missing preflight verification step")
        }
        guard let rollbackIdx = kinds.firstIndex(of: .verifyRollbackSlot) else {
            throw BootKCMigrationError.invalidStepOrder("Missing GarnetRecover.efi rollback-slot verification step")
        }

        let mutatingKinds: Set<BootKCMigrationStepKind> = [
            .purgeLegacyAuxKC, .stageBootKCKexts, .patchOpenCoreConfig, .tightenSip
        ]
        if let firstMutatingIdx = kinds.firstIndex(where: { mutatingKinds.contains($0) }) {
            guard preflightIdx < firstMutatingIdx else {
                throw BootKCMigrationError.invalidStepOrder("Preflight verification must precede all mutating steps")
            }
            guard rollbackIdx < firstMutatingIdx else {
                throw BootKCMigrationError.invalidStepOrder("Rollback-slot verification must precede all mutating steps")
            }
        }

        // SF_RESTRICTED prevents deleting /Library/Extensions/Garnet*.kext once Full SIP (0x00000000) is active.
        if let firstTightenIdx = kinds.firstIndex(of: .tightenSip) {
            guard let lastPurgeIdx = kinds.lastIndex(of: .purgeLegacyAuxKC) else {
                throw BootKCMigrationError.invalidStepOrder("tightenSip requires purgeLegacyAuxKC first to avoid SF_RESTRICTED lockout")
            }
            guard lastPurgeIdx < firstTightenIdx else {
                throw BootKCMigrationError.invalidStepOrder("purgeLegacyAuxKC must strictly precede tightenSip to avoid SF_RESTRICTED lockout")
            }
        }
    }

    public static func scrubBootArgs(_ existing: String) -> BootArgScrubResult {
        var removed: [String] = []
        var preserved: [String] = []
        for raw in existing.split(whereSeparator: { $0.isWhitespace }) {
            let token = String(raw)
            if isLegacyBootArgToScrub(token) {
                removed.append(token)
            } else {
                preserved.append(token)
            }
        }
        return BootArgScrubResult(
            before: existing,
            after: preserved.joined(separator: " "),
            removed: removed,
            preserved: preserved
        )
    }

    public static func patchOpenCoreConfig(
        _ rawPlistData: Data,
        includeOptionalAudioKext: Bool = false
    ) throws -> BootKCOpenCorePatchResult {
        let obj: Any
        do {
            obj = try PropertyListSerialization.propertyList(from: rawPlistData, options: [], format: nil)
        } catch {
            throw BootKCMigrationError.invalidOpenCorePlist("Failed to decode plist: \(error)")
        }
        guard var root = obj as? [String: Any] else {
            throw BootKCMigrationError.invalidOpenCorePlist("Root plist object must be a dictionary")
        }

        var diffs: [BootKCConfigDiffEntry] = []

        var kernel = (root["Kernel"] as? [String: Any]) ?? [:]
        var kernelAdd = (kernel["Add"] as? [[String: Any]]) ?? []
        let beforeKernelOrder = kernelAdd.compactMap { $0["BundlePath"] as? String }
        let managedNames = Set((coreBootKCKexts + [optionalAudioKext]).map(\.bundleName))
        kernelAdd.removeAll { entry in
            managedNames.contains((((entry["BundlePath"] as? String) ?? "") as NSString).lastPathComponent)
        }
        for spec in activeBootKCKexts(includeOptionalAudioKext: includeOptionalAudioKext) {
            kernelAdd.append([
                "Arch": "x86_64",
                "BundlePath": spec.bundleName,
                "Comment": spec.comment,
                "Enabled": true,
                "ExecutablePath": spec.executablePath,
                "MaxKernel": bootKCMaxKernel,
                "MinKernel": bootKCMinKernel,
                "PlistPath": spec.plistPath
            ])
        }
        kernel["Add"] = kernelAdd
        root["Kernel"] = kernel
        let afterKernelOrder = kernelAdd.compactMap { $0["BundlePath"] as? String }
        if beforeKernelOrder != afterKernelOrder {
            diffs.append(BootKCConfigDiffEntry(
                section: "Kernel",
                keyPath: "Kernel.Add",
                before: beforeKernelOrder.joined(separator: " -> "),
                after: afterKernelOrder.joined(separator: " -> ")
            ))
        }

        var uefi = (root["UEFI"] as? [String: Any]) ?? [:]
        var driverDicts: [[String: Any]]
        if let existing = uefi["Drivers"] as? [[String: Any]] {
            driverDicts = existing
        } else if let legacyNames = uefi["Drivers"] as? [String] {
            driverDicts = legacyNames.map { name -> [String: Any] in
                ["Arguments": "", "Comment": "", "Enabled": true, "LoadEarly": false, "Path": name]
            }
        } else {
            driverDicts = []
        }
        let beforeDrivers = driverDicts.compactMap { $0["Path"] as? String }
        let recoverEntry: [String: Any] = [
            "Arguments": "",
            "Comment": "Garnet dual-slot rollback recovery driver",
            "Enabled": true,
            "LoadEarly": false,
            "Path": recoverDriverFilename
        ]
        var updatedRecover = false
        for idx in driverDicts.indices where (((driverDicts[idx]["Path"] as? String) ?? "") as NSString).lastPathComponent == recoverDriverFilename {
            if !updatedRecover {
                driverDicts[idx] = recoverEntry
                updatedRecover = true
            } else {
                driverDicts[idx]["Enabled"] = false
            }
        }
        if !updatedRecover {
            driverDicts.append(recoverEntry)
        }
        uefi["Drivers"] = driverDicts
        root["UEFI"] = uefi
        let afterDrivers = driverDicts
            .filter { ($0["Enabled"] as? Bool) ?? true }
            .compactMap { $0["Path"] as? String }
        if beforeDrivers != afterDrivers {
            diffs.append(BootKCConfigDiffEntry(
                section: "UEFI",
                keyPath: "UEFI.Drivers",
                before: beforeDrivers.joined(separator: ", "),
                after: afterDrivers.joined(separator: ", ")
            ))
        }

        let bootGUID = OpenCoreValidator.nvramBootGUID
        var nvram = (root["NVRAM"] as? [String: Any]) ?? [:]
        var nvramAdd = (nvram["Add"] as? [String: Any]) ?? [:]
        var bootDict = (nvramAdd[bootGUID] as? [String: Any]) ?? [:]

        let csrBeforeHex = (bootDict["csr-active-config"] as? Data).map { hexString(from: $0) }
        let csrAfterData = Data([0x00, 0x00, 0x00, 0x00])
        let csrAfterHex = hexString(from: csrAfterData)
        bootDict["csr-active-config"] = csrAfterData
        if csrBeforeHex != csrAfterHex {
            diffs.append(BootKCConfigDiffEntry(
                section: "NVRAM",
                keyPath: "NVRAM.Add.\(bootGUID).csr-active-config",
                before: csrBeforeHex ?? "<unset>",
                after: csrAfterHex
            ))
        }

        let scrubbed = scrubBootArgs((bootDict["boot-args"] as? String) ?? "")
        bootDict["boot-args"] = scrubbed.after
        if scrubbed.before != scrubbed.after {
            diffs.append(BootKCConfigDiffEntry(
                section: "NVRAM",
                keyPath: "NVRAM.Add.\(bootGUID).boot-args",
                before: scrubbed.before,
                after: scrubbed.after
            ))
        }

        nvramAdd[bootGUID] = bootDict
        nvram["Add"] = nvramAdd
        var nvramDelete = (nvram["Delete"] as? [String: Any]) ?? [:]
        var deleteKeys = (nvramDelete[bootGUID] as? [String]) ?? []
        for key in ["boot-args", "csr-active-config"] where !deleteKeys.contains(key) {
            deleteKeys.append(key)
        }
        nvramDelete[bootGUID] = deleteKeys
        nvram["Delete"] = nvramDelete
        root["NVRAM"] = nvram

        let patchedData: Data
        do {
            patchedData = try PropertyListSerialization.data(fromPropertyList: root, format: .xml, options: 0)
        } catch {
            throw BootKCMigrationError.invalidOpenCorePlist("Failed to encode patched plist: \(error)")
        }

        return BootKCOpenCorePatchResult(
            patchedPlistData: patchedData,
            kernelAddOrder: afterKernelOrder,
            uefiDrivers: afterDrivers,
            bootArgs: scrubbed,
            csrBeforeHex: csrBeforeHex,
            csrAfterHex: csrAfterHex,
            diffs: diffs
        )
    }

    public static func planMigration(_ input: BootKCMigrationInput) throws -> BootKCMigrationPlan {
        let macOSLabel = try validateDarwinMajor(input.darwinMajor)
        let verifiedArtifacts = try verifyPayloadBundle(
            digests: input.payloadDigests,
            includeOptionalAudioKext: input.includeOptionalAudioKext
        )
        guard input.espRecovery.recoverEFIPresent else {
            throw BootKCMigrationError.missingRecoverEFI
        }
        guard input.espRecovery.dualSlotRollbackBackupPresent else {
            throw BootKCMigrationError.missingDualSlotRollbackBackup
        }

        let legacyPaths = input.legacyAuxKCExtensionPaths
            .map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }
            .filter { !$0.isEmpty }
        if !legacyPaths.isEmpty && (input.currentCSRConfig & csrAllowUnrestrictedFSBit) == 0 {
            throw BootKCMigrationError.sfRestrictedBlocksLegacyPurge(
                currentCSRHex: String(format: "%08x", input.currentCSRConfig),
                legacyPaths: legacyPaths
            )
        }

        let openCorePatch = try patchOpenCoreConfig(
            input.openCoreConfigData,
            includeOptionalAudioKext: input.includeOptionalAudioKext
        )
        let purgeTargets = input.staleAuxKCPresent ? legacyPaths + [GarnetPaths.auxKCPath] : legacyPaths
        let kextsToStage = activeBootKCKexts(includeOptionalAudioKext: input.includeOptionalAudioKext)
            .map { "EFI/OC/Kexts/\($0.bundleName)" }

        let steps: [BootKCMigrationStep] = [
            BootKCMigrationStep(
                kind: .preflightVerify,
                summary: "Verify Darwin \(input.darwinMajor) (\(macOSLabel)) and SHA-256 digests for \(verifiedArtifacts.count) BootKC artifacts",
                targetPaths: verifiedArtifacts,
                mutatesSystem: false
            ),
            BootKCMigrationStep(
                kind: .verifyRollbackSlot,
                summary: "Verify GarnetRecover.efi and dual-slot rollback backup at \(input.espRecovery.rollbackSlotPath)",
                targetPaths: [input.espRecovery.rollbackSlotPath, recoverDriverFilename],
                mutatesSystem: false
            ),
            BootKCMigrationStep(
                kind: .purgeLegacyAuxKC,
                summary: "Purge legacy /Library/Extensions Garnet kexts and stale AuxKC state before SIP tightening",
                targetPaths: purgeTargets,
                mutatesSystem: !purgeTargets.isEmpty
            ),
            BootKCMigrationStep(
                kind: .stageBootKCKexts,
                summary: "Stage Pure BootKC 3+1 kext set onto EFI/OC/Kexts/",
                targetPaths: kextsToStage,
                mutatesSystem: true
            ),
            BootKCMigrationStep(
                kind: .patchOpenCoreConfig,
                summary: "Patch OpenCore Kernel.Add, UEFI.Drivers, and NVRAM boot-args",
                targetPaths: ["EFI/OC/config.plist"],
                mutatesSystem: true
            ),
            BootKCMigrationStep(
                kind: .tightenSip,
                summary: "Set csr-active-config to 00000000 (Full SIP) and remove legacy amfi/aux boot-args",
                targetPaths: ["EFI/OC/config.plist"],
                mutatesSystem: true
            )
        ]
        try validateStepOrder(steps)

        var summary = openCorePatch.diffs.map { "\($0.keyPath): [\($0.before)] -> [\($0.after)]" }
        if !purgeTargets.isEmpty {
            summary.insert("Purge before SIP tightening: \(purgeTargets.joined(separator: ", "))", at: 0)
        }

        return BootKCMigrationPlan(
            dryRun: input.dryRun,
            darwinMajor: input.darwinMajor,
            macOSLabel: macOSLabel,
            steps: steps,
            verifiedArtifacts: verifiedArtifacts,
            legacyPathsToPurge: purgeTargets,
            bootKCKextsToStage: kextsToStage,
            openCorePatch: openCorePatch,
            diffSummary: summary
        )
    }

    public static func sha256Hex(of data: Data) -> String {
        SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
    }

    private static func verifyRequiredKextCoverage(verifiedArtifacts: [String], includeOptionalAudioKext: Bool) throws {
        let artifactSet = Set(verifiedArtifacts)
        for spec in activeBootKCKexts(includeOptionalAudioKext: includeOptionalAudioKext) {
            let present = artifactSet.contains(spec.bundleName)
                || verifiedArtifacts.contains(where: { $0.hasPrefix(spec.bundleName + "/") })
            guard present else {
                throw BootKCMigrationError.missingRequiredKext(spec.bundleName)
            }
        }
    }

    private static func isLegacyBootArgToScrub(_ token: String) -> Bool {
        let lower = token.lowercased()
        if lower == "amfi=0x80" || lower.hasPrefix("amfi=") || lower == "amfi_get_out_of_my_way=1" {
            return true
        }
        return lower == "garnet-aux"
            || lower.hasPrefix("garnet-aux=")
            || lower.hasPrefix("garnet-aux-")
            || lower.hasPrefix("garnet-auxkc")
    }

    private static func isValidSHA256Hex(_ hex: String) -> Bool {
        hex.utf8.count == 64 && hex.utf8.allSatisfy { ($0 >= 48 && $0 <= 57) || ($0 >= 97 && $0 <= 102) }
    }

    private static func hexString(from data: Data) -> String {
        data.map { String(format: "%02x", $0) }.joined()
    }
}
