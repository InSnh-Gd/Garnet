import Foundation
import CryptoKit
#if canImport(GarnetCore)
import GarnetCore
#endif

private func makeLegacyAuxKCPlistData(
    bootArgs: String = "-v keepsyms=1 alcid=11 amfi=0x80 garnet-aux=0 garnet-auxkc=1 garnet-pat-wc=1",
    csrBytes: [UInt8] = [0x03, 0x00, 0x00, 0x00]
) throws -> Data {
    let kernelAdd: [[String: Any]] = [
        [
            "Arch": "x86_64",
            "BundlePath": "Lilu.kext",
            "Enabled": true,
            "ExecutablePath": "Contents/MacOS/Lilu",
            "MaxKernel": "",
            "MinKernel": "",
            "PlistPath": "Contents/Info.plist"
        ],
        [
            "Arch": "x86_64",
            "BundlePath": "VirtualSMC.kext",
            "Enabled": true,
            "ExecutablePath": "Contents/MacOS/VirtualSMC",
            "MaxKernel": "",
            "MinKernel": "",
            "PlistPath": "Contents/Info.plist"
        ],
        [
            "Arch": "x86_64",
            "BundlePath": "GarnetAccel.kext",
            "Enabled": true,
            "ExecutablePath": "Contents/MacOS/GarnetAccel",
            "MaxKernel": "25.99.99",
            "MinKernel": "25.0.0",
            "PlistPath": "Contents/Info.plist"
        ]
    ]
    let drivers: [[String: Any]] = [
        [
            "Arguments": "",
            "Comment": "OpenRuntime",
            "Enabled": true,
            "LoadEarly": false,
            "Path": "OpenRuntime.efi"
        ]
    ]
    let bootDict: [String: Any] = [
        "boot-args": bootArgs,
        "csr-active-config": Data(csrBytes)
    ]
    let nvramDict: [String: Any] = [
        "Add": [OpenCoreValidator.nvramBootGUID: bootDict],
        "Delete": [OpenCoreValidator.nvramBootGUID: ["boot-args"]]
    ]
    let root: [String: Any] = [
        "Kernel": ["Add": kernelAdd],
        "UEFI": ["Drivers": drivers],
        "NVRAM": nvramDict
    ]
    return try PropertyListSerialization.data(fromPropertyList: root, format: .xml, options: 0)
}

private func makeValidBootKCDigests(includeAudio: Bool = false) -> [BootKCPayloadDigest] {
    let h1 = BootKCMigrator.sha256Hex(of: Data("pcibarcompat-bin".utf8))
    let h2 = BootKCMigrator.sha256Hex(of: Data("garnet-core-bin".utf8))
    let h3 = BootKCMigrator.sha256Hex(of: Data("garnet-accel-bin".utf8))
    var digests = [
        BootKCPayloadDigest(artifactName: "GarnetPCIBarCompat.kext", expectedSHA256: h1, actualSHA256: h1),
        BootKCPayloadDigest(artifactName: "Garnet.kext", expectedSHA256: h2, actualSHA256: h2),
        BootKCPayloadDigest(artifactName: "GarnetAccel.kext", expectedSHA256: h3, actualSHA256: h3)
    ]
    if includeAudio {
        let h4 = BootKCMigrator.sha256Hex(of: Data("garnet-audio-bin".utf8))
        digests.append(BootKCPayloadDigest(artifactName: "GarnetAudio.kext", expectedSHA256: h4, actualSHA256: h4))
    }
    return digests
}

