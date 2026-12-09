import Foundation
import CryptoKit
#if canImport(GarnetCore)
import GarnetCore
#endif

private func makeMigrationFixturePlist(
    bootArgs: String = "-v keepsyms=1 alcid=11 amfi=0x80 garnet-aux=0 garnet-auxkc=1 rdna4-debug=1 rdna4bringup=1 garnet-pat-wc=1 garnet-uabi-gate=0",
    csrBytes: [UInt8] = [0x03, 0x00, 0x00, 0x00],
    includeLilu: Bool = true,
    includeUEFIRecoverBug: Bool = true,
    includeMidSlotGarnetAndTail: Bool = false
) throws -> Data {
    var kernelAdd: [[String: Any]] = []
    if includeLilu {
        kernelAdd.append([
            "Arch": "x86_64",
            "BundlePath": "Lilu.kext",
            "Enabled": true,
            "ExecutablePath": "Contents/MacOS/Lilu",
            "MaxKernel": "",
            "MinKernel": "",
            "PlistPath": "Contents/Info.plist"
        ])
    }
    kernelAdd.append([
        "Arch": "x86_64",
        "BundlePath": "SMCGarnetGPU.kext",
        "Enabled": true,
        "ExecutablePath": "Contents/MacOS/SMCGarnetGPU",
        "MaxKernel": "",
        "MinKernel": "",
        "PlistPath": "Contents/Info.plist"
    ])
    kernelAdd.append([
        "Arch": "x86_64",
        "BundlePath": "VirtualSMC.kext",
        "Enabled": true,
        "ExecutablePath": "Contents/MacOS/VirtualSMC",
        "MaxKernel": "",
        "MinKernel": "",
        "PlistPath": "Contents/Info.plist"
    ])
    kernelAdd.append([
        "Arch": "x86_64",
        "BundlePath": "RDNA4Bringup.kext",
        "Enabled": true,
        "ExecutablePath": "Contents/MacOS/RDNA4Bringup",
        "MaxKernel": "",
        "MinKernel": "",
        "PlistPath": "Contents/Info.plist"
    ])
    if includeMidSlotGarnetAndTail {
        kernelAdd.append([
            "Arch": "x86_64",
            "BundlePath": "GarnetAccel.kext",
            "Enabled": true,
            "ExecutablePath": "Contents/MacOS/GarnetAccel",
            "MaxKernel": "25.99.99",
            "MinKernel": "25.0.0",
            "PlistPath": "Contents/Info.plist"
        ])
        kernelAdd.append([
            "Arch": "x86_64",
            "BundlePath": "AppleALC.kext",
            "Enabled": true,
            "ExecutablePath": "Contents/MacOS/AppleALC",
            "MaxKernel": "",
            "MinKernel": "",
            "PlistPath": "Contents/Info.plist"
        ])
    }

    var drivers: [[String: Any]] = [
        [
            "Arguments": "",
            "Comment": "OpenRuntime",
            "Enabled": true,
            "LoadEarly": false,
            "Path": "OpenRuntime.efi"
        ]
    ]
    if includeUEFIRecoverBug {
        drivers.append([
            "Arguments": "",
            "Comment": "Misplaced recovery driver",
            "Enabled": true,
            "LoadEarly": false,
            "Path": "GarnetRecover.efi"
        ])
    }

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
        "Misc": ["Tools": [[String: Any]]()],
        "UEFI": ["Drivers": drivers],
        "NVRAM": nvramDict
    ]
    return try PropertyListSerialization.data(fromPropertyList: root, format: .xml, options: 0)
}

private func makeValidBootKCDigests(includeHDAU: Bool = false) -> [BootKCPayloadDigest] {
    let h1 = BootKCMigrator.sha256Hex(of: Data("pcibarcompat-bin".utf8))
    let h2 = BootKCMigrator.sha256Hex(of: Data("garnet-core-bin".utf8))
    let h3 = BootKCMigrator.sha256Hex(of: Data("garnet-accel-bin".utf8))
    var digests = [
        BootKCPayloadDigest(artifactName: "GarnetPCIBarCompat.kext", expectedSHA256: h1, actualSHA256: h1),
        BootKCPayloadDigest(artifactName: "Garnet.kext", expectedSHA256: h2, actualSHA256: h2),
        BootKCPayloadDigest(artifactName: "GarnetAccel.kext", expectedSHA256: h3, actualSHA256: h3)
    ]
    if includeHDAU {
        let h4 = BootKCMigrator.sha256Hex(of: Data("garnet-hdau-bin".utf8))
        digests.append(BootKCPayloadDigest(artifactName: "GarnetHDAU.kext", expectedSHA256: h4, actualSHA256: h4))
    }
    return digests
}

