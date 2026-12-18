// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import Foundation
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif
#if canImport(GarnetCore)
import GarnetCore
#endif

private final class TuningStoreMockRunner: CommandRunning, @unchecked Sendable {
    var calls: [(exe: String, args: [String])] = []

    func run(_ executable: String, arguments: [String], environment: [String: String]? = nil) -> CommandResult {
        calls.append((executable, arguments))
        return CommandResult(exitCode: 0, stdout: "", stderr: "")
    }
}

func runTuningProfileStoreTests(tempRoot: URL, check: (String, Bool) -> Void) throws {
    let fm = FileManager.default
    let workDir = tempRoot.appendingPathComponent("tuning-profile-store")
    let sysRoot = workDir.appendingPathComponent("sysroot")
    try fm.createDirectory(at: sysRoot, withIntermediateDirectories: true)

    let mockRunner = TuningStoreMockRunner()
    let env = HostEnvironment(sysRoot: sysRoot, runner: mockRunner, effectiveUID: 501)

    // 1. JSON profile round-trip for multi-GPU system (different RDNA 4 PCI IDs & PCI locations).
    let curve0 = try GarnetFanControl.parseFanCurveSpec("40:25,55:35,70:55,80:75,90:100")
    let curve1 = try GarnetFanControl.parseFanCurveSpec("45:30,60:45,72:65,82:85,92:100")
    let gpu0 = GarnetGpuIdentity(
        gpuIndex: 0,
        pciVendorID: 0x1002,
        pciDeviceID: 0x7590,
        pciRevisionID: 0xC0,
        pciLocation: "0000:03:00.0",
        boardModel: "AMD Radeon RX 9060 XT"
    )
    let gpu1 = GarnetGpuIdentity(
        gpuIndex: 1,
        pciVendorID: 0x1002,
        pciDeviceID: 0x7550,
        pciRevisionID: 0xC0,
        pciLocation: "0000:06:00.0",
        boardModel: "AMD Radeon RX 9070 XT"
    )
    let profileFile = GarnetTuningProfileFile(
        schemaVersion: GarnetTuningProfileFile.currentSchemaVersion,
        updatedISO8601: "2026-12-17T18:30:00Z",
        profiles: [
            GarnetGpuTuningProfile(
                gpu: gpu0,
                fanCurve: curve0,
                fanFloorPct: nil,
                zeroRpm: GarnetZeroRpmSettings(enable: true, stopTempC: 35, hysteresisC: 5),
                pptOffsetPct: -15
            ),
            GarnetGpuTuningProfile(
                gpu: gpu1,
                fanCurve: curve1,
                fanFloorPct: nil,
                zeroRpm: GarnetZeroRpmSettings(enable: false, stopTempC: nil, hysteresisC: 0),
                pptOffsetPct: 10
            )
        ]
    )
    try GarnetTuningProfileStore.save(profileFile, env: env, requireRootOwnership: false)
    let reloaded = try GarnetTuningProfileStore.load(env: env, requireRootOwnership: false)
    check("Tuning profile JSON round-trips multi-GPU curves, Zero-RPM, and signed PPT offsets accurately",
          reloaded == profileFile
          && reloaded?.profiles.count == 2
          && reloaded?.profiles[0].pptOffsetPct == -15
          && reloaded?.profiles[1].pptOffsetPct == 10)

    // 2. Multi-GPU matching: PCI location resilient to index renumbering; fail-closed on PCI ID mismatch.
    let renumberedGpu1 = GarnetGpuIdentity(
        gpuIndex: 0,
        pciVendorID: 0x1002,
        pciDeviceID: 0x7550,
        pciRevisionID: 0xC0,
        pciLocation: "0000:06:00.0"
    )
    let matchedByLocation = GarnetTuningProfileStore.matchProfile(for: renumberedGpu1, in: profileFile)
    let wrongPciAtSameSlot = GarnetGpuIdentity(
        gpuIndex: 0,
        pciVendorID: 0x1002,
        pciDeviceID: 0x7551,
        pciLocation: "0000:03:00.0"
    )
    let rejectedWrongPci = GarnetTuningProfileStore.matchProfile(for: wrongPciAtSameSlot, in: profileFile)
    let fallbackIndexOnly = GarnetGpuIdentity(gpuIndex: 0, pciVendorID: 0x1002, pciDeviceID: 0x7590, pciLocation: nil)
    let matchedByIndex = GarnetTuningProfileStore.matchProfile(for: fallbackIndexOnly, in: profileFile)
    let conflictingLocSameIndex = GarnetGpuIdentity(
        gpuIndex: 0,
        pciVendorID: 0x1002,
        pciDeviceID: 0x7590,
        pciLocation: "0000:09:00.0"
    )
    let rejectedConflictingLoc = GarnetTuningProfileStore.matchProfile(for: conflictingLocSameIndex, in: profileFile)
    check("Multi-GPU profile matcher prioritizes PCI location across renumbering and fails closed on PCI ID or slot conflict",
          matchedByLocation?.gpu.pciDeviceID == 0x7550
          && matchedByLocation?.pptOffsetPct == 10
          && rejectedWrongPci == nil
          && matchedByIndex?.gpu.gpuIndex == 0
          && rejectedConflictingLoc == nil)

    // 3. Merge-preserving upsert + LaunchDaemon install/uninstall lifecycle.
    let upsertRoot = workDir.appendingPathComponent("upsert-sysroot")
    try fm.createDirectory(at: upsertRoot, withIntermediateDirectories: true)
    let upsertEnv = HostEnvironment(sysRoot: upsertRoot, runner: mockRunner, effectiveUID: 501)

    let afterCurve = try GarnetTuningProfileStore.upsert(
        gpu: gpu0,
        patch: GarnetTuningProfilePatch(fanCurve: .set(curve0)),
        env: upsertEnv,
        cliPath: GarnetPaths.usrLocalCLIPath,
        installDaemon: true,
        requireRootOwnership: false
    )
    let afterPpt = try GarnetTuningProfileStore.upsert(
        gpu: gpu0,
        patch: GarnetTuningProfilePatch(pptOffsetPct: .set(-10)),
        env: upsertEnv,
        cliPath: GarnetPaths.usrLocalCLIPath,
        installDaemon: true,
        requireRootOwnership: false
    )
    let afterZero = try GarnetTuningProfileStore.upsert(
        gpu: gpu0,
        patch: GarnetTuningProfilePatch(zeroRpm: .set(GarnetZeroRpmSettings(enable: true, stopTempC: 35, hysteresisC: 5))),
        env: upsertEnv,
        cliPath: GarnetPaths.usrLocalCLIPath,
        installDaemon: true,
        requireRootOwnership: false
    )
    let daemonAfterSave = GarnetTuningProfileStore.daemonStatus(env: upsertEnv)

    // Setting fanFloorPct clears fanCurve while preserving Zero-RPM and PPT.
    let afterFloor = try GarnetTuningProfileStore.upsert(
        gpu: gpu0,
        patch: GarnetTuningProfilePatch(fanFloorPct: .set(45)),
        env: upsertEnv,
        cliPath: GarnetPaths.usrLocalCLIPath,
        installDaemon: true,
        requireRootOwnership: false
    )
    // Clearing remaining fields removes file and uninstalls daemon automatically.
    let afterClearAll = try GarnetTuningProfileStore.upsert(
        gpu: gpu0,
        patch: GarnetTuningProfilePatch(fanCurve: .clear, fanFloorPct: .clear, zeroRpm: .clear, pptOffsetPct: .clear),
        env: upsertEnv,
        cliPath: GarnetPaths.usrLocalCLIPath,
        installDaemon: true,
        requireRootOwnership: false
    )
    let daemonAfterEmpty = GarnetTuningProfileStore.daemonStatus(env: upsertEnv)
    check("Upsert preserves sibling fields, swaps curve/floor cleanly, installs boot daemon, and cleans up when empty",
          afterCurve?.profiles.count == 1
          && afterPpt?.profiles.first?.fanCurve == curve0
          && afterPpt?.profiles.first?.pptOffsetPct == -10
          && afterZero?.profiles.first?.zeroRpm?.stopTempC == 35
          && daemonAfterSave.installed
          && daemonAfterSave.runAtLoad == true
          && daemonAfterSave.programArguments == [GarnetPaths.usrLocalCLIPath, "fan", "apply-saved", "--wait-seconds", "30"]
          && afterFloor?.profiles.first?.fanCurve == nil
          && afterFloor?.profiles.first?.fanFloorPct == 45
          && afterFloor?.profiles.first?.pptOffsetPct == -10
          && afterClearAll == nil
          && !daemonAfterEmpty.installed)

    // 4. Strict validation bounds and fail-closed rejection (schema, curves, Zero-RPM, PPT, duplicates, corrupt JSON, symlinks).
    func expectInvalidProfile(_ file: GarnetTuningProfileFile) -> Bool {
        do {
            try GarnetTuningProfileStore.validateProfileFile(file)
            return false
        } catch GarnetTuningProfileError.invalidProfile(_) {
            return true
        } catch {
            return false
        }
    }

    let badSchema = GarnetTuningProfileFile(schemaVersion: 2, profiles: profileFile.profiles)
    let emptyProfiles = GarnetTuningProfileFile(schemaVersion: 1, profiles: [])
    let duplicateGpu = GarnetTuningProfileFile(schemaVersion: 1, profiles: [profileFile.profiles[0], profileFile.profiles[0]])
    let badGpuIdx = GarnetTuningProfileFile(schemaVersion: 1, profiles: [
        GarnetGpuTuningProfile(gpu: GarnetGpuIdentity(gpuIndex: 99), pptOffsetPct: -5)
    ])
    let bothCurveAndFloor = GarnetTuningProfileFile(schemaVersion: 1, profiles: [
        GarnetGpuTuningProfile(gpu: gpu0, fanCurve: curve0, fanFloorPct: 50)
    ])
    let badZeroOverCurve = GarnetTuningProfileFile(schemaVersion: 1, profiles: [
        GarnetGpuTuningProfile(
            gpu: gpu0,
            fanCurve: curve0,
            zeroRpm: GarnetZeroRpmSettings(enable: true, stopTempC: 38, hysteresisC: 5) // 38 + 5 = 43 > curveStart 40
        )
    ])
    let badPptTooLow = GarnetTuningProfileFile(schemaVersion: 1, profiles: [
        GarnetGpuTuningProfile(gpu: gpu0, pptOffsetPct: -60)
    ])
    let badPptTooHigh = GarnetTuningProfileFile(schemaVersion: 1, profiles: [
        GarnetGpuTuningProfile(gpu: gpu0, pptOffsetPct: 55)
    ])
    let badCurvePoints = GarnetTuningProfileFile(schemaVersion: 1, profiles: [
        GarnetGpuTuningProfile(
            gpu: gpu0,
            fanCurve: GarnetFanCurve(points: [
                GarnetFanCurvePoint(tempC: 40, pwmPct: 50),
                GarnetFanCurvePoint(tempC: 50, pwmPct: 40),
                GarnetFanCurvePoint(tempC: 60, pwmPct: 60),
                GarnetFanCurvePoint(tempC: 70, pwmPct: 80),
                GarnetFanCurvePoint(tempC: 80, pwmPct: 100)
            ])
        )
    ])
    let emptyEntry = GarnetTuningProfileFile(schemaVersion: 1, profiles: [
        GarnetGpuTuningProfile(gpu: gpu0)
    ])

    check("Tuning profile validator rejects bad schema, empty/duplicate entries, OOB GPU/PPT, curve+floor, bad curve, and Zero-RPM overlap",
          expectInvalidProfile(badSchema)
          && expectInvalidProfile(emptyProfiles)
          && expectInvalidProfile(duplicateGpu)
          && expectInvalidProfile(badGpuIdx)
          && expectInvalidProfile(bothCurveAndFloor)
          && expectInvalidProfile(badZeroOverCurve)
          && expectInvalidProfile(badPptTooLow)
          && expectInvalidProfile(badPptTooHigh)
          && expectInvalidProfile(badCurvePoints)
          && expectInvalidProfile(emptyEntry))

    // Malformed JSON, symlink file, symlink parent, and root-ownership enforcement.
    let corruptPath = workDir.appendingPathComponent("corrupt-tuning.json").path
    try Data("{not-valid-json".utf8).write(to: URL(fileURLWithPath: corruptPath))
    var rejectedCorrupt = false
    do { _ = try GarnetTuningProfileStore.load(from: corruptPath, env: env, requireRootOwnership: false) }
    catch GarnetTuningProfileError.invalidProfile(_) { rejectedCorrupt = true }

    let validFilePath = GarnetTuningProfileStore.resolvedProfilePath(env: env)
    let symFilePath = workDir.appendingPathComponent("symlink-tuning.json").path
    try fm.createSymbolicLink(atPath: symFilePath, withDestinationPath: validFilePath)
    var rejectedSymLoad = false
    do { _ = try GarnetTuningProfileStore.load(from: symFilePath, env: env, requireRootOwnership: false) }
    catch GarnetTuningProfileError.symlinkRefused(_) { rejectedSymLoad = true }
    var rejectedSymSave = false
    do { try GarnetTuningProfileStore.save(profileFile, to: symFilePath, env: env, requireRootOwnership: false) }
    catch GarnetTuningProfileError.symlinkRefused(_) { rejectedSymSave = true }

    let realDir = workDir.appendingPathComponent("real-dir")
    try fm.createDirectory(at: realDir, withIntermediateDirectories: true)
    let symDir = workDir.appendingPathComponent("sym-dir")
    try fm.createSymbolicLink(at: symDir, withDestinationURL: realDir)
    var rejectedSymParent = false
    do { try GarnetTuningProfileStore.save(profileFile, to: symDir.appendingPathComponent("tuning.json").path, env: env, requireRootOwnership: false) }
    catch GarnetTuningProfileError.symlinkRefused(_) { rejectedSymParent = true }

    var rejectedNonRoot = true
    if geteuid() != 0 {
        rejectedNonRoot = false
        do { _ = try GarnetTuningProfileStore.load(from: validFilePath, env: env, requireRootOwnership: true) }
        catch GarnetTuningProfileError.permissionDenied(_) { rejectedNonRoot = true }
    }
    check("Tuning profile loader fails closed on corrupt JSON, file/parent symlinks, and non-root ownership",
          rejectedCorrupt && rejectedSymLoad && rejectedSymSave && rejectedSymParent && rejectedNonRoot)

    // 5. LaunchDaemon plist generation, invalid path rejection, clear(gpuIndex:) selective vs full cleanup.
    let plistData = try GarnetTuningProfileStore.generateLaunchDaemonPlist(cliPath: GarnetPaths.usrLocalCLIPath, waitSeconds: 45)
    let plistObj = try PropertyListSerialization.propertyList(from: plistData, options: [], format: nil) as? [String: Any]
    var rejectedRelativeCLI = false
    do { _ = try GarnetTuningProfileStore.generateLaunchDaemonPlist(cliPath: "bin/garnetctl") }
    catch GarnetTuningProfileError.invalidArguments(_) { rejectedRelativeCLI = true }
    var rejectedTraversalCLI = false
    do { _ = try GarnetTuningProfileStore.generateLaunchDaemonPlist(cliPath: "/usr/local/../bin/garnetctl") }
    catch GarnetTuningProfileError.invalidArguments(_) { rejectedTraversalCLI = true }
    check("LaunchDaemon plist generator produces valid com.garnet.fan-profile plist and rejects unsafe CLI paths",
          (plistObj?["Label"] as? String) == GarnetPaths.fanProfileDaemonLabel
          && (plistObj?["RunAtLoad"] as? Bool) == true
          && (plistObj?["KeepAlive"] as? Bool) == false
          && (plistObj?["ProgramArguments"] as? [String]) == ["/usr/local/bin/garnetctl", "fan", "apply-saved", "--wait-seconds", "45"]
          && (plistObj?["StandardOutPath"] as? String) == GarnetPaths.fanProfileLogPath
          && (plistObj?["StandardErrorPath"] as? String) == GarnetPaths.fanProfileLogPath
          && rejectedRelativeCLI && rejectedTraversalCLI)

    // Selective clear on GPU 0 keeps GPU 1; full clear removes file and daemon.
    _ = try GarnetTuningProfileStore.installLaunchDaemon(env: env, requireRootOwnership: false)
    let clearGpu0 = try GarnetTuningProfileStore.clear(gpuIndex: 0, env: env, requireRootOwnership: false)
    let statusAfterGpu0 = GarnetTuningProfileStore.collectSavedStatus(env: env, requireRootOwnership: false)
    let clearAll = try GarnetTuningProfileStore.clear(gpuIndex: nil, env: env, requireRootOwnership: false)
    let statusAfterAll = GarnetTuningProfileStore.collectSavedStatus(env: env, requireRootOwnership: false)
    check("Selective GPU clear preserves remaining GPU entries; full clear deletes profile and uninstalls boot daemon",
          !clearGpu0.removedProfileFile && clearGpu0.remainingProfiles == 1
          && statusAfterGpu0.profileFile?.profiles.map(\.gpu.gpuIndex) == [1]
          && statusAfterGpu0.daemon.installed
          && clearAll.removedProfileFile && clearAll.remainingProfiles == 0
          && !statusAfterAll.profileExists && !statusAfterAll.daemon.installed)

    // 6. SystemDiskInstaller uninstall cleans up com.garnet.fan-profile.plist, tuning-profile.json, and fan-profile.log.
    let uninstRoot = workDir.appendingPathComponent("uninstall-sysroot")
    try fm.createDirectory(at: uninstRoot, withIntermediateDirectories: true)
    let uninstEnv = HostEnvironment(sysRoot: uninstRoot, runner: mockRunner, effectiveUID: 501)
    _ = try GarnetTuningProfileStore.upsert(
        gpu: gpu0,
        patch: GarnetTuningProfilePatch(fanCurve: .set(curve0), pptOffsetPct: .set(-10)),
        env: uninstEnv,
        installDaemon: true,
        requireRootOwnership: false
    )
    let logFileURL = uninstEnv.url(forSystemPath: GarnetPaths.fanProfileLogPath)
    try fm.createDirectory(at: logFileURL.deletingLastPathComponent(), withIntermediateDirectories: true)
    try Data("applied at boot\n".utf8).write(to: logFileURL)

    let uninstRes = try SystemDiskInstaller.uninstall(
        options: UninstallOptions(removeDenylist: false, dryRun: false, allowNonRootSandbox: true),
        env: uninstEnv
    )
    check("SystemDiskInstaller uninstall boots out and deletes com.garnet.fan-profile.plist, tuning-profile.json, and fan-profile.log",
          SystemDiskInstaller.bootoutLabelsForUninstall(skipRecoveryDaemonBootout: false).contains(GarnetPaths.fanProfileDaemonLabel)
          && uninstRes.executed
          && !fm.fileExists(atPath: uninstEnv.url(forSystemPath: GarnetPaths.fanProfileDaemonPath).path)
          && !fm.fileExists(atPath: uninstEnv.url(forSystemPath: GarnetPaths.tuningProfilePath).path)
          && !fm.fileExists(atPath: logFileURL.path))

    // 7. FanCLIArgs parsing & GarnetFanControl CLI builders with --save / --gpu / saved profile commands.
    let parseSetSave = try FanCLIArgs.parse(["set", "55%", "--save", "--gpu", "1"])
    let parseCurveSave = try FanCLIArgs.parse(["curve", "40:25,55:35,70:55,80:75,90:100", "--zero-rpm", "on", "--stop-temp", "35", "--hysteresis", "5", "--save"])
    let parsePptSave = try FanCLIArgs.parse(["ppt", "-15%", "--save", "--gpu", "0"])
    let parseApplySaved = try FanCLIArgs.parse(["apply-saved", "--wait-seconds", "30", "--dry-run", "--gpu", "1"])
    let parseSavedStatus = try FanCLIArgs.parse(["saved-status", "--json"])
    let parseClearSaved = try FanCLIArgs.parse(["clear-saved", "--gpu", "0", "--json"])
    var rejectedLeaseAndSave = false
    do { _ = try FanCLIArgs.parse(["set", "50%", "--lease", "--save"]) }
    catch GarnetTuningProfileError.invalidArguments(_) { rejectedLeaseAndSave = true }
    var rejectedBadGpu = false
    do { _ = try FanCLIArgs.parse(["status", "--gpu", "99"]) }
    catch GarnetTuningProfileError.invalidArguments(_) { rejectedBadGpu = true }
    var rejectedBadWait = false
    do { _ = try FanCLIArgs.parse(["apply-saved", "--wait-seconds", "500"]) }
    catch GarnetTuningProfileError.invalidArguments(_) { rejectedBadWait = true }

    check("FanCLIArgs and GarnetFanControl builders handle --save, --gpu, saved-status, apply-saved, clear-saved, and reject invalid combos",
          parseSetSave == .set(targetRaw: "55%", lease: false, save: true, gpuIndex: 1, profilePath: nil)
          && parseCurveSave == .curve(
              curveRaw: "40:25,55:35,70:55,80:75,90:100",
              zeroRpm: true,
              stopTempC: 35,
              hysteresisC: 5,
              lease: false,
              save: true,
              gpuIndex: nil,
              profilePath: nil
          )
          && parsePptSave == .ppt(valueRaw: "-15%", save: true, gpuIndex: 0, profilePath: nil)
          && parseApplySaved == .applySaved(gpuIndex: 1, waitSeconds: 30, dryRun: true, profilePath: nil)
          && parseSavedStatus == .savedStatus(profilePath: nil, json: true)
          && parseClearSaved == .clearSaved(gpuIndex: 0, profilePath: nil, json: true)
          && rejectedLeaseAndSave && rejectedBadGpu && rejectedBadWait
          && GarnetFanControl.buildCLIArgsForCurve(curve0, save: true, gpuIndex: 1)
            == ["fan", "curve", "40:25,55:35,70:55,80:75,90:100", "--save", "--gpu", "1"]
          && GarnetFanControl.buildCLIArgsForPpt(offsetPct: -15, save: true)
            == ["fan", "ppt", "-15%", "--save"]
          && GarnetFanControl.buildCLIArgsForApplySaved(gpuIndex: 0, waitSeconds: 30)
            == ["fan", "apply-saved", "--wait-seconds", "30", "--gpu", "0"]
          && GarnetFanControl.buildCLIArgsForClearSaved(gpuIndex: 1)
            == ["fan", "clear-saved", "--gpu", "1"]
          && GarnetFanControl.buildCLIArgsForSavedStatus(json: true)
            == ["fan", "saved-status", "--json"])
}
