import Foundation
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif
#if canImport(GarnetCore)
import GarnetCore
#endif

private final class FXPluginMockRunner: CommandRunning, @unchecked Sendable {
    var mode: String = "unsigned" // "unsigned", "adhoc", "developer-id", "amfi-anchor"

    func run(_ executable: String, arguments: [String], environment: [String: String]? = nil) -> CommandResult {
        guard executable == "/usr/bin/codesign" else {
            return CommandResult(exitCode: 0, stdout: "", stderr: "")
        }
        switch mode {
        case "amfi-anchor":
            return CommandResult(
                exitCode: 0,
                stdout: "",
                stderr: "Identifier=org.example.fg\nAuthority=Garnet Code Signing AMFIAnchor CA\nTeamIdentifier=not set\n"
            )
        case "developer-id":
            return CommandResult(
                exitCode: 0,
                stdout: "",
                stderr: "Identifier=com.thirdparty.fg\nAuthority=Developer ID Application: Example Corp (ABCD123456)\nTeamIdentifier=ABCD123456\n"
            )
        case "adhoc":
            return CommandResult(
                exitCode: 0,
                stdout: "",
                stderr: "Identifier=local.adhoc\nSignature=adhoc\nTeamIdentifier=not set\n"
            )
        default:
            return CommandResult(
                exitCode: 1,
                stdout: "",
                stderr: "code object is not signed at all\n"
            )
        }
    }
}

private func makeSyntheticMachODylib(cpuType: UInt32 = 0x01000007, fileType: UInt32 = 6) -> Data {
    var d = Data(count: 64)
    func putLE32(_ off: Int, _ v: UInt32) {
        d[off] = UInt8(v & 0xFF)
        d[off + 1] = UInt8((v >> 8) & 0xFF)
        d[off + 2] = UInt8((v >> 16) & 0xFF)
        d[off + 3] = UInt8((v >> 24) & 0xFF)
    }
    putLE32(0, 0xFEEDFACF) // MH_MAGIC_64
    putLE32(4, cpuType)
    putLE32(8, 3)
    putLE32(12, fileType)
    putLE32(16, 0)
    putLE32(20, 0)
    return d
}

private func makeSyntheticUniversalMachODylib() -> Data {
    let sliceX64 = makeSyntheticMachODylib(cpuType: 0x01000007, fileType: 6)
    let sliceArm = makeSyntheticMachODylib(cpuType: 0x0100000C, fileType: 6)
    let headerSize = 8 + 2 * 20
    let off0 = 64
    let off1 = off0 + sliceX64.count
    var d = Data(count: off1 + sliceArm.count)
    func putBE32(_ off: Int, _ v: UInt32) {
        d[off] = UInt8((v >> 24) & 0xFF)
        d[off + 1] = UInt8((v >> 16) & 0xFF)
        d[off + 2] = UInt8((v >> 8) & 0xFF)
        d[off + 3] = UInt8(v & 0xFF)
    }
    _ = headerSize
    putBE32(0, 0xCAFEBABE)
    putBE32(4, 2)
    // fat_arch 0 (x86_64)
    putBE32(8, 0x01000007)
    putBE32(12, 3)
    putBE32(16, UInt32(off0))
    putBE32(20, UInt32(sliceX64.count))
    putBE32(24, 12)
    // fat_arch 1 (arm64)
    putBE32(28, 0x0100000C)
    putBE32(32, 0)
    putBE32(36, UInt32(off1))
    putBE32(40, UInt32(sliceArm.count))
    putBE32(44, 12)
    d.replaceSubrange(off0..<(off0 + sliceX64.count), with: sliceX64)
    d.replaceSubrange(off1..<(off1 + sliceArm.count), with: sliceArm)
    return d
}

