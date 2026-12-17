import Foundation
#if canImport(GarnetCore)
import GarnetCore
#endif

func runAppColdCacheTests(tempRoot: URL, check: (String, Bool) -> Void) throws {
    let fm = FileManager.default
    let workDir = tempRoot.appendingPathComponent("app-cold-cache")
    try fm.createDirectory(at: workDir, withIntermediateDirectories: true)

    // 1. Default user path stays under ~/Library/Application Support/Garnet and loads empty when absent.
    let fakeHome = workDir.appendingPathComponent("user-home")
    let defaultURL = AppColdCacheConfig.defaultStoreURL(homeDirectory: fakeHome)
    check("defaultStoreURL places app-profiles.json under user Library/Application Support/Garnet",
          defaultURL.path == fakeHome.appendingPathComponent("Library/Application Support/Garnet/app-profiles.json").path
          && !defaultURL.path.hasPrefix("/Library/"))
    let emptyProfiles = try AppColdCacheConfig.load(from: defaultURL)
    check("load returns empty array when app-profiles.json and parent directory do not exist",
          emptyProfiles.isEmpty && !fm.fileExists(atPath: fakeHome.path))

    // 2. JSON round-trip, sorting, mode 0600, and clean atomic temp-file removal.
    let p1 = AppPerformanceProfile(
        id: "com.example.GameB",
        displayName: "Game B",
        bundleIdentifier: "com.example.GameB",
        executableName: "GameB",
        appPath: "/Applications/Game B.app",
        asyncPSO: true,
        disableAsyncPrewarm: false,
        disableGPL: true,
        disableDiskCache: false
    )
    let p2 = AppPerformanceProfile(
        id: "com.example.AppA",
        displayName: "App A",
        bundleIdentifier: "com.example.AppA",
        executableName: "AppA",
        appPath: nil,
        asyncPSO: false,
        disableAsyncPrewarm: true,
        disableGPL: false,
        disableDiskCache: true
    )
    try AppColdCacheConfig.save([p1, p2], to: defaultURL)
    let reloaded = try AppColdCacheConfig.load(from: defaultURL)
    let storeDirItems = (try? fm.contentsOfDirectory(atPath: defaultURL.deletingLastPathComponent().path)) ?? []
    let storePerms = (try? fm.attributesOfItem(atPath: defaultURL.path)[.posixPermissions] as? NSNumber)?.intValue
    check("JSON round-trip persists profiles sorted by id with mode 0600 and no leftover temp files",
          reloaded == [p2, p1]
          && storeDirItems == ["app-profiles.json"]
          && storePerms == 0o600)

    // Minimal JSON omitting optional booleans decodes safely with default false.
    let minimalURL = workDir.appendingPathComponent("minimal/app-profiles.json")
    try fm.createDirectory(at: minimalURL.deletingLastPathComponent(), withIntermediateDirectories: true)
    let minimalJSON = """
    {"schemaVersion":1,"profiles":[{"id":"com.example.Minimal"}]}
    """
    try Data(minimalJSON.utf8).write(to: minimalURL)
    let minimalLoaded = try AppColdCacheConfig.load(from: minimalURL)
    check("minimal profile JSON defaults displayName to id, experimentalAFMF to false, and afmfStrict to true",
          minimalLoaded.count == 1
          && minimalLoaded[0].id == "com.example.Minimal"
          && minimalLoaded[0].displayName == "com.example.Minimal"
          && !minimalLoaded[0].asyncPSO
          && !minimalLoaded[0].disableAsyncPrewarm
          && !minimalLoaded[0].disableGPL
          && !minimalLoaded[0].disableDiskCache
          && !minimalLoaded[0].experimentalAFMF
          && minimalLoaded[0].afmfStrict)

    // 3. O_NOFOLLOW symlink rejection on both target file and parent directory.
    let realTargetFile = workDir.appendingPathComponent("real-secret.json")
    try Data("DO_NOT_TOUCH\n".utf8).write(to: realTargetFile)
    let symFileDir = workDir.appendingPathComponent("sym-file-dir")
    try fm.createDirectory(at: symFileDir, withIntermediateDirectories: true)
    let symFileURL = symFileDir.appendingPathComponent("app-profiles.json")
    try fm.createSymbolicLink(at: symFileURL, withDestinationURL: realTargetFile)

    var loadSymRefused = false
    do {
        _ = try AppColdCacheConfig.load(from: symFileURL)
    } catch AppColdCacheError.symlinkRefused(_) {
        loadSymRefused = true
    }
    var saveSymRefused = false
    do {
        try AppColdCacheConfig.save([p1], to: symFileURL)
    } catch AppColdCacheError.symlinkRefused(_) {
        saveSymRefused = true
    }
    let untouchedTarget = (try? String(contentsOf: realTargetFile, encoding: .utf8)) ?? ""
    check("O_NOFOLLOW rejects symlinked app-profiles.json on both load and save without touching target",
          loadSymRefused && saveSymRefused && untouchedTarget == "DO_NOT_TOUCH\n")

    let realDir = workDir.appendingPathComponent("real-dir")
    try fm.createDirectory(at: realDir, withIntermediateDirectories: true)
    let symDir = workDir.appendingPathComponent("sym-parent")
    try fm.createSymbolicLink(at: symDir, withDestinationURL: realDir)
    let underSymDirURL = symDir.appendingPathComponent("app-profiles.json")

    var loadSymDirRefused = false
    do {
        _ = try AppColdCacheConfig.load(from: underSymDirURL)
    } catch AppColdCacheError.symlinkRefused(_) {
        loadSymDirRefused = true
    }
    var saveSymDirRefused = false
    do {
        try AppColdCacheConfig.save([p1], to: underSymDirURL)
    } catch AppColdCacheError.symlinkRefused(_) {
        saveSymDirRefused = true
    }
    let nestedUnderSymDirURL = symDir.appendingPathComponent("Garnet/app-profiles.json")
    var saveNestedSymAncestorRefused = false
    do {
        try AppColdCacheConfig.save([p1], to: nestedUnderSymDirURL)
    } catch AppColdCacheError.symlinkRefused(_) {
        saveNestedSymAncestorRefused = true
    }
    check("symlinked parent directory and ancestor are refused on load and save",
          loadSymDirRefused && saveSymDirRefused && saveNestedSymAncestorRefused
          && !fm.fileExists(atPath: realDir.appendingPathComponent("app-profiles.json").path))

    // 4. Bundle inspection via DenylistManager.inspectAppBundle(at:) & profile lifecycle.
    let bundleStoreURL = workDir.appendingPathComponent("bundle-store/app-profiles.json")
    let sampleApp = workDir.appendingPathComponent("SampleGame.app")
    try fm.createDirectory(at: sampleApp.appendingPathComponent("Contents"), withIntermediateDirectories: true)
    let samplePlist = """
    <?xml version="1.0" encoding="UTF-8"?>
    <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
    <plist version="1.0"><dict>
      <key>CFBundleIdentifier</key><string>com.example.SampleGame</string>
      <key>CFBundleExecutable</key><string>SampleGameBin</string>
    </dict></plist>
    """
    try Data(samplePlist.utf8).write(to: sampleApp.appendingPathComponent("Contents/Info.plist"))

    let added = try AppColdCacheConfig.upsertTarget(
        sampleApp.path,
        patch: AppProfilePatch(asyncPSO: true),
        in: bundleStoreURL
    )
    check("upsertTarget inspects .app bundle and keys profile by CFBundleIdentifier",
          added.profile.id == "com.example.SampleGame"
          && added.profile.displayName == "SampleGame"
          && added.profile.bundleIdentifier == "com.example.SampleGame"
          && added.profile.executableName == "SampleGameBin"
          && added.profile.asyncPSO)

    // Partial patch preserves previously saved asyncPSO=true while enabling disableGPL.
    let patched = try AppColdCacheConfig.upsertTarget(
        "com.example.SampleGame",
        patch: AppProfilePatch(disableGPL: true),
        in: bundleStoreURL
    )
    check("partial upsertTarget preserves existing asyncPSO setting while updating other toggles",
          patched.profile.asyncPSO && patched.profile.disableGPL && !patched.profile.disableDiskCache)

    // Bundle without CFBundleIdentifier falls back to CFBundleExecutable.
    let noBidApp = workDir.appendingPathComponent("FallbackTool.app")
    try fm.createDirectory(at: noBidApp.appendingPathComponent("Contents"), withIntermediateDirectories: true)
    let noBidPlist = """
    <?xml version="1.0" encoding="UTF-8"?>
    <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
    <plist version="1.0"><dict>
      <key>CFBundleExecutable</key><string>FallbackExec</string>
    </dict></plist>
    """
    try Data(noBidPlist.utf8).write(to: noBidApp.appendingPathComponent("Contents/Info.plist"))
    let fallbackAdded = try AppColdCacheConfig.upsertTarget(noBidApp.path, in: bundleStoreURL)
    check("bundle without CFBundleIdentifier keys profile by CFBundleExecutable with asyncPSO default false",
          fallbackAdded.profile.id == "FallbackExec" && !fallbackAdded.profile.asyncPSO)

    let remFallback = try AppColdCacheConfig.remove(target: noBidApp.path, in: bundleStoreURL)
    check("remove matches profile by .app path and preserves other profiles",
          remFallback.removed && remFallback.profiles.count == 1
          && remFallback.profiles[0].id == "com.example.SampleGame")

    // 5. Per-app environment scoping and GARNET_APP_ASYNC_PSO=0 kill-switch precedence.
    let baseClean: [String: String] = ["PATH": "/usr/bin:/bin", "LANG": "en_US.UTF-8"]
    let defaultProfile = AppPerformanceProfile(id: "com.example.Default", displayName: "Default")
    let defaultEnv = AppColdCacheConfig.launchEnvironment(for: defaultProfile, baseEnv: baseClean)
    check("default profile leaves rendering synchronous without injecting Garnet overrides",
          defaultEnv == baseClean
          && defaultEnv["GARNET_APP_ASYNC_PSO"] == nil
          && defaultEnv["GARNET_ASYNC_PREWARM"] == nil
          && defaultEnv["GARNET_GPL"] == nil
          && defaultEnv["GARNET_NO_DISK_CACHE"] == nil
          && defaultEnv["GARNET_AFMF"] == nil
          && defaultEnv["GARNET_AFMF_STRICT"] == nil)

    let optInProfile = AppPerformanceProfile(
        id: "com.example.Game",
        displayName: "Game",
        asyncPSO: true,
        disableAsyncPrewarm: true,
        disableGPL: true,
        disableDiskCache: true
    )
    let scopedEnv = AppColdCacheConfig.launchEnvironment(for: optInProfile, baseEnv: baseClean)
    check("per-app profile injects GARNET_APP_ASYNC_PSO=1 and selected kill-switches without mutating baseEnv",
          scopedEnv["GARNET_APP_ASYNC_PSO"] == "1"
          && scopedEnv["GARNET_ASYNC_PREWARM"] == "0"
          && scopedEnv["GARNET_GPL"] == "0"
          && scopedEnv["GARNET_NO_DISK_CACHE"] == "1"
          && scopedEnv["PATH"] == "/usr/bin:/bin"
          && baseClean["GARNET_APP_ASYNC_PSO"] == nil
          && ProcessInfo.processInfo.environment["GARNET_APP_ASYNC_PSO"] != "1")

    var killSwitchBase = baseClean
    killSwitchBase["GARNET_APP_ASYNC_PSO"] = "0"
    let killedByProfile = AppColdCacheConfig.launchEnvironment(
        for: optInProfile,
        baseEnv: killSwitchBase,
        forceAsyncPSO: false
    )
    let killedByCLI = AppColdCacheConfig.launchEnvironment(
        for: optInProfile,
        baseEnv: killSwitchBase,
        forceAsyncPSO: true
    )
    check("explicit GARNET_APP_ASYNC_PSO=0 in baseEnv overrides both profile.asyncPSO and --async-pso",
          killedByProfile["GARNET_APP_ASYNC_PSO"] == "0"
          && killedByCLI["GARNET_APP_ASYNC_PSO"] == "0"
          && killedByCLI["GARNET_GPL"] == "0")

    // 6. Launch plan resolution (.app bundle, bundle ID, executable) and live child env test.
    let appPlan = try AppColdCacheConfig.prepareLaunch(
        target: sampleApp.path,
        extraArgs: ["--fullscreen", "--fps=60"],
        forceAsyncPSO: false,
        storeURL: bundleStoreURL,
        baseEnv: baseClean
    )
    check("prepareLaunch resolves .app bundle via /usr/bin/open -n -a with profile overrides and trailing args",
          appPlan.targetKind == .appBundle
          && appPlan.executablePath == "/usr/bin/open"
          && appPlan.arguments == ["-n", "-a", added.profile.appPath ?? "", "--args", "--fullscreen", "--fps=60"]
          && appPlan.overrides["GARNET_APP_ASYNC_PSO"] == "1"
          && appPlan.overrides["GARNET_GPL"] == "0")

    let bidPlan = try AppColdCacheConfig.prepareLaunch(
        target: "com.example.UnregisteredTitle",
        extraArgs: [],
        forceAsyncPSO: true,
        storeURL: bundleStoreURL,
        baseEnv: baseClean
    )
    check("prepareLaunch resolves bundle ID via /usr/bin/open -n -b and applies --async-pso",
          bidPlan.targetKind == .bundleIdentifier
          && bidPlan.executablePath == "/usr/bin/open"
          && bidPlan.arguments == ["-n", "-b", "com.example.UnregisteredTitle"]
          && bidPlan.environment["GARNET_APP_ASYNC_PSO"] == "1")

    // Executable script launch proves scoped env injection and kill-switch precedence in a real child process.
    let helperScript = workDir.appendingPathComponent("check-env.sh")
    let scriptBody = """
    #!/bin/sh
    if [ "$1" = "expect-on" ]; then
      test "${GARNET_APP_ASYNC_PSO-}" = "1" && test "${GARNET_NO_DISK_CACHE-}" = "1" && exit 42
      exit 11
    fi
    if [ "$1" = "expect-killed" ]; then
      test "${GARNET_APP_ASYNC_PSO-}" = "0" && exit 43
      exit 12
    fi
    exit 13
    """
    try Data(scriptBody.utf8).write(to: helperScript)
    try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: helperScript.path)

    _ = try AppColdCacheConfig.upsertTarget(
        helperScript.path,
        patch: AppProfilePatch(asyncPSO: true, disableDiskCache: true),
        in: bundleStoreURL
    )
    let execPlanOn = try AppColdCacheConfig.prepareLaunch(
        target: helperScript.path,
        extraArgs: ["expect-on"],
        storeURL: bundleStoreURL,
        baseEnv: baseClean
    )
    let rcOn = try AppColdCacheConfig.executeLaunch(execPlanOn)
    let execPlanKilled = try AppColdCacheConfig.prepareLaunch(
        target: helperScript.path,
        extraArgs: ["expect-killed"],
        forceAsyncPSO: true,
        storeURL: bundleStoreURL,
        baseEnv: killSwitchBase
    )
    let rcKilled = try AppColdCacheConfig.executeLaunch(execPlanKilled)
    check("executeLaunch passes scoped profile env to child and honors GARNET_APP_ASYNC_PSO=0 kill-switch",
          execPlanOn.targetKind == .executable && rcOn == 42 && rcKilled == 43)

    // 7. CLI argument parsing for app-profile and launch.
    let parsedList = try AppColdCacheConfig.parseAppProfileCLIArgs(["list", "--store", "/tmp/p.json", "--json"])
    let parsedSetEq = try AppColdCacheConfig.parseAppProfileCLIArgs([
        "set", "com.example.Game",
        "--async-pso=on", "--no-async-prewarm=off", "--no-gpl=on", "--no-disk-cache=on"
    ])
    let parsedSetSp = try AppColdCacheConfig.parseAppProfileCLIArgs([
        "set", "com.example.Game", "--async-pso", "off", "--store=/tmp/p.json"
    ])
    let parsedRemove = try AppColdCacheConfig.parseAppProfileCLIArgs(["remove", "com.example.Game", "--json"])
    let parsedLaunch = try AppColdCacheConfig.parseLaunchCLIArgs([
        "--async-pso", "--dry-run", "com.example.Game", "--", "--fullscreen", "--unknown-game-flag"
    ])

    let invalidBoolRejected = (try? AppColdCacheConfig.parseAppProfileCLIArgs(["set", "com.example.Game", "--async-pso=maybe"])) == nil
    let unknownLaunchFlagRejected = (try? AppColdCacheConfig.parseLaunchCLIArgs(["--bogus", "com.example.Game"])) == nil
    let toggleOnListRejected = (try? AppColdCacheConfig.parseAppProfileCLIArgs(["list", "--async-pso=on"])) == nil

    check("CLI parsers handle app-profile list/set/remove and launch with -- passthrough and reject invalid flags",
          parsedList == .list(storePath: "/tmp/p.json", json: true)
          && parsedSetEq == .set(
              target: "com.example.Game",
              patch: AppProfilePatch(asyncPSO: true, disableAsyncPrewarm: false, disableGPL: true, disableDiskCache: true),
              storePath: nil,
              json: false
          )
          && parsedSetSp == .set(
              target: "com.example.Game",
              patch: AppProfilePatch(asyncPSO: false),
              storePath: "/tmp/p.json",
              json: false
          )
          && parsedRemove == .remove(target: "com.example.Game", storePath: nil, json: true)
          && parsedLaunch == AppLaunchCLIOptions(
              target: "com.example.Game",
              extraArgs: ["--fullscreen", "--unknown-game-flag"],
              forceAsyncPSO: true,
              storePath: nil,
              dryRun: true,
              json: false
          )
          && invalidBoolRejected
          && unknownLaunchFlagRejected
          && toggleOnListRejected)

    // 8. Installer on-demand com.garnet.native-translate.plist sanitization.
    let legacyAutoLaunchPlist = """
    <?xml version="1.0" encoding="UTF-8"?>
    <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
    <plist version="1.0">
    <dict>
        <key>Label</key><string>com.garnet.native-translate</string>
        <key>RunAtLoad</key><true/>
        <key>KeepAlive</key><true/>
    </dict>
    </plist>
    """
    let sanitizedData = SystemDiskInstaller.enforceOnDemandNativeTranslatePlist(Data(legacyAutoLaunchPlist.utf8))
    let sanitizedDict = (try? PropertyListSerialization.propertyList(from: sanitizedData, options: [], format: nil)) as? [String: Any]
    let sanitizedKeepAlive = sanitizedDict?["KeepAlive"] as? [String: Any]
    let sanitizedPathState = sanitizedKeepAlive?["PathState"] as? [String: Any]
    check("enforceOnDemandNativeTranslatePlist disables unconditional RunAtLoad and gates KeepAlive on PathState",
          (sanitizedDict?["RunAtLoad"] as? Bool) == false
          && (sanitizedPathState?[GarnetPaths.nativeTranslateNoInprocPath] as? Bool) == true)

    let alreadyOnDemandPlist = """
    <?xml version="1.0" encoding="UTF-8"?>
    <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
    <plist version="1.0">
    <dict>
        <key>Label</key><string>com.garnet.native-translate</string>
        <key>RunAtLoad</key><false/>
        <key>KeepAlive</key>
        <dict>
            <key>PathState</key>
            <dict>
                <key>/private/tmp/garnet-noinproc</key><true/>
            </dict>
        </dict>
    </dict>
    </plist>
    """
    let alreadyOnDemandData = Data(alreadyOnDemandPlist.utf8)
    let preservedData = SystemDiskInstaller.enforceOnDemandNativeTranslatePlist(alreadyOnDemandData)
    check("enforceOnDemandNativeTranslatePlist leaves already on-demand plist bytes unchanged",
          preservedData == alreadyOnDemandData)

    // 9. Experimental per-app AFMF allowlist: backward-compatible JSON, default-off, manual add/remove, env & CLI.
    let afmfStoreURL = workDir.appendingPathComponent("afmf/app-profiles.json")
    try fm.createDirectory(at: afmfStoreURL.deletingLastPathComponent(), withIntermediateDirectories: true)
    let legacyJSON = """
    {"schemaVersion":1,"profiles":[{"id":"com.example.Legacy","displayName":"Legacy","asyncPSO":true,"disableAsyncPrewarm":false,"disableGPL":false,"disableDiskCache":false}]}
    """
    try Data(legacyJSON.utf8).write(to: afmfStoreURL)
    let legacyProfiles = try AppColdCacheConfig.load(from: afmfStoreURL)
    check("legacy app-profiles.json decodes with experimentalAFMF=false and afmfStrict=true",
          legacyProfiles.count == 1
          && legacyProfiles[0].asyncPSO
          && !legacyProfiles[0].experimentalAFMF
          && legacyProfiles[0].afmfStrict)

    let afmfAdded = try AppColdCacheConfig.upsertTarget(
        "com.example.ManualAFMF",
        patch: AppProfilePatch(experimentalAFMF: true),
        in: afmfStoreURL
    )
    let afmfFound = try AppColdCacheConfig.find(target: "com.example.ManualAFMF", in: afmfStoreURL)
    check("manual AFMF upsert persists experimentalAFMF=true with afmfStrict=true and find locates it",
          afmfAdded.profile.experimentalAFMF
          && afmfAdded.profile.afmfStrict
          && afmfFound == afmfAdded.profile)

    let afmfStrictEnv = AppColdCacheConfig.profileEnvironmentOverrides(for: afmfAdded.profile, baseEnv: baseClean)
    var afmfRelaxedProfile = afmfAdded.profile
    afmfRelaxedProfile.afmfStrict = false
    let afmfRelaxedEnv = AppColdCacheConfig.profileEnvironmentOverrides(for: afmfRelaxedProfile, baseEnv: baseClean)
    var afmfKillBase = baseClean
    afmfKillBase["GARNET_AFMF"] = "0"
    let afmfKilledEnv = AppColdCacheConfig.profileEnvironmentOverrides(for: afmfRelaxedProfile, baseEnv: afmfKillBase)
    var afmfDisabledProfile = afmfRelaxedProfile
    afmfDisabledProfile.experimentalAFMF = false
    let afmfDisabledEnv = AppColdCacheConfig.profileEnvironmentOverrides(for: afmfDisabledProfile, baseEnv: baseClean)
    check("AFMF env injection sets GARNET_AFMF=1, GARNET_AFMF_STRICT=0 only when strict=false, and respects GARNET_AFMF=0 kill-switch",
          afmfStrictEnv["GARNET_AFMF"] == "1"
          && afmfStrictEnv["GARNET_AFMF_STRICT"] == nil
          && afmfRelaxedEnv["GARNET_AFMF"] == "1"
          && afmfRelaxedEnv["GARNET_AFMF_STRICT"] == "0"
          && afmfKilledEnv["GARNET_AFMF"] == "0"
          && afmfKilledEnv["GARNET_AFMF_STRICT"] == nil
          && afmfDisabledEnv.isEmpty)

    let afmfRemoved = try AppColdCacheConfig.remove(target: "com.example.ManualAFMF", in: afmfStoreURL)
    let afmfMissing = try AppColdCacheConfig.find(target: "com.example.ManualAFMF", in: afmfStoreURL)
    check("AFMF manual remove deletes only the target profile",
          afmfRemoved.removed && afmfMissing == nil && afmfRemoved.profiles.count == 1
          && afmfRemoved.profiles[0].id == "com.example.Legacy")

    let parsedAFMFSet = try AppColdCacheConfig.parseAppProfileCLIArgs([
        "set", "com.example.Game", "--afmf=on", "--afmf-strict=off"
    ])
    let parsedAFMFShow = try AppColdCacheConfig.parseAppProfileCLIArgs([
        "show", "com.example.Game", "--store", "/tmp/p.json", "--json"
    ])
    let invalidAFMFRejected = (try? AppColdCacheConfig.parseAppProfileCLIArgs(["set", "com.example.Game", "--afmf=maybe"])) == nil
    let afmfOnShowRejected = (try? AppColdCacheConfig.parseAppProfileCLIArgs(["show", "com.example.Game", "--afmf=on"])) == nil
    check("CLI parser supports --afmf, --afmf-strict, and show subcommand while rejecting invalid values",
          parsedAFMFSet == .set(
              target: "com.example.Game",
              patch: AppProfilePatch(experimentalAFMF: true, afmfStrict: false),
              storePath: nil,
              json: false
          )
          && parsedAFMFShow == .show(target: "com.example.Game", storePath: "/tmp/p.json", json: true)
          && invalidAFMFRejected
          && afmfOnShowRejected)

    // 10. Per-app FPS cap & Game Mode persistence, legacy compatibility, env overrides, and CLI parsing.
    let pacingStoreURL = workDir.appendingPathComponent("pacing-profiles.json")
    let legacyNoPacingJSON = """
    {"schemaVersion":1,"profiles":[{"id":"com.example.LegacyPacing","displayName":"LegacyPacing","asyncPSO":true}]}
    """
    try legacyNoPacingJSON.data(using: .utf8)!.write(to: pacingStoreURL)
    let loadedLegacyPacing = try AppColdCacheConfig.load(from: pacingStoreURL)
    check("Legacy app-profiles.json decodes with nil fpsCap and nil gameMode",
          loadedLegacyPacing.count == 1
          && loadedLegacyPacing[0].fpsCap == nil
          && loadedLegacyPacing[0].gameMode == nil)

    let pacingUpserted = try AppColdCacheConfig.upsertTarget(
        "com.example.FastGame",
        patch: AppProfilePatch(fpsCap: 120, gameMode: true),
        in: pacingStoreURL
    )
    let pacingReloaded = try AppColdCacheConfig.find(target: "com.example.FastGame", in: pacingStoreURL)
    check("fpsCap and gameMode round-trip cleanly through app-profiles.json",
          pacingUpserted.profile.fpsCap == 120
          && pacingUpserted.profile.gameMode == true
          && pacingReloaded?.fpsCap == 120
          && pacingReloaded?.gameMode == true)

    let pacingCleared = try AppColdCacheConfig.upsertTarget(
        "com.example.FastGame",
        patch: AppProfilePatch(fpsCap: 0, gameMode: false),
        in: pacingStoreURL
    )
    check("fpsCap=0 clears cap to nil and gameMode=false persists cleanly",
          pacingCleared.profile.fpsCap == nil
          && pacingCleared.profile.gameMode == false)

    let pacingProfile = AppPerformanceProfile(
        id: "com.example.Paced",
        displayName: "Paced",
        fpsCap: 144,
        gameMode: true
    )
    let pacingEnv = AppColdCacheConfig.profileEnvironmentOverrides(for: pacingProfile, baseEnv: baseClean)
    let pacingKilledEnv = AppColdCacheConfig.profileEnvironmentOverrides(
        for: pacingProfile,
        baseEnv: ["GARNET_FPS_CAP": "0", "GARNET_GAME_MODE": "0"]
    )
    let clampedLow = AppPerformanceProfile(id: "com.example.Low", displayName: "Low", fpsCap: 5, gameMode: nil)
    let clampedHigh = AppPerformanceProfile(id: "com.example.High", displayName: "High", fpsCap: 5000, gameMode: nil)
    check("fpsCap/gameMode env overrides emit GARNET_FPS_CAP/GARNET_GAME_MODE and respect =0 kill-switches",
          pacingEnv["GARNET_FPS_CAP"] == "144"
          && pacingEnv["GARNET_GAME_MODE"] == "1"
          && pacingKilledEnv["GARNET_FPS_CAP"] == "0"
          && pacingKilledEnv["GARNET_GAME_MODE"] == "0"
          && clampedLow.fpsCap == 15
          && clampedHigh.fpsCap == 1000)

    let parsedPacingSet = try AppColdCacheConfig.parseAppProfileCLIArgs([
        "set", "com.example.FastGame", "--fps-cap=120", "--game-mode=on"
    ])
    let parsedPacingOff = try AppColdCacheConfig.parseAppProfileCLIArgs([
        "set", "com.example.FastGame", "--fps-cap", "off", "--game-mode=off"
    ])
    let invalidLowFps = (try? AppColdCacheConfig.parseAppProfileCLIArgs(["set", "com.example.FastGame", "--fps-cap=5"])) == nil
    let invalidHighFps = (try? AppColdCacheConfig.parseAppProfileCLIArgs(["set", "com.example.FastGame", "--fps-cap=5000"])) == nil
    let invalidStrFps = (try? AppColdCacheConfig.parseAppProfileCLIArgs(["set", "com.example.FastGame", "--fps-cap=abc"])) == nil
    let fpsOnListRejected = (try? AppColdCacheConfig.parseAppProfileCLIArgs(["list", "--fps-cap=60"])) == nil
    check("CLI parser supports --fps-cap and --game-mode while rejecting invalid values",
          parsedPacingSet == .set(
              target: "com.example.FastGame",
              patch: AppProfilePatch(fpsCap: 120, gameMode: true),
              storePath: nil,
              json: false
          )
          && parsedPacingOff == .set(
              target: "com.example.FastGame",
              patch: AppProfilePatch(fpsCap: 0, gameMode: false),
              storePath: nil,
              json: false
          )
          && invalidLowFps
          && invalidHighFps
          && invalidStrFps
          && fpsOnListRejected)
}