func runBootKCMigratorTests(tempRoot: URL, check: (String, Bool) -> Void) throws {
    let fm = FileManager.default
    let workDir = tempRoot.appendingPathComponent("bootkc-migrator")
    try fm.createDirectory(at: workDir, withIntermediateDirectories: true)

    // 1. Darwin major version gating + Darwin 24 UNTESTED / RELEASE-BLOCKING warning.
    let d24 = try? BootKCMigrator.validateDarwinMajor(24)
    let d25 = try? BootKCMigrator.validateDarwinMajor(25)
    let parsed24 = try? BootKCMigrator.parseDarwinMajor(from: "24.6.0")
    let parsed25 = try? BootKCMigrator.parseDarwinMajor(from: "25.1.0")
    let warn24 = BootKCMigrator.darwin24UntestedWarning(for: 24)
    let warn25 = BootKCMigrator.darwin24UntestedWarning(for: 25)
    check("BootKCMigrator accepts Darwin 24/25 and flags Darwin 24 as UNTESTED / RELEASE-BLOCKING",
          d24 == "macOS 15 Sequoia" && d25 == "macOS 26 Tahoe"
          && parsed24 == 24 && parsed25 == 25
          && (warn24?.contains("UNTESTED / RELEASE-BLOCKING") ?? false)
          && warn25 == nil)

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

    // 2. Regression: GarnetRecover.efi goes into Misc.Tools (matching OpenCoreValidator) and disables erroneous UEFI.Drivers entry.
    let fixturePlist = try makeMigrationFixturePlist(includeMidSlotGarnetAndTail: true)
    let patchStage1 = try BootKCMigrator.patchOpenCoreConfig(
        fixturePlist,
        useAMFIAnchor: true,
        includeOptionalHDAUKext: false,
        csrPolicy: .preserveExisting
    )
    let decodedObj = try PropertyListSerialization.propertyList(from: patchStage1.patchedPlistData, options: [], format: nil)
    let decodedRoot = decodedObj as? [String: Any]
    let miscTools = ((decodedRoot?["Misc"] as? [String: Any])?["Tools"] as? [[String: Any]]) ?? []
    let recoverTool = miscTools.first(where: { ($0["Path"] as? String) == OpenCoreValidator.recoverToolFilename })
    let uefiDrivers = ((decodedRoot?["UEFI"] as? [String: Any])?["Drivers"] as? [[String: Any]]) ?? []
    let uefiRecover = uefiDrivers.first(where: { ($0["Path"] as? String) == OpenCoreValidator.recoverToolFilename })
    let uefiDiffRecorded = patchStage1.diffs.contains(where: { $0.keyPath == "UEFI.Drivers" })
    check("BootKCMigrator writes GarnetRecover.efi to Misc.Tools and disables misplaced UEFI.Drivers entry",
          patchStage1.miscTools == [OpenCoreValidator.recoverToolFilename]
          && (recoverTool?["Enabled"] as? Bool) == true
          && (recoverTool?["RealPath"] as? Bool) == true
          && (recoverTool?["TextMode"] as? Bool) == true
          && (recoverTool?["FullNvramAccess"] as? Bool) == true
          && (recoverTool?["Auxiliary"] as? Bool) == false
          && (recoverTool?["Name"] as? String) == OpenCoreValidator.recoverToolDisplayName
          && (uefiRecover?["Enabled"] as? Bool) == false
          && patchStage1.disabledUEFIRecoverDrivers == [OpenCoreValidator.recoverToolFilename]
          && uefiDiffRecorded)

    // 3. Regression: Full ordered Kernel.Add insertion + no GarnetAudio.kext + optional GarnetHDAU.kext + MinKernel=24.0.0.
    let patchWithHDAU = try BootKCMigrator.patchOpenCoreConfig(
        fixturePlist,
        useAMFIAnchor: true,
        includeOptionalHDAUKext: true,
        csrPolicy: .preserveExisting
    )
    let kernelAdd = ((decodedRoot?["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []
    let retiredEntry = kernelAdd.first(where: { ($0["BundlePath"] as? String) == "RDNA4Bringup.kext" })
    let garnetCoreBoundsOK = kernelAdd.filter {
        let bp = ($0["BundlePath"] as? String) ?? ""
        return bp == "GarnetPCIBarCompat.kext" || bp == "Garnet.kext" || bp == "GarnetAccel.kext"
    }.allSatisfy {
        ($0["MinKernel"] as? String) == "24.0.0"
        && ($0["MaxKernel"] as? String) == "25.99.99"
        && ($0["Enabled"] as? Bool) == true
    }
    let noPhantomAudio = !patchStage1.kernelAddOrder.contains("GarnetAudio.kext")
        && !patchWithHDAU.kernelAddOrder.contains("GarnetAudio.kext")
    check("BootKCMigrator inserts ordered Kernel.Add preserving user kexts, disables retired kexts, omits GarnetAudio, supports optional GarnetHDAU, and keeps MinKernel=24.0.0",
          patchStage1.kernelAddOrder == [
              "Lilu.kext", "AMFIAnchor.kext", "GarnetAnchorInjector.kext",
              "VirtualSMC.kext", "SMCGarnetGPU.kext", "RDNA4Bringup.kext",
              "GarnetPCIBarCompat.kext", "Garnet.kext", "GarnetAccel.kext",
              "AppleALC.kext"
          ]
          && patchWithHDAU.kernelAddOrder == [
              "Lilu.kext", "AMFIAnchor.kext", "GarnetAnchorInjector.kext",
              "VirtualSMC.kext", "SMCGarnetGPU.kext", "RDNA4Bringup.kext",
              "GarnetPCIBarCompat.kext", "Garnet.kext", "GarnetHDAU.kext", "GarnetAccel.kext",
              "AppleALC.kext"
          ]
          && (retiredEntry?["Enabled"] as? Bool) == false
          && garnetCoreBoundsOK
          && noPhantomAudio)

    // Fail closed when Lilu.kext is absent in AMFIAnchor mode.
    let noLiluPlist = try makeMigrationFixturePlist(includeLilu: false)
    var rejectedNoLilu = false
    do {
        _ = try BootKCMigrator.patchOpenCoreConfig(noLiluPlist, useAMFIAnchor: true, csrPolicy: .preserveExisting)
    } catch BootKCMigrationError.missingRequiredLiluEntry {
        rejectedNoLilu = true
    }
    check("BootKCMigrator fails closed when Lilu.kext is missing in AMFIAnchor mode", rejectedNoLilu)

    // 4. Regression: Allowlist boot-arg scrubbing removes amfi=0x80, garnet-aux*, legacy rdna4-* and preserves all others.
    let scrubbed = BootKCMigrator.scrubBootArgs(
        "-v alcid=11 amfi=0x80 garnet-aux=0 garnet-auxkc=1 rdna4-debug=1 rdna4bringup=1 garnet-pat-wc=1 garnet-uabi-gate=0 keepsyms=1"
    )
    check("BootKCMigrator allowlist-scrubs amfi/garnet-aux/legacy rdna4 boot-args while preserving all other tokens",
          scrubbed.after == "-v alcid=11 garnet-pat-wc=1 garnet-uabi-gate=0 keepsyms=1"
          && scrubbed.removed == ["amfi=0x80", "garnet-aux=0", "garnet-auxkc=1", "rdna4-debug=1", "rdna4bringup=1"]
          && scrubbed.preserved == ["-v", "alcid=11", "garnet-pat-wc=1", "garnet-uabi-gate=0", "keepsyms=1"])

    // 5. Regression: Three-step state machine never sets csr=0 in Step 1 or Step 2, and enforces strict progression.
    let espReady = BootKCESPRecoveryState(recoverEFIPresent: true, dualSlotRollbackBackupPresent: true)
    let step1Plan = try BootKCMigrator.planStep1StageBootKC(BootKCStep1Input(
        darwinMajor: 24,
        currentCSRConfig: 0x0003,
        payloadDigests: makeValidBootKCDigests(includeHDAU: false),
        useAMFIAnchor: true,
        includeOptionalHDAUKext: false,
        espRecovery: espReady,
        openCoreConfigData: fixturePlist,
        currentState: .notStarted,
        dryRun: true
    ))
    let step1Decoded = try PropertyListSerialization.propertyList(
        from: step1Plan.openCorePatch!.patchedPlistData, options: [], format: nil
    ) as? [String: Any]
    let step1BootDict = ((step1Decoded?["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any]
    let step1CSRData = step1BootDict?["csr-active-config"] as? Data
    check("Step 1 stages BootKC, preserves CSR (never sets 0x00000000), marks legacy pending purge, and requires reboot",
          step1Plan.fromState == .notStarted
          && step1Plan.nextState.state == .bootKCStagedPendingReboot
          && step1Plan.requiresReboot
          && step1Plan.openCorePatch?.csrAfterHex == "03000000"
          && step1CSRData == Data([0x03, 0x00, 0x00, 0x00])
          && !step1Plan.steps.contains(where: { $0.kind == .tightenSip || $0.kind == .purgeLegacyAuxKC })
          && step1Plan.nextState.pendingLegacyPurgePaths.contains(GarnetPaths.auxKCPath)
          && (step1Plan.darwin24UntestedWarning?.contains("UNTESTED / RELEASE-BLOCKING") ?? false))

    // Step 2: verify armed + purge legacy while CSR 0x0002 is still unlocked; never sets csr=0.
    let step2Plan = try BootKCMigrator.planStep2VerifyAndPurgeLegacy(BootKCStep2Input(
        persistedState: step1Plan.nextState,
        currentCSRConfig: 0x0003,
        liveVerification: BootKCLiveVerification(
            bootKCLateBindStatus: "armed",
            accelVerdict: "ARMED",
            garnetTier: "display-only",
            legacyAuxKCPresent: true
        ),
        dryRun: true
    ))
    check("Step 2 verifies armed BootKC, purges legacy AuxKC with 0x0002 unlocked, never tightens SIP, and requires reboot",
          step2Plan.fromState == .bootKCStagedPendingReboot
          && step2Plan.nextState.state == .legacyPurgedPendingReboot
          && step2Plan.requiresReboot
          && step2Plan.openCorePatch == nil
          && step2Plan.steps.contains(where: { $0.kind == .purgeLegacyAuxKC })
          && !step2Plan.steps.contains(where: { $0.kind == .tightenSip })
          && step2Plan.nextState.pendingLegacyPurgePaths.isEmpty)

    // Step 3: only after legacy purged + Garnet,Tier=full + armed, tighten csr to 0x00000000 and scrub boot-args.
    let step3Plan = try BootKCMigrator.planStep3TightenFullSIP(BootKCStep3Input(
        persistedState: step2Plan.nextState,
        liveVerification: BootKCLiveVerification(
            bootKCLateBindStatus: "armed",
            accelVerdict: "ARMED",
            garnetTier: "full",
            legacyAuxKCPresent: false
        ),
        espRecovery: espReady,
        openCoreConfigData: step1Plan.openCorePatch!.patchedPlistData,
        dryRun: true
    ))
    let step3Decoded = try PropertyListSerialization.propertyList(
        from: step3Plan.openCorePatch!.patchedPlistData, options: [], format: nil
    ) as? [String: Any]
    let step3Nvram = step3Decoded?["NVRAM"] as? [String: Any]
    let step3BootDict = (step3Nvram?["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any]
    let step3Del = (step3Nvram?["Delete"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String] ?? []
    check("Step 3 tightens CSR to 00000000 and scrubs legacy boot-args only after Tier full and legacy purge",
          step3Plan.fromState == .legacyPurgedPendingReboot
          && step3Plan.nextState.state == .completed
          && step3Plan.requiresReboot
          && step3Plan.openCorePatch?.csrAfterHex == "00000000"
          && (step3BootDict?["csr-active-config"] as? Data) == Data([0x00, 0x00, 0x00, 0x00])
          && (step3BootDict?["boot-args"] as? String) == "-v keepsyms=1 alcid=11 garnet-pat-wc=1 garnet-uabi-gate=0"
          && step3Del.contains("csr-active-config")
          && step3Del.contains("boot-args"))

    // 6. Illegal step-skipping and cross-step merging must be rejected.
    let initialPersisted = BootKCMigrationPersistedState(state: .notStarted, darwinMajor: 25)
    var rejectedSkip1To2 = false
    do {
        _ = try BootKCMigrator.planStep2VerifyAndPurgeLegacy(BootKCStep2Input(
            persistedState: initialPersisted,
            currentCSRConfig: 0x0003,
            liveVerification: BootKCLiveVerification(bootKCLateBindStatus: "armed", accelVerdict: "ARMED")
        ))
    } catch BootKCMigrationError.invalidStateTransition(expected: .bootKCStagedPendingReboot, actual: .notStarted, action: _) {
        rejectedSkip1To2 = true
    }

    var rejectedSkipToStep3FromStart = false
    do {
        _ = try BootKCMigrator.planStep3TightenFullSIP(BootKCStep3Input(
            persistedState: initialPersisted,
            liveVerification: BootKCLiveVerification(bootKCLateBindStatus: "armed", accelVerdict: "ARMED", garnetTier: "full", legacyAuxKCPresent: false),
            espRecovery: espReady,
            openCoreConfigData: fixturePlist
        ))
    } catch BootKCMigrationError.invalidStateTransition(expected: .legacyPurgedPendingReboot, actual: .notStarted, action: _) {
        rejectedSkipToStep3FromStart = true
    }

    var rejectedSkipStep2 = false
    do {
        _ = try BootKCMigrator.planStep3TightenFullSIP(BootKCStep3Input(
            persistedState: step1Plan.nextState,
            liveVerification: BootKCLiveVerification(bootKCLateBindStatus: "armed", accelVerdict: "ARMED", garnetTier: "full", legacyAuxKCPresent: false),
            espRecovery: espReady,
            openCoreConfigData: fixturePlist
        ))
    } catch BootKCMigrationError.invalidStateTransition(expected: .legacyPurgedPendingReboot, actual: .bootKCStagedPendingReboot, action: _) {
        rejectedSkipStep2 = true
    }

    var rejectedCrossStepMerge = false
    do {
        try BootKCMigrator.validateStepOrder(kinds: [.preflightVerify, .verifyRollbackSlot, .stageBootKCKexts, .tightenSip])
    } catch BootKCMigrationError.invalidStepOrder(_) {
        rejectedCrossStepMerge = true
    }
    check("BootKCMigrator rejects illegal state skips and cross-step merging",
          rejectedSkip1To2 && rejectedSkipToStep3FromStart && rejectedSkipStep2 && rejectedCrossStepMerge)

    // 7. Missing 0x0002 bit blocks legacy purge; failed live verification halts with GarnetRecover.efi rollback guidance.
    var rejectedStep1LockedCSR = false
    do {
        _ = try BootKCMigrator.planStep1StageBootKC(BootKCStep1Input(
            darwinMajor: 25,
            currentCSRConfig: 0x00000000,
            payloadDigests: makeValidBootKCDigests(),
            espRecovery: espReady,
            openCoreConfigData: fixturePlist
        ))
    } catch BootKCMigrationError.sfRestrictedBlocksLegacyPurge(_, _) {
        rejectedStep1LockedCSR = true
    }

    var rejectedStep2LockedCSR = false
    do {
        _ = try BootKCMigrator.planStep2VerifyAndPurgeLegacy(BootKCStep2Input(
            persistedState: step1Plan.nextState,
            currentCSRConfig: 0x00000000,
            liveVerification: BootKCLiveVerification(bootKCLateBindStatus: "armed", accelVerdict: "ARMED")
        ))
    } catch BootKCMigrationError.sfRestrictedBlocksLegacyPurge(_, _) {
        rejectedStep2LockedCSR = true
    }

    var rejectedUnarmedBootKC = false
    do {
        _ = try BootKCMigrator.planStep2VerifyAndPurgeLegacy(BootKCStep2Input(
            persistedState: step1Plan.nextState,
            currentCSRConfig: 0x0003,
            liveVerification: BootKCLiveVerification(bootKCLateBindStatus: "failed", accelVerdict: "ARMED")
        ))
    } catch BootKCMigrationError.liveVerificationFailed(detail: _, rollbackGuidance: let guidance) {
        rejectedUnarmedBootKC = guidance.contains("GarnetRecover.efi")
    }

    var rejectedDisplayOnlyTier = false
    do {
        _ = try BootKCMigrator.planStep3TightenFullSIP(BootKCStep3Input(
            persistedState: step2Plan.nextState,
            liveVerification: BootKCLiveVerification(
                bootKCLateBindStatus: "armed",
                accelVerdict: "ARMED",
                garnetTier: "display-only",
                legacyAuxKCPresent: false
            ),
            espRecovery: espReady,
            openCoreConfigData: fixturePlist
        ))
    } catch BootKCMigrationError.liveVerificationFailed(detail: _, rollbackGuidance: let guidance) {
        rejectedDisplayOnlyTier = guidance.contains("GarnetRecover.efi")
    }

    var rejectedLegacyStillPresent = false
    do {
        _ = try BootKCMigrator.planStep3TightenFullSIP(BootKCStep3Input(
            persistedState: step2Plan.nextState,
            liveVerification: BootKCLiveVerification(
                bootKCLateBindStatus: "armed",
                accelVerdict: "ARMED",
                garnetTier: "full",
                legacyAuxKCPresent: true
            ),
            espRecovery: espReady,
            openCoreConfigData: fixturePlist
        ))
    } catch BootKCMigrationError.liveVerificationFailed(detail: _, rollbackGuidance: let guidance) {
        rejectedLegacyStillPresent = guidance.contains("GarnetRecover.efi")
    }

    check("BootKCMigrator refuses legacy purge without 0x0002 and halts with GarnetRecover.efi rollback guidance on verification failure",
          rejectedStep1LockedCSR && rejectedStep2LockedCSR && rejectedUnarmedBootKC
          && rejectedDisplayOnlyTier && rejectedLegacyStillPresent)

    // 8. State JSON persistence round-trip and O_NOFOLLOW symlink refusal.
    let stateFileURL = workDir.appendingPathComponent("bootkc-migration.json")
    try BootKCMigrator.savePersistedState(step1Plan.nextState, to: stateFileURL.path, requireRootOwnership: false)
    let loadedState = try BootKCMigrator.loadPersistedState(from: stateFileURL.path, requireRootOwnership: false)

    let symlinkURL = workDir.appendingPathComponent("symlink-state.json")
    try fm.createSymbolicLink(at: symlinkURL, withDestinationURL: stateFileURL)
    var rejectedSymlinkLoad = false
    do {
        _ = try BootKCMigrator.loadPersistedState(from: symlinkURL.path, requireRootOwnership: false)
    } catch BootKCMigrationError.statePersistenceFailed(_) {
        rejectedSymlinkLoad = true
    }
    var rejectedSymlinkSave = false
    do {
        try BootKCMigrator.savePersistedState(step2Plan.nextState, to: symlinkURL.path, requireRootOwnership: false)
    } catch BootKCMigrationError.statePersistenceFailed(_) {
        rejectedSymlinkSave = true
    }
    check("BootKCMigrator persists state atomically and refuses symlink state paths via O_NOFOLLOW",
          loadedState == step1Plan.nextState && rejectedSymlinkLoad && rejectedSymlinkSave)

    // 9. Preflight payload digest mismatch, missing optional HDAU, missing ESP backup, and directory SHA256SUMS verification.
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

    var rejectedMissingHDAU = false
    do { _ = try BootKCMigrator.verifyPayloadBundle(digests: makeValidBootKCDigests(includeHDAU: false), includeOptionalHDAUKext: true) }
    catch BootKCMigrationError.missingRequiredKext("GarnetHDAU.kext") {
        rejectedMissingHDAU = true
    }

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
    check("BootKCMigrator verifies on-disk SHA256SUMS payload coverage and rejects mismatches or missing optional HDAU",
          rejectedHashMismatch && rejectedMissingHDAU && dirVerified.count == 3)
}