func runBootKCMigratorTests(tempRoot: URL, check: (String, Bool) -> Void) throws {
    let fm = FileManager.default
    let workDir = tempRoot.appendingPathComponent("bootkc-migrator")
    try fm.createDirectory(at: workDir, withIntermediateDirectories: true)

    // 1. Darwin major version gating (24 and 25 accepted; 23, 26, and malformed rejected).
    let d24 = try? BootKCMigrator.validateDarwinMajor(24)
    let d25 = try? BootKCMigrator.validateDarwinMajor(25)
    let parsed24 = try? BootKCMigrator.parseDarwinMajor(from: "24.6.0")
    let parsed25 = try? BootKCMigrator.parseDarwinMajor(from: "25.1.0")
    check("BootKCMigrator accepts Darwin 24 (macOS 15) and Darwin 25 (macOS 26)",
          d24 == "macOS 15 Sequoia" && d25 == "macOS 26 Tahoe" && parsed24 == 24 && parsed25 == 25)

    var rejected23 = false
    do { _ = try BootKCMigrator.validateDarwinMajor(23) }
    catch BootKCMigrationError.unsupportedDarwinVersion(23) { rejected23 = true }
    var rejected26 = false
    do { _ = try BootKCMigrator.validateDarwinMajor(26) }
    catch BootKCMigrationError.unsupportedDarwinVersion(26) { rejected26 = true }
    var rejectedBadRelease = false
    do { _ = try BootKCMigrator.parseDarwinMajor(from: "24.beta.0") }
    catch BootKCMigrationError.invalidDarwinRelease(_) { rejectedBadRelease = true }
    check("BootKCMigrator rejects Darwin 23, Darwin 26, and malformed release strings",
          rejected23 && rejected26 && rejectedBadRelease)

    // 2. SF_RESTRICTED step-ordering invariant (tightenSip must never precede purgeLegacyAuxKC).
    var validOrderPassed = false
    do {
        try BootKCMigrator.validateStepOrder(kinds: [
            .preflightVerify, .verifyRollbackSlot, .purgeLegacyAuxKC,
            .stageBootKCKexts, .patchOpenCoreConfig, .tightenSip
        ])
        validOrderPassed = true
    } catch {
        validOrderPassed = false
    }

    var rejectedTightenBeforePurge = false
    do {
        try BootKCMigrator.validateStepOrder(kinds: [
            .preflightVerify, .verifyRollbackSlot, .tightenSip,
            .purgeLegacyAuxKC, .stageBootKCKexts, .patchOpenCoreConfig
        ])
    } catch BootKCMigrationError.invalidStepOrder(_) {
        rejectedTightenBeforePurge = true
    }

    var rejectedTightenWithoutPurge = false
    do {
        try BootKCMigrator.validateStepOrder(kinds: [
            .preflightVerify, .verifyRollbackSlot, .stageBootKCKexts, .patchOpenCoreConfig, .tightenSip
        ])
    } catch BootKCMigrationError.invalidStepOrder(_) {
        rejectedTightenWithoutPurge = true
    }

    var rejectedMutateBeforeRollback = false
    do {
        try BootKCMigrator.validateStepOrder(kinds: [
            .preflightVerify, .purgeLegacyAuxKC, .verifyRollbackSlot, .tightenSip
        ])
    } catch BootKCMigrationError.invalidStepOrder(_) {
        rejectedMutateBeforeRollback = true
    }
    check("BootKCMigrator enforces SF_RESTRICTED step ordering and pre-mutation rollback checks",
          validOrderPassed && rejectedTightenBeforePurge && rejectedTightenWithoutPurge && rejectedMutateBeforeRollback)

    // 3. OpenCore config.plist boot-arg scrubbing and pure plist patching.
    let scrubbed = BootKCMigrator.scrubBootArgs("-v alcid=11 amfi=0x80 garnet-aux=0 garnet-pat-wc=1 garnet-auxkc=1 keepsyms=1")
    check("BootKCMigrator scrubs amfi=0x80 and garnet-aux* while keeping alcid=11 and garnet-pat-wc=1",
          scrubbed.after == "-v alcid=11 garnet-pat-wc=1 keepsyms=1"
          && scrubbed.removed == ["amfi=0x80", "garnet-aux=0", "garnet-auxkc=1"]
          && scrubbed.preserved == ["-v", "alcid=11", "garnet-pat-wc=1", "keepsyms=1"])

    let legacyPlist = try makeLegacyAuxKCPlistData()
    let patch3 = try BootKCMigrator.patchOpenCoreConfig(legacyPlist, includeOptionalAudioKext: false)
    let patch3Plus1 = try BootKCMigrator.patchOpenCoreConfig(legacyPlist, includeOptionalAudioKext: true)

    let decodedObj = try PropertyListSerialization.propertyList(from: patch3.patchedPlistData, options: [], format: nil)
    let decodedRoot = decodedObj as? [String: Any]
    let kernelAdd = ((decodedRoot?["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []
    let garnetEntries = kernelAdd.filter {
        let bp = ($0["BundlePath"] as? String) ?? ""
        return bp.hasPrefix("Garnet")
    }
    let kernelBoundsOK = garnetEntries.count == 3 && garnetEntries.allSatisfy {
        ($0["MinKernel"] as? String) == "24.0.0"
        && ($0["MaxKernel"] as? String) == "25.99.99"
        && ($0["Enabled"] as? Bool) == true
    }
    let nvramDict = decodedRoot?["NVRAM"] as? [String: Any]
    let nvramAddBoot = (nvramDict?["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any]
    let nvramDelBoot = ((nvramDict?["Delete"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String]) ?? []
    let csrData = nvramAddBoot?["csr-active-config"] as? Data

    check("OpenCore pure patch enforces BootKC 3+1 order, Darwin 24..25 bounds, UEFI GarnetRecover.efi, and Full SIP 00000000",
          patch3.kernelAddOrder == ["Lilu.kext", "VirtualSMC.kext", "GarnetPCIBarCompat.kext", "Garnet.kext", "GarnetAccel.kext"]
          && patch3Plus1.kernelAddOrder == ["Lilu.kext", "VirtualSMC.kext", "GarnetPCIBarCompat.kext", "Garnet.kext", "GarnetAccel.kext", "GarnetAudio.kext"]
          && kernelBoundsOK
          && patch3.uefiDrivers == ["OpenRuntime.efi", "GarnetRecover.efi"]
          && patch3.csrBeforeHex == "03000000"
          && patch3.csrAfterHex == "00000000"
          && csrData == Data([0x00, 0x00, 0x00, 0x00])
          && (nvramAddBoot?["boot-args"] as? String) == "-v keepsyms=1 alcid=11 garnet-pat-wc=1"
          && nvramDelBoot.contains("boot-args")
          && nvramDelBoot.contains("csr-active-config")
          && !patch3.diffs.isEmpty)

    // 4. Preflight fail-closed checks: payload SHA-256 mismatch, missing kext, missing ESP rollback, SF_RESTRICTED lock.
    var badDigests = makeValidBootKCDigests()
    badDigests[1] = BootKCPayloadDigest(
        artifactName: "Garnet.kext",
        expectedSHA256: badDigests[1].expectedSHA256,
        actualSHA256: String(repeating: "f", count: 64)
    )
    var rejectedHashMismatch = false
    do { _ = try BootKCMigrator.verifyPayloadBundle(digests: badDigests) }
    catch BootKCMigrationError.payloadDigestMismatch(artifact: "Garnet.kext", expected: _, actual: _) {
        rejectedHashMismatch = true
    }

    var rejectedMissingAudio = false
    do { _ = try BootKCMigrator.verifyPayloadBundle(digests: makeValidBootKCDigests(includeAudio: false), includeOptionalAudioKext: true) }
    catch BootKCMigrationError.missingRequiredKext("GarnetAudio.kext") {
        rejectedMissingAudio = true
    }

    var rejectedMissingRecover = false
    do {
        _ = try BootKCMigrator.planMigration(BootKCMigrationInput(
            darwinMajor: 25,
            payloadDigests: makeValidBootKCDigests(),
            espRecovery: BootKCESPRecoveryState(recoverEFIPresent: false, dualSlotRollbackBackupPresent: true),
            openCoreConfigData: legacyPlist
        ))
    } catch BootKCMigrationError.missingRecoverEFI {
        rejectedMissingRecover = true
    }

    var rejectedMissingSlot = false
    do {
        _ = try BootKCMigrator.planMigration(BootKCMigrationInput(
            darwinMajor: 25,
            payloadDigests: makeValidBootKCDigests(),
            espRecovery: BootKCESPRecoveryState(recoverEFIPresent: true, dualSlotRollbackBackupPresent: false),
            openCoreConfigData: legacyPlist
        ))
    } catch BootKCMigrationError.missingDualSlotRollbackBackup {
        rejectedMissingSlot = true
    }

    var rejectedLockedSip = false
    do {
        _ = try BootKCMigrator.planMigration(BootKCMigrationInput(
            darwinMajor: 24,
            currentCSRConfig: 0x00000000,
            payloadDigests: makeValidBootKCDigests(),
            espRecovery: BootKCESPRecoveryState(recoverEFIPresent: true, dualSlotRollbackBackupPresent: true),
            openCoreConfigData: legacyPlist
        ))
    } catch BootKCMigrationError.sfRestrictedBlocksLegacyPurge(_, _) {
        rejectedLockedSip = true
    }
    check("BootKCMigrator fails closed on digest mismatch, missing kext, missing ESP rollback backup, or already-locked SIP with legacy kexts",
          rejectedHashMismatch && rejectedMissingAudio && rejectedMissingRecover && rejectedMissingSlot && rejectedLockedSip)

    // 5. Full dry-run migration plan succeeds for Darwin 24 & 25 and guarantees purge before SIP tighten.
    let plan24 = try BootKCMigrator.planMigration(BootKCMigrationInput(
        darwinMajor: 24,
        currentCSRConfig: 0x0003,
        payloadDigests: makeValidBootKCDigests(includeAudio: true),
        includeOptionalAudioKext: true,
        espRecovery: BootKCESPRecoveryState(recoverEFIPresent: true, dualSlotRollbackBackupPresent: true),
        openCoreConfigData: legacyPlist,
        dryRun: true
    ))
    let purgeIdx = plan24.steps.firstIndex(where: { $0.kind == .purgeLegacyAuxKC }) ?? -1
    let tightenIdx = plan24.steps.firstIndex(where: { $0.kind == .tightenSip }) ?? -1
    check("BootKCMigrator dry-run plan orders purgeLegacyAuxKC strictly before tightenSip and produces diff summary",
          plan24.dryRun
          && plan24.darwinMajor == 24
          && plan24.macOSLabel == "macOS 15 Sequoia"
          && purgeIdx >= 0 && tightenIdx > purgeIdx
          && plan24.bootKCKextsToStage.count == 4
          && plan24.legacyPathsToPurge.contains(GarnetPaths.auxKCPath)
          && !plan24.diffSummary.isEmpty)

    // 6. Filesystem BootKC payload directory verification honors SHA256SUMS and 3+1 kext coverage.
    let payloadDir = workDir.appendingPathComponent("payload")
    for rel in [
        "GarnetPCIBarCompat.kext/Contents/MacOS/GarnetPCIBarCompat",
        "Garnet.kext/Contents/MacOS/Garnet",
        "GarnetAccel.kext/Contents/MacOS/GarnetAccel"
    ] {
        let fURL = payloadDir.appendingPathComponent(rel)
        try fm.createDirectory(at: fURL.deletingLastPathComponent(), withIntermediateDirectories: true)
        try Data("payload-\(rel)".utf8).write(to: fURL)
    }
    let sumsLines = try [
        "GarnetPCIBarCompat.kext/Contents/MacOS/GarnetPCIBarCompat",
        "Garnet.kext/Contents/MacOS/Garnet",
        "GarnetAccel.kext/Contents/MacOS/GarnetAccel"
    ].map { rel -> String in
        let hex = try PayloadVerifier.sha256Hex(fileURL: payloadDir.appendingPathComponent(rel))
        return "\(hex)  ./\(rel)"
    }.joined(separator: "\n") + "\n"
    try Data(sumsLines.utf8).write(to: payloadDir.appendingPathComponent("SHA256SUMS"))
    let dirVerified = try BootKCMigrator.verifyPayloadDirectory(payloadDir)
    check("BootKCMigrator verifyPayloadDirectory verifies on-disk SHA256SUMS and required 3-kext set",
          dirVerified.count == 3)
}