extension GarnetCoreTestsRunner {
    static func runFXPluginManagerTests(tempRoot: URL) throws {
        let fm = FileManager.default
        let fxRoot = tempRoot.appendingPathComponent("fx-plugin-tests", isDirectory: true)
        try fm.createDirectory(at: fxRoot, withIntermediateDirectories: true)

        // 1. FXConfig persistence and per-app override resolution
        let cfgURL = fxRoot.appendingPathComponent("fx-config.json")
        let cfg = FXConfig(
            upscaler: .fsr3,
            framegen: .mlfg,
            pluginId: "org.example.global-fg",
            appOverrides: [
                "com.example.game": FXAppOverride(upscaler: .apple, framegen: .plugin, pluginId: "org.example.custom-fg")
            ]
        )
        try FXPluginManager.saveFXConfig(cfg, configURL: cfgURL)
        let loadedCfg = try FXPluginManager.loadFXConfig(configURL: cfgURL)
        check("FXConfig round-trip preserves global defaults and per-app overrides", loadedCfg == cfg)

        let resGlobal = FXPluginManager.resolveConfig(loadedCfg, forApp: "com.other.app")
        check("FXConfig resolves global defaults when no app override matches",
              !resGlobal.matchedAppOverride && resGlobal.upscaler == .fsr3 && resGlobal.framegen == .mlfg && resGlobal.pluginId == "org.example.global-fg")

        let resApp = FXPluginManager.resolveConfig(loadedCfg, forApp: "COM.EXAMPLE.GAME")
        check("FXConfig resolves per-app override case-insensitively",
              resApp.matchedAppOverride && resApp.upscaler == .apple && resApp.framegen == .plugin && resApp.pluginId == "org.example.custom-fg")

        // Symlink config refusal
        let symCfg = fxRoot.appendingPathComponent("sym-fx-config.json")
        try fm.createSymbolicLink(at: symCfg, withDestinationURL: cfgURL)
        var symThrew = false
        do { _ = try FXPluginManager.loadFXConfig(configURL: symCfg) } catch FXPluginError.symlinkRefused(_) { symThrew = true }
        check("FXConfig load refuses symbolic link", symThrew)

        // 2. Pure Swift Mach-O parser (thin x86_64, universal x86_64+arm64, non-dylib executable)
        let thinInfo = FXPluginManager.parseMachODylibHeader(data: makeSyntheticMachODylib())
        check("Mach-O parser accepts thin 64-bit x86_64 MH_DYLIB",
              thinInfo.isValidDylib && thinInfo.hasX86_64 && thinInfo.architectures == ["x86_64"])

        let fatInfo = FXPluginManager.parseMachODylibHeader(data: makeSyntheticUniversalMachODylib())
        check("Mach-O parser accepts universal x86_64+arm64 MH_DYLIB",
              fatInfo.isValidDylib && fatInfo.hasX86_64 && fatInfo.architectures.contains("x86_64") && fatInfo.architectures.contains("arm64"))

        let execInfo = FXPluginManager.parseMachODylibHeader(data: makeSyntheticMachODylib(fileType: 2))
        check("Mach-O parser rejects MH_EXECUTE as non-dylib", !execInfo.isValidDylib)

        // 3. Compatibility badge classification
        check("AMFIAnchor CA signature maps to All Apps (AMFIAnchor)",
              FXPluginManager.classifyCompatibilityBadge(signed: true, adHoc: false, authorities: ["Garnet Code Signing AMFIAnchor CA"]) == .allAppsAMFIAnchor)
        check("Garnet Release Code Signing maps to All Apps (AMFIAnchor)",
              FXPluginManager.classifyCompatibilityBadge(signed: true, adHoc: false, authorities: ["Garnet Release Code Signing"]) == .allAppsAMFIAnchor)
        check("Garnet Release Software Signing maps to All Apps (AMFIAnchor)",
              FXPluginManager.classifyCompatibilityBadge(signed: true, adHoc: false, authorities: ["Garnet Release Software Signing"]) == .allAppsAMFIAnchor)
        check("Ad-hoc signature maps to Steam / CrossOver / Non-LV Apps",
              FXPluginManager.classifyCompatibilityBadge(signed: true, adHoc: true, authorities: []) == .nonLVAppsOnly)
        check("Third-party Developer ID maps to Steam / CrossOver / Non-LV Apps",
              FXPluginManager.classifyCompatibilityBadge(signed: true, adHoc: false, authorities: ["Developer ID Application: Example"]) == .nonLVAppsOnly)
        check("Unsigned binary maps to Steam / CrossOver / Non-LV Apps",
              FXPluginManager.classifyCompatibilityBadge(signed: false, adHoc: false, authorities: []) == .nonLVAppsOnly)

        // 4. .garnetfx bundle static precheck, SHA-256 mismatch rejection, install, list, remove
        let srcBundle = fxRoot.appendingPathComponent("src-valid.garnetfx", isDirectory: true)
        let macOSDir = srcBundle.appendingPathComponent("Contents/MacOS", isDirectory: true)
        try fm.createDirectory(at: macOSDir, withIntermediateDirectories: true)
        let dylibURL = macOSDir.appendingPathComponent("libexample_fg.dylib")
        let dylibData = makeSyntheticMachODylib()
        try dylibData.write(to: dylibURL)
        let dylibSha = sha256Hex(dylibData)

        let manifest = FXPluginManifest(
            pluginId: "org.example.test-fg",
            displayName: "Example Test FG",
            version: "1.2.3",
            vendor: "Garnet Tests",
            library: "Contents/MacOS/libexample_fg.dylib",
            sha256: dylibSha,
            interfaces: ["garnet.framegen.v1"],
            capabilities: ["engine_assisted", "color_only", "fp16_hdr"]
        )
        let enc = JSONEncoder()
        enc.outputFormatting = [.prettyPrinted, .sortedKeys]
        try enc.encode(manifest).write(to: srcBundle.appendingPathComponent("Contents/manifest.json"))

        let mockRunner = FXPluginMockRunner()
        mockRunner.mode = "amfi-anchor"
        let inspection = try FXPluginManager.staticPrecheck(at: srcBundle, runner: mockRunner)
        check("Static precheck verifies manifest, SHA-256, Mach-O, and AMFIAnchor badge",
              !inspection.isBareDylib && inspection.sha256 == dylibSha &&
              inspection.machO.isValidDylib && inspection.signature.compatibilityBadge == .allAppsAMFIAnchor)

        // Tamper with binary and confirm SHA-256 mismatch rejection
        var tampered = dylibData
        tampered[40] ^= 0xFF
        try tampered.write(to: dylibURL)
        var shaFailed = false
        do { _ = try FXPluginManager.staticPrecheck(at: srcBundle, runner: mockRunner) } catch FXPluginError.sha256Mismatch(_, _) { shaFailed = true }
        check("Static precheck rejects SHA-256 mismatch", shaFailed)
        try dylibData.write(to: dylibURL) // restore

        let pluginsDir = fxRoot.appendingPathComponent("Plugins", isDirectory: true)
        let installed = try FXPluginManager.installPlugin(from: srcBundle, pluginsDir: pluginsDir, runner: mockRunner)
        check("Install copies .garnetfx bundle and verifies SHA-256",
              installed.manifest.pluginId == "org.example.test-fg" && installed.sha256Verified)

        // 5. Bare .dylib import auto-wraps into <plugin_id>.garnetfx with manifest + SHA-256
        let bareDylib = fxRoot.appendingPathComponent("libmy_custom_fg.dylib")
        try dylibData.write(to: bareDylib)
        mockRunner.mode = "adhoc"
        let wrapped = try FXPluginManager.installPlugin(from: bareDylib, pluginsDir: pluginsDir, runner: mockRunner)
        check("Bare .dylib import auto-wraps into .garnetfx bundle with computed SHA-256 and Non-LV badge",
              wrapped.manifest.pluginId.hasPrefix("local.imported.") &&
              wrapped.sha256Verified &&
              wrapped.signature.compatibilityBadge == .nonLVAppsOnly &&
              fm.fileExists(atPath: URL(fileURLWithPath: wrapped.bundlePath).appendingPathComponent("Contents/manifest.json").path))

        // 6. Quarantine detection blocks install unless trustQuarantine == true;
        // confirmed install stages -> clears quarantine on stage -> probes staged copy ->
        // writes real probe plugin_id & XML-escaped Info.plist -> commits atomically.
        let qDylib = fxRoot.appendingPathComponent("libquarantined_fg.dylib")
        try dylibData.write(to: qDylib)
        let qVal = Array("0081;65f00000;Safari;".utf8)
        #if canImport(Darwin)
        let qSet = setxattr(qDylib.path, "com.apple.quarantine", qVal, qVal.count, 0, XATTR_NOFOLLOW) == 0
        #elseif canImport(Glibc)
        let qSet = lsetxattr(qDylib.path, "user.com.apple.quarantine", qVal, qVal.count, 0) == 0
        #else
        let qSet = false
        #endif
        if qSet {
            var neededConfirm = false
            do {
                _ = try FXPluginManager.installPlugin(from: qDylib, pluginsDir: pluginsDir, trustQuarantine: false, runner: mockRunner)
            } catch FXPluginError.quarantineConfirmationRequired(_) {
                neededConfirm = true
            }
            check("Quarantined plugin requires explicit confirmation before install", neededConfirm)

            var stagedWasClearedBeforeProbe = false
            let trusted = try FXPluginManager.installPlugin(
                from: qDylib,
                pluginsDir: pluginsDir,
                trustQuarantine: true,
                probeHandler: { stagedURL in
                    stagedWasClearedBeforeProbe = !FXPluginManager.hasQuarantineAttribute(at: stagedURL)
                    return FXPluginProbeResult(
                        ok: true,
                        pluginId: "org.example.real-bare-fg",
                        displayName: "Fast & Crisp <FG>",
                        version: "2.1.0",
                        vendor: "Example & Co",
                        abiVersion: 1,
                        interfaces: ["garnet.framegen.v1"],
                        capabilities: ["engine_assisted", "color_only"],
                        requiredHostFeatures: 1 << 9,
                        sha256: dylibSha,
                        hasQuarantine: false,
                        compatibilityBadge: .nonLVAppsOnly,
                        error: nil
                    )
                },
                runner: mockRunner
            )
            let plistURL = URL(fileURLWithPath: trusted.bundlePath).appendingPathComponent("Contents/Info.plist")
            let plistData = try Data(contentsOf: plistURL)
            let plistObj = try PropertyListSerialization.propertyList(from: plistData, options: [], format: nil) as? [String: Any]
            check("Quarantined bare .dylib stage->clear->probe->manifest preserves probe plugin_id and XML-escaped Info.plist",
                  stagedWasClearedBeforeProbe &&
                  trusted.manifest.pluginId == "org.example.real-bare-fg" &&
                  (plistObj?["CFBundleName"] as? String) == "Fast & Crisp <FG>" &&
                  !trusted.hasQuarantine &&
                  FXPluginManager.hasQuarantineAttribute(at: qDylib))
        }

        // 6b. Failed probe must abort install and leave zero bundle or staging leftovers
        let badProbeDylib = fxRoot.appendingPathComponent("libbroken_probe_fg.dylib")
        try dylibData.write(to: badProbeDylib)
        var probeRejected = false
        do {
            _ = try FXPluginManager.installPlugin(
                from: badProbeDylib,
                pluginsDir: pluginsDir,
                probeHandler: { _ in
                    FXPluginProbeResult(
                        ok: false,
                        pluginId: "",
                        displayName: "Broken",
                        version: "",
                        vendor: "",
                        abiVersion: 0,
                        interfaces: [],
                        capabilities: [],
                        requiredHostFeatures: 0,
                        sha256: dylibSha,
                        hasQuarantine: false,
                        compatibilityBadge: .nonLVAppsOnly,
                        error: "missing garnet_plugin_get_entry_v1"
                    )
                },
                runner: mockRunner
            )
        } catch FXPluginError.probeFailed(_) {
            probeRejected = true
        }
        let dirItemsAfterFail = (try? fm.contentsOfDirectory(atPath: pluginsDir.path)) ?? []
        check("Failed probe aborts install with no committed bundle or staging leftovers",
              probeRejected &&
              !dirItemsAfterFail.contains(where: { $0.hasPrefix(".stage-") || $0.contains("broken_probe") }))

        // 6c. Intermediate symlink segment in manifest.library is refused by staticPrecheck
        let symSegBundle = fxRoot.appendingPathComponent("sym-seg.garnetfx", isDirectory: true)
        let realSub = fxRoot.appendingPathComponent("external-sub", isDirectory: true)
        try fm.createDirectory(at: symSegBundle.appendingPathComponent("Contents/MacOS"), withIntermediateDirectories: true)
        try fm.createDirectory(at: realSub, withIntermediateDirectories: true)
        try dylibData.write(to: realSub.appendingPathComponent("libsub.dylib"))
        try fm.createSymbolicLink(
            at: symSegBundle.appendingPathComponent("Contents/MacOS/sub"),
            withDestinationURL: realSub
        )
        let symManifest = FXPluginManifest(
            pluginId: "org.example.sym-seg",
            displayName: "Symlink Segment",
            version: "1.0.0",
            vendor: "Garnet Tests",
            library: "Contents/MacOS/sub/libsub.dylib",
            sha256: dylibSha,
            interfaces: ["garnet.framegen.v1"],
            capabilities: []
        )
        try enc.encode(symManifest).write(to: symSegBundle.appendingPathComponent("Contents/manifest.json"))
        var symSegThrew = false
        do { _ = try FXPluginManager.staticPrecheck(at: symSegBundle, runner: mockRunner) } catch FXPluginError.symlinkRefused(_) { symSegThrew = true }
        check("Static precheck rejects symlink in intermediate manifest.library directory", symSegThrew)

        // 7. List & remove installed plugins
        let listed = FXPluginManager.listInstalledPlugins(pluginsDir: pluginsDir, runner: mockRunner)
        check("listInstalledPlugins enumerates installed .garnetfx bundles", listed.count >= 2)
        try FXPluginManager.removePlugin(id: "org.example.test-fg", pluginsDir: pluginsDir)
        let afterRemove = FXPluginManager.listInstalledPlugins(pluginsDir: pluginsDir, runner: mockRunner)
        check("removePlugin deletes bundle cleanly", !afterRemove.contains(where: { $0.manifest.pluginId == "org.example.test-fg" }))
    }
}
