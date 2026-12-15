import Foundation
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif

public struct InstallOptions: Sendable {
    public let installVulkanICD: Bool
    public let dryRun: Bool
    public let verifyCodeSignatures: Bool
    public let allowNonRootSandbox: Bool
    public let selfContainedCLIURL: URL?
    public let allowExperimentalNavi48: Bool
    public let installMode: OpenCoreInstallMode

    public init(
        installVulkanICD: Bool = true,
        dryRun: Bool = false,
        verifyCodeSignatures: Bool = true,
        allowNonRootSandbox: Bool = false,
        selfContainedCLIURL: URL? = nil,
        allowExperimentalNavi48: Bool = false,
        installMode: OpenCoreInstallMode = .auxkc
    ) {
        self.installVulkanICD = installVulkanICD
        self.dryRun = dryRun
        self.verifyCodeSignatures = verifyCodeSignatures
        self.allowNonRootSandbox = allowNonRootSandbox
        self.selfContainedCLIURL = selfContainedCLIURL
        self.allowExperimentalNavi48 = allowExperimentalNavi48
        self.installMode = installMode
    }

    public static func resolveInstallVulkanICD(withVulkan: Bool, withoutVulkan: Bool) -> Bool? {
        if withVulkan && withoutVulkan { return nil }
        return !withoutVulkan
    }
}

public struct UninstallOptions: Sendable {
    public let removeDenylist: Bool
    public let dryRun: Bool
    public let allowNonRootSandbox: Bool
    public let skipRecoveryDaemonBootout: Bool

    public init(
        removeDenylist: Bool = false,
        dryRun: Bool = false,
        allowNonRootSandbox: Bool = false,
        skipRecoveryDaemonBootout: Bool = false
    ) {
        self.removeDenylist = removeDenylist
        self.dryRun = dryRun
        self.allowNonRootSandbox = allowNonRootSandbox
        self.skipRecoveryDaemonBootout = skipRecoveryDaemonBootout
    }
}

public struct AuxKCForeignKext: Codable, Equatable, Sendable {
    public let bundleID: String
    public let bundlePath: String
}

public struct InstallPlanResult: Codable, Equatable, Sendable {
    public let executed: Bool
    public let dryRun: Bool
    public let installMode: OpenCoreInstallMode
    public let payloadVersion: String
    public let matchedLayoutId: String
    public let matchedShortId: String
    public let matchedVariantRelPath: String
    public let preservedForeignAuxKexts: [AuxKCForeignKext]
    public let plannedPaths: [String]
    public let vulkanICDInstalled: Bool
    public let vaDriverInstalled: Bool
    public let zinkGLBundleInstalled: Bool
    public let denylistPreservedOnUpgrade: Bool
    public let firmwareStagedCount: Int
    public let legacyAuxKCKextsDetected: Bool
    public let mediaExtension: MediaExtensionStatus?
    public let backupDirectory: String?
    public let message: String

    public init(
        executed: Bool,
        dryRun: Bool,
        installMode: OpenCoreInstallMode = .auxkc,
        payloadVersion: String,
        matchedLayoutId: String,
        matchedShortId: String,
        matchedVariantRelPath: String,
        preservedForeignAuxKexts: [AuxKCForeignKext],
        plannedPaths: [String],
        vulkanICDInstalled: Bool,
        vaDriverInstalled: Bool = false,
        zinkGLBundleInstalled: Bool = false,
        denylistPreservedOnUpgrade: Bool,
        firmwareStagedCount: Int = 0,
        legacyAuxKCKextsDetected: Bool = false,
        mediaExtension: MediaExtensionStatus? = nil,
        backupDirectory: String?,
        message: String
    ) {
        self.executed = executed
        self.dryRun = dryRun
        self.installMode = installMode
        self.payloadVersion = payloadVersion
        self.matchedLayoutId = matchedLayoutId
        self.matchedShortId = matchedShortId
        self.matchedVariantRelPath = matchedVariantRelPath
        self.preservedForeignAuxKexts = preservedForeignAuxKexts
        self.plannedPaths = plannedPaths
        self.vulkanICDInstalled = vulkanICDInstalled
        self.vaDriverInstalled = vaDriverInstalled
        self.zinkGLBundleInstalled = zinkGLBundleInstalled
        self.denylistPreservedOnUpgrade = denylistPreservedOnUpgrade
        self.firmwareStagedCount = firmwareStagedCount
        self.legacyAuxKCKextsDetected = legacyAuxKCKextsDetected
        self.mediaExtension = mediaExtension
        self.backupDirectory = backupDirectory
        self.message = message
    }
}

public struct UninstallPlanResult: Codable, Equatable, Sendable {
    public let executed: Bool
    public let dryRun: Bool
    public let removedPaths: [String]
    public let preservedDenylist: Bool
    public let preservedForeignAuxKexts: [AuxKCForeignKext]
    public let auxKCRemoved: Bool
    public let backupDirectory: String?
    public let message: String
}

public struct RebuildAuxOptions: Sendable {
    public let dryRun: Bool
    public let allowNonRootSandbox: Bool

    public init(
        dryRun: Bool = false,
        allowNonRootSandbox: Bool = false
    ) {
        self.dryRun = dryRun
        self.allowNonRootSandbox = allowNonRootSandbox
    }
}

public struct RebuildAuxResult: Codable, Equatable, Sendable {
    public let executed: Bool
    public let dryRun: Bool
    public let verifiedLayoutId: String?
    public let verifiedShortId: String?
    public let preservedForeignAuxKexts: [AuxKCForeignKext]
    public let backupDirectory: String?
    public let auxKCPath: String
    public let diagnostics: [String]
    public let message: String
}

public enum SystemInstallError: Error, CustomStringConvertible {
    case preflightFailed(String)
    case payloadInvalid(String)
    case permissionDenied(String)
    case symlinkRefused(String)
    case kmutilFailed(String)
    case transactionFailed(String)

    public var description: String {
        switch self {
        case .preflightFailed(let m): return "Preflight blocked install: \(m)"
        case .payloadInvalid(let m): return "Payload verification failed: \(m)"
        case .permissionDenied(let m): return "Administrator privileges required: \(m)"
        case .symlinkRefused(let m): return "Refusing symbolic-link target path: \(m)"
        case .kmutilFailed(let m): return "AuxKC rebuild/verification failed: \(m)"
        case .transactionFailed(let m): return "System disk transaction failed (rolled back): \(m)"
        }
    }
}

public enum SystemDiskInstaller {
    public static let garnetBundleID = "org.garnet.driver"
    public static let accelBundleID = "org.garnet.accel"

    // Matches AUX_OURS in tools/rdna4/deploy-common.sh
    public static let ourAuxKCBundleIDs: Set<String> = [
        "org.garnet.accel",
        "org.garnet.driver",
        "com.rdna4.accelprobe",
        "com.hackintosh.RDNA4FB",
        "com.rdna4.bringup",
        "com.navi48.accelprobe",
        "com.navi48.bringup"
    ]

    public static let auxKCPath = GarnetPaths.auxKCPath
    public static let extensionsDir = GarnetPaths.extensionsDir
    public static let gpuBundlesDir = GarnetPaths.gpuBundlesDir
    public static let launchDaemonsDir = GarnetPaths.launchDaemonsDir
    public static let nativeSupportDir = GarnetPaths.nativeSupportDir
    public static let vulkanICDDir = GarnetPaths.vulkanICDDir
    public static let vulkanICDPath = GarnetPaths.vulkanICDPath
    public static let radvAppBinPath = GarnetPaths.radvAppBinPath
    public static let afmfPayloadRelDir = "optional/afmf"
    public static let afmfDylibPath = "\(GarnetPaths.usrLocalLibDir)/libgarnet_afmf_layer.dylib"
    public static let afmfLayerManifestPath = GarnetPaths.vulkanAFMFLayerPath

    private static let legacyDaemonLabels: [String] = [
        "com.garnet.native",
        "com.garnet.native-translate",
        "com.garnet.recovery",
        "com.rdna4.native",
        "com.rdna4.native-translate",
        "com.navi48.native",
        "com.navi48.native-translate"
    ]

    private static let retiredSystemPaths: [String] = [
        "/Library/LaunchDaemons/com.garnet.native.plist",
        GarnetPaths.nativeTranslateDaemonPath,
        "\(nativeSupportDir)/activate-native.sh",
        "\(nativeSupportDir)/publish-metal",
        "\(nativeSupportDir)/native-translate",
        "/Library/Extensions/RDNA4Accel.kext",
        "/Library/Extensions/RDNA4Bringup.kext",
        "/Library/Extensions/RDNA4FB.kext",
        "/Library/Extensions/Navi48Accel.kext",
        "/Library/Extensions/Navi48Bringup.kext",
        "/Library/Extensions/Navi48FB.kext",
        "/Library/GPUBundles/RDNA4Metal.bundle",
        "/Library/GPUBundles/Navi48Metal.bundle",
        "/Library/LaunchDaemons/com.rdna4.native.plist",
        "/Library/LaunchDaemons/com.rdna4.native-translate.plist",
        "/Library/LaunchDaemons/com.navi48.native.plist",
        "/Library/LaunchDaemons/com.navi48.native-translate.plist"
    ]

    private static let nativeSupportFiles: [String] = [
        "recover-uninstall.sh",
        "deploy-common.sh",
        "garnettest",
        "native-bundle-check",
        "mtlprobe-direct",
        "MANIFEST.txt",
        "layout-fingerprint.json",
        "LICENSE.amdgpu",
        "default-app-denylist.txt"
    ]

    /// Removes retired native-translate sockets and legacy rdna4m temp artifacts (skipping symlinks).
    private static func removeLegacyTranslateSockets(env: HostEnvironment) {
        let fm = FileManager.default
        let dirs = ["/private/tmp", "/private/var/tmp"]
        let prefixes = ["garnet-translate", "rdna4m-"]
        for dir in dirs {
            let dirURL = env.url(forSystemPath: dir)
            guard let items = try? fm.contentsOfDirectory(atPath: dirURL.path) else { continue }
            for name in items {
                guard prefixes.contains(where: { name.hasPrefix($0) }) else { continue }
                let itemURL = dirURL.appendingPathComponent(name)
                if let attrs = try? fm.attributesOfItem(atPath: itemURL.path),
                   (attrs[.type] as? FileAttributeType) == .typeSymbolicLink {
                    continue
                }
                try? fm.removeItem(at: itemURL)
            }
        }
    }

    public static func bootoutLabelsForUninstall(
        skipRecoveryDaemonBootout: Bool,
        environment: [String: String] = ProcessInfo.processInfo.environment
    ) -> [String] {
        let skipRecovery = skipRecoveryDaemonBootout || environment["GARNET_RECOVERY_DAEMON"] == "1"
        return legacyDaemonLabels.filter { !($0 == "com.garnet.recovery" && skipRecovery) }
    }

    /// Ensures com.garnet.native-translate.plist does not unconditionally auto-start under
    /// ABI v4 in-process translation; activates only when /private/tmp/garnet-noinproc exists.
    public static func enforceOnDemandNativeTranslatePlist(_ data: Data) -> Data {
        guard let obj = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil),
              var dict = obj as? [String: Any] else {
            return data
        }
        var changed = false
        if (dict["RunAtLoad"] as? Bool) == true {
            dict["RunAtLoad"] = false
            changed = true
        }
        if !(dict["KeepAlive"] is [String: Any]), (dict["KeepAlive"] as? Bool) == true {
            dict["KeepAlive"] = [
                "PathState": [
                    GarnetPaths.nativeTranslateNoInprocPath: true
                ]
            ]
            changed = true
        }
        guard changed,
              let serialized = try? PropertyListSerialization.data(fromPropertyList: dict, format: .xml, options: 0) else {
            return data
        }
        return serialized
    }

    private static func inspectAuxKCState(
        env: HostEnvironment,
        allowUnreadableInDryRun: Bool = false
    ) throws -> (hasGarnetOrRetired: Bool, foreignKexts: [AuxKCForeignKext]) {
        let auxURL = env.url(forSystemPath: auxKCPath)
        let fm = FileManager.default
        guard fm.fileExists(atPath: auxURL.path) else {
            return (false, [])
        }
        try assertNotSymlink(url: auxURL)
        if allowUnreadableInDryRun && env.effectiveUID != 0 && env.sysRoot.path == "/" && !fm.isReadableFile(atPath: auxURL.path) {
            return (false, [])
        }

        let inspectRes = env.runner.run("/usr/bin/kmutil", [
            "inspect", "-A", auxURL.path, "--show-prelink-info", "--no-header"
        ])
        if inspectRes.exitCode != 0 {
            if allowUnreadableInDryRun && env.effectiveUID != 0 {
                return (false, [])
            }
            throw SystemInstallError.kmutilFailed("kmutil inspect \(auxURL.path) exited \(inspectRes.exitCode): \(inspectRes.stderr)")
        }

        let entries = try parsePrelinkInfoEntries(from: inspectRes.stdout)
        var hasGarnetOrRetired = false
        var result: [AuxKCForeignKext] = []
        var seenIDs: Set<String> = []
        for (bundleID, bundlePath) in entries {
            if ourAuxKCBundleIDs.contains(bundleID) {
                hasGarnetOrRetired = true
                continue
            }
            if !seenIDs.insert(bundleID).inserted { continue }
            let resolvedURL = resolveForeignKextURL(bundlePath, env: env)
            var isDir: ObjCBool = false
            guard fm.fileExists(atPath: resolvedURL.path, isDirectory: &isDir), isDir.boolValue else {
                throw SystemInstallError.kmutilFailed("Foreign AuxKC kext missing or not a directory: \(bundleID) at \(bundlePath)")
            }
            try assertNotSymlink(url: resolvedURL)
            result.append(AuxKCForeignKext(bundleID: bundleID, bundlePath: bundlePath))
        }
        return (hasGarnetOrRetired, result)
    }

    public static func inspectAuxKCForeignKexts(env: HostEnvironment, allowUnreadableInDryRun: Bool = false) throws -> [AuxKCForeignKext] {
        try inspectAuxKCState(env: env, allowUnreadableInDryRun: allowUnreadableInDryRun).foreignKexts
    }

    private static func auxKCContainsGarnetKexts(env: HostEnvironment) -> Bool {
        let auxURL = env.url(forSystemPath: auxKCPath)
        let fm = FileManager.default
        guard fm.fileExists(atPath: auxURL.path) else { return false }
        var st = stat()
        guard lstat(auxURL.path, &st) == 0, (st.st_mode & S_IFMT) != S_IFLNK else { return false }
        if env.effectiveUID != 0 && env.sysRoot.path == "/" && !fm.isReadableFile(atPath: auxURL.path) {
            return false
        }
        let inspectRes = env.runner.run("/usr/bin/kmutil", [
            "inspect", "-A", auxURL.path, "--show-prelink-info", "--no-header"
        ])
        guard inspectRes.exitCode == 0,
              let entries = try? parsePrelinkInfoEntries(from: inspectRes.stdout) else {
            return false
        }
        return entries.contains { ourAuxKCBundleIDs.contains($0.bundleID) }
    }

    /// Pure decision helper for inferring whether a host uses Full SIP BootKC or AuxKC mode.
    public static func detectInstalledMode(
        bootKCLateBindArmed: Bool,
        hasLEGarnetKext: Bool,
        hasLEAccelKext: Bool,
        hasExternalFirmwareManifest: Bool,
        hasGarnetInAuxKC: Bool
    ) -> OpenCoreInstallMode {
        if bootKCLateBindArmed {
            return .bootkc
        }
        if !hasLEGarnetKext && !hasLEAccelKext && hasExternalFirmwareManifest && !hasGarnetInAuxKC {
            return .bootkc
        }
        return .auxkc
    }

    /// Probes live IORegistry (`Garnet,BootKCLateBind`) and installed system paths to detect
    /// an active BootKC installation before defaulting to `.auxkc`.
    public static func detectInstalledMode(env: HostEnvironment) -> OpenCoreInstallMode {
        let bootKCLateBindArmed = env.readBootKCLateBindArmed()
        if bootKCLateBindArmed {
            return .bootkc
        }
        let fm = FileManager.default
        let hasLEGarnet = fm.fileExists(atPath: env.url(forSystemPath: "\(extensionsDir)/Garnet.kext").path)
        let hasLEAccel = fm.fileExists(atPath: env.url(forSystemPath: "\(extensionsDir)/GarnetAccel.kext").path)
        let hasFwManifest = fm.fileExists(atPath: env.url(forSystemPath: GarnetPaths.firmwareManifestPath).path)
        let hasGarnetInAuxKC = (!hasLEGarnet && !hasLEAccel && hasFwManifest)
            ? auxKCContainsGarnetKexts(env: env)
            : false
        return detectInstalledMode(
            bootKCLateBindArmed: bootKCLateBindArmed,
            hasLEGarnetKext: hasLEGarnet,
            hasLEAccelKext: hasLEAccel,
            hasExternalFirmwareManifest: hasFwManifest,
            hasGarnetInAuxKC: hasGarnetInAuxKC
        )
    }

    /// Resolves CLI `--mode` (always honoring explicit values; auto-selecting `.bootkc` when omitted
    /// on a detected BootKC host). Returns `nil` for unrecognized explicit values.
    public static func resolveCLIInstallMode(
        explicitModeArg: String?,
        env: HostEnvironment
    ) -> (mode: OpenCoreInstallMode, autoDetected: Bool)? {
        if let explicitModeArg {
            guard let parsed = OpenCoreInstallMode.parseCLI(explicitModeArg) else {
                return nil
            }
            return (parsed, false)
        }
        let detected = detectInstalledMode(env: env)
        return (detected, detected == .bootkc)
    }

    public static func parsePrelinkInfoEntries(from rawOutput: String) throws -> [(bundleID: String, bundlePath: String)] {
        guard let xmlStart = rawOutput.range(of: "<?xml") ?? rawOutput.range(of: "<plist") else {
            throw SystemInstallError.kmutilFailed("kmutil --show-prelink-info output did not contain XML plist")
        }
        let xmlSlice: Substring
        if let xmlEnd = rawOutput.range(of: "</plist>", options: .backwards, range: xmlStart.lowerBound..<rawOutput.endIndex) {
            xmlSlice = rawOutput[xmlStart.lowerBound..<xmlEnd.upperBound]
        } else {
            xmlSlice = rawOutput[xmlStart.lowerBound...]
        }
        let xmlText = String(xmlSlice).replacingOccurrences(of: "\0", with: "")
        guard let data = xmlText.data(using: .utf8) else {
            throw SystemInstallError.kmutilFailed("Cannot decode prelink info UTF-8")
        }
        let obj = try PropertyListSerialization.propertyList(from: data, options: [], format: nil)
        guard let root = obj as? [String: Any],
              let arr = root["_PrelinkInfoDictionary"] as? [[String: Any]] else {
            throw SystemInstallError.kmutilFailed("Missing _PrelinkInfoDictionary array in kmutil inspect output")
        }
        var items: [(String, String)] = []
        for item in arr {
            guard let bid = item["CFBundleIdentifier"] as? String, !bid.isEmpty,
                  let bpath = item["_PrelinkBundlePath"] as? String, !bpath.isEmpty else {
                continue
            }
            items.append((bid, bpath))
        }
        return items
    }

    /// Atomically swaps two existing non-symlink directories using renamex_np(RENAME_SWAP).
    public static func swapDirectories(at pathA: String, with pathB: String) throws {
        for p in [pathA, pathB] {
            var st = stat()
            guard lstat(p, &st) == 0 else {
                throw SystemInstallError.transactionFailed("swap-dir target does not exist: \(p)")
            }
            guard (st.st_mode & S_IFMT) == S_IFDIR else {
                throw SystemInstallError.transactionFailed("swap-dir target must be a regular directory (not symlink/file): \(p)")
            }
        }
        #if canImport(Darwin)
        if renamex_np(pathA, pathB, UInt32(RENAME_SWAP)) != 0 {
            let err = errno
            throw SystemInstallError.transactionFailed("renamex_np(RENAME_SWAP) failed for \(pathA) <-> \(pathB): \(String(cString: strerror(err))) (errno=\(err))")
        }
        #else
        throw SystemInstallError.transactionFailed("renamex_np(RENAME_SWAP) is only supported on macOS")
        #endif
    }

    /// Runtime probe for the BSD SF_RESTRICTED flag on an existing GPUBundle and its Contents/.
    /// Returns true if either path is missing, unreadable, a symlink, or carries SF_RESTRICTED.
    public static func bundleSubtreeIsRestricted(at bundlePath: String) -> Bool {
        let contentsPath = (bundlePath as NSString).appendingPathComponent("Contents")
        for p in [bundlePath, contentsPath] {
            var st = stat()
            guard lstat(p, &st) == 0, (st.st_mode & S_IFMT) == S_IFDIR else {
                return true
            }
            #if canImport(Darwin)
            if (st.st_flags & UInt32(SF_RESTRICTED)) != 0 {
                return true
            }
            #else
            return true
            #endif
        }
        return false
    }

    /// Fails closed before mutating /Library/GPUBundles (SF_RESTRICTED) on live "/" when
    /// SIP Filesystem Protections (CSR_ALLOW_UNRESTRICTED_FS, bit 0x2) are still enabled.
    /// Creation or deletion of a top-level bundle always requires FS unlock; an in-place
    /// upgrade of an existing bundle is allowed without FS unlock only when runtime probing
    /// proves neither the bundle nor its Contents/ directory carries SF_RESTRICTED.
    /// Test sysroots (env.sysRoot.path != "/") are never blocked by host SIP.
    public static func checkGPUBundlesSIPWritable(
        env: HostEnvironment,
        targetPaths: [String],
        operation: String,
        sip: SIPStatusInfo? = nil
    ) throws {
        guard env.sysRoot.path == "/" else { return }
        let protectedTargets = targetPaths.filter { $0 == gpuBundlesDir || $0.hasPrefix("\(gpuBundlesDir)/") }
        guard !protectedTargets.isEmpty else { return }
        let isDelete = operation.lowercased().contains("uninstall") || operation.lowercased().contains("remove")
        let needsFSUnlock: Bool = {
            if isDelete { return true }
            for path in protectedTargets {
                if path == gpuBundlesDir || bundleSubtreeIsRestricted(at: path) {
                    return true
                }
            }
            return false
        }()
        guard needsFSUnlock else { return }
        let effectiveSIP = sip ?? env.readSIPStatus()
        guard effectiveSIP.filesystemProtectionsDisabled else {
            let names = protectedTargets.map { URL(fileURLWithPath: $0).lastPathComponent }.joined(separator: ", ")
            throw SystemInstallError.preflightFailed(
                "Full SIP protects /Library/GPUBundles (SF_RESTRICTED) and blocks \(operation) of \(names). Temporarily disable Filesystem Protections (csr-active-config 0x0002 or 0x0003, or macOS Recovery) before installing, upgrading, or uninstalling, then re-lock SIP to 0x00000000 for daily BootKC use (\(effectiveSIP.detail))."
            )
        }
    }

    public static func install(payloadURL: URL, options: InstallOptions, env: HostEnvironment) throws -> InstallPlanResult {
        let isSandbox = env.sysRoot.path != "/"
        let useSigVerify = options.verifyCodeSignatures

        let verified: VerifiedPayloadInfo
        do {
            verified = try PayloadVerifier.verify(
                payloadURL: payloadURL,
                runner: env.runner,
                verifyCodeSignatures: useSigVerify
            )
        } catch {
            throw SystemInstallError.payloadInvalid("\(error)")
        }

        let isBootKC = (options.installMode == .bootkc)
        let preflight = PreflightChecker.run(
            env: env,
            payloadURL: payloadURL,
            targetSilicon: verified.targetSilicon,
            installMode: options.installMode
        )
        // On live "/", BootKC still requires Filesystem Protections disabled (0x0002 or 0x0003)
        // because /Library/GPUBundles is SF_RESTRICTED; test sysroots stay unaffected by host SIP.
        let preflightReady = (isBootKC && isSandbox)
            ? (preflight.overallStatus != .blocked)
            : preflight.canInstall
        if !preflightReady {
            let reasons = preflight.checks
                .filter {
                    !$0.passed
                        && !(isBootKC && $0.name == "KernelCollection Layout")
                        && !(isBootKC && isSandbox && $0.name == "SIP / AuxKC Policy")
                }
                .map { "\($0.name): \($0.detail)" }
                .joined(separator: "; ")
            throw SystemInstallError.preflightFailed(reasons.isEmpty ? "Preflight did not return ready" : reasons)
        }
        if preflight.requiresExperimentalNavi48Ack && !options.allowExperimentalNavi48 {
            throw SystemInstallError.preflightFailed(
                "For experimental Navi 48 GPUs (non-0xC0/0xC2 1002:7550 or non-kicker 1002:7551), enable experimental Navi 48 support in Garnet.app or pass --experimental-navi48."
            )
        }
        let matchedLayoutId: String
        let matchedShortId: String
        let matchedVariantRel: String
        if isBootKC {
            matchedLayoutId = preflight.layoutMatch?.matchedLayoutId ?? "bootkc-late-bind"
            matchedShortId = preflight.layoutMatch?.matchedShortId ?? "bootkc"
            matchedVariantRel = preflight.layoutMatch?.matchedVariantRelPath ?? ""
        } else {
            guard let layoutMatch = preflight.layoutMatch,
                  layoutMatch.matched,
                  let lid = layoutMatch.matchedLayoutId,
                  let sid = layoutMatch.matchedShortId,
                  let rel = layoutMatch.matchedVariantRelPath else {
                throw SystemInstallError.preflightFailed("No matching GarnetAccel layout variant for host KernelCollection")
            }
            matchedLayoutId = lid
            matchedShortId = sid
            matchedVariantRel = rel
        }

        if !options.dryRun {
            if !isSandbox && env.effectiveUID != 0 {
                throw SystemInstallError.permissionDenied("Real system disk install requires root privileges (use Garnet.app elevation or sudo garnetctl)")
            }
            if isSandbox && env.effectiveUID != 0 && !options.allowNonRootSandbox {
                throw SystemInstallError.permissionDenied("Sandbox install requires allowNonRootSandbox=true when non-root")
            }
        }

        let foreignKexts = isBootKC ? [] : try inspectAuxKCForeignKexts(env: env, allowUnreadableInDryRun: options.dryRun)
        let denylistURL = env.url(forSystemPath: DenylistManager.denylistPath)
        let legacyDenylistURL = env.url(forSystemPath: GarnetPaths.legacyDenylistPath)
        let denylistExists = FileManager.default.fileExists(atPath: denylistURL.path)
        let legacyDenylistExists = FileManager.default.fileExists(atPath: legacyDenylistURL.path)
        let willPreserveOrMigrateDenylist = denylistExists || legacyDenylistExists

        // Discover optional externalized firmware blobs + manifest.sha256 in payload/firmware/.
        // BootKC embeds dual-chip firmware by default (GarnetExternalFirmware=false) and only
        // requires payload/firmware/ when GarnetExternalFirmware=true in BootKC Garnet.kext Info.plist.
        let payloadRootResolved = payloadURL.standardizedFileURL.resolvingSymlinksInPath()
        let bootKCGarnetPlistURL: URL = {
            let opt = payloadRootResolved.appendingPathComponent("optional/bootkc/Garnet.kext/Contents/Info.plist")
            if FileManager.default.fileExists(atPath: opt.path) { return opt }
            return payloadRootResolved.appendingPathComponent("Garnet.kext/Contents/Info.plist")
        }()
        let bootKCExternalFirmware: Bool = {
            guard isBootKC,
                  let data = try? Data(contentsOf: bootKCGarnetPlistURL),
                  let obj = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil),
                  let info = obj as? [String: Any] else {
                return false
            }
            return (info["GarnetExternalFirmware"] as? Bool) ?? false
        }()
        let payloadFwDir = payloadRootResolved.appendingPathComponent("firmware")
        var payloadFwFiles: [String] = []
        var fwDirIsDir: ObjCBool = false
        let fwDirExists = FileManager.default.fileExists(atPath: payloadFwDir.path, isDirectory: &fwDirIsDir)
        if fwDirExists && fwDirIsDir.boolValue {
            try assertNotSymlink(url: payloadFwDir)
            if let names = try? FileManager.default.contentsOfDirectory(atPath: payloadFwDir.path) {
                for name in names.sorted() {
                    guard !name.hasPrefix("."),
                          (name.hasSuffix(".bin") || name == "manifest.sha256") else { continue }
                    let srcItem = payloadFwDir.appendingPathComponent(name)
                    try assertNotSymlink(url: srcItem)
                    payloadFwFiles.append(name)
                }
            }
        }
        let hasFwBlob = payloadFwFiles.contains(where: { $0.hasSuffix(".bin") })
        let hasFwManifest = payloadFwFiles.contains("manifest.sha256")
        if isBootKC {
            if bootKCExternalFirmware {
                if !hasFwBlob || !hasFwManifest {
                    throw SystemInstallError.payloadInvalid(
                        "Full SIP BootKC mode requires externalized firmware .bin blobs and manifest.sha256 under payload/firmware/"
                    )
                }
            } else if fwDirExists {
                throw SystemInstallError.payloadInvalid(
                    "BootKC Garnet.kext embeds firmware (GarnetExternalFirmware!=true); refusing mixed payload/firmware/ directory"
                )
            }
        }

        let legacyAuxKCKextsDetected = isBootKC && (
            FileManager.default.fileExists(atPath: env.url(forSystemPath: "\(extensionsDir)/Garnet.kext").path)
            || FileManager.default.fileExists(atPath: env.url(forSystemPath: "\(extensionsDir)/GarnetAccel.kext").path)
        )
        let legacyAuxAdvisory = legacyAuxKCKextsDetected
            ? " Advisory: legacy /Library/Extensions/Garnet*.kext detected; remove old AuxKC install (garnetctl uninstall) while SIP 0x0003 is active before flipping csr-active-config to 0x00000000."
            : ""

        let resolvedSelfCLIURL: URL? = {
            if let explicit = options.selfContainedCLIURL {
                return explicit.standardizedFileURL
            }
            let arg0 = CommandLine.arguments.first ?? ""
            if !arg0.isEmpty {
                let cand = URL(fileURLWithPath: arg0).standardizedFileURL.resolvingSymlinksInPath()
                if cand.lastPathComponent == "garnetctl" && FileManager.default.isExecutableFile(atPath: cand.path) {
                    return cand
                }
            }
            return nil
        }()

        let hasVADriver = verified.vaDriverBundled
        let vaDriverDstURL = env.url(forSystemPath: GarnetPaths.vaDriverBundlePath)
        try assertNotSymlink(url: vaDriverDstURL)
        let existingVADriver = FileManager.default.fileExists(atPath: vaDriverDstURL.path)
        if existingVADriver {
            try verifyManagedVADriverIdentity(at: vaDriverDstURL)
        }

        let zinkBundleSrcURL = payloadRootResolved.appendingPathComponent(GarnetPaths.zinkGLPayloadRelPath)
        let zinkBundleDstURL = env.url(forSystemPath: GarnetPaths.zinkGLBundlePath)
        try assertNotSymlink(url: zinkBundleDstURL)
        if FileManager.default.fileExists(atPath: zinkBundleDstURL.path) {
            try verifyManagedZinkGLBundleIdentity(at: zinkBundleDstURL)
        }
        var zinkSrcSt = stat()
        var hasZinkGLBundle = false
        var zinkBundleGalliumName: String? = nil
        if lstat(zinkBundleSrcURL.path, &zinkSrcSt) == 0 {
            try assertNotSymlink(url: zinkBundleSrcURL)
            let discoveredBundleGallium = try verifyZinkGLBundlePayload(at: zinkBundleSrcURL)
            if useSigVerify {
                let cs = env.runner.run("/usr/bin/codesign", ["--verify", "--deep", "--strict", zinkBundleSrcURL.path])
                if cs.exitCode != 0 {
                    throw SystemInstallError.payloadInvalid("\(GarnetPaths.zinkGLPayloadRelPath) code signature failed: \(cs.stderr)")
                }
            }
            zinkBundleGalliumName = discoveredBundleGallium
            hasZinkGLBundle = true
        }

        let displayAudioSrcURL = payloadRootResolved.appendingPathComponent(GarnetPaths.displayAudioPayloadRelPath)
        var displayAudioIsDir: ObjCBool = false
        let hasDisplayAudio = FileManager.default.fileExists(atPath: displayAudioSrcURL.path, isDirectory: &displayAudioIsDir)
            && displayAudioIsDir.boolValue
        let displayAudioDstURL = env.url(forSystemPath: GarnetPaths.displayAudioBundlePath)
        try assertNotSymlink(url: displayAudioDstURL)
        if hasDisplayAudio {
            try assertNotSymlink(url: displayAudioSrcURL)
            try verifyManagedDisplayAudioIdentity(at: displayAudioSrcURL)
            if useSigVerify {
                let cs = env.runner.run("/usr/bin/codesign", ["--verify", "--deep", "--strict", displayAudioSrcURL.path])
                if cs.exitCode != 0 {
                    throw SystemInstallError.payloadInvalid("optional/GarnetDisplayAudio.driver code signature failed: \(cs.stderr)")
                }
            }
            if FileManager.default.fileExists(atPath: displayAudioDstURL.path) {
                try verifyManagedDisplayAudioIdentity(at: displayAudioDstURL)
            }
        }

        let payloadAFMFDir = payloadRootResolved.appendingPathComponent(afmfPayloadRelDir)
        let afmfDylibSrcURL = payloadAFMFDir.appendingPathComponent("libgarnet_afmf_layer.dylib")
        let afmfManifestSrcURL = payloadAFMFDir.appendingPathComponent("garnet_afmf_layer.json")
        var afmfEntrySt = stat()
        var hasAFMF = false
        if lstat(payloadAFMFDir.path, &afmfEntrySt) == 0 {
            try assertNotSymlink(url: payloadAFMFDir)
            guard (afmfEntrySt.st_mode & S_IFMT) == S_IFDIR else {
                throw SystemInstallError.payloadInvalid("\(afmfPayloadRelDir) must be a directory")
            }
            if let enumr = FileManager.default.enumerator(atPath: payloadAFMFDir.path) {
                while let rel = enumr.nextObject() as? String {
                    try assertNotSymlink(url: payloadAFMFDir.appendingPathComponent(rel))
                }
            }
            for (srcURL, label) in [
                (afmfDylibSrcURL, "\(afmfPayloadRelDir)/libgarnet_afmf_layer.dylib"),
                (afmfManifestSrcURL, "\(afmfPayloadRelDir)/garnet_afmf_layer.json")
            ] {
                try assertNotSymlink(url: srcURL)
                var st = stat()
                guard lstat(srcURL.path, &st) == 0, (st.st_mode & S_IFMT) == S_IFREG else {
                    throw SystemInstallError.payloadInvalid("Missing regular file in payload: \(label)")
                }
            }
            try verifyAFMFManifest(at: afmfManifestSrcURL)
            if useSigVerify {
                let cs = env.runner.run("/usr/bin/codesign", ["--verify", "--strict", afmfDylibSrcURL.path])
                if cs.exitCode != 0 {
                    throw SystemInstallError.payloadInvalid("\(afmfPayloadRelDir)/libgarnet_afmf_layer.dylib code signature failed: \(cs.stderr)")
                }
            }
            hasAFMF = true
        }

        var planned: [String] = []
        if !isBootKC {
            planned.append("\(extensionsDir)/Garnet.kext")
            planned.append("\(extensionsDir)/GarnetAccel.kext")
        }
        planned.append(contentsOf: [
            "\(gpuBundlesDir)/GarnetMetal.bundle",
            GarnetPaths.recoveryDaemonPath,
            "\(nativeSupportDir)/MANIFEST.txt",
            "\(nativeSupportDir)/profile",
            "\(nativeSupportDir)/variants/index.json"
        ])
        if hasVADriver {
            planned.append(GarnetPaths.vaDriverBundlePath)
        }
        if hasZinkGLBundle {
            planned.append(GarnetPaths.zinkGLBundlePath)
        }
        if hasDisplayAudio {
            planned.append(GarnetPaths.displayAudioBundlePath)
        }
        if hasAFMF {
            planned.append(afmfDylibPath)
            planned.append(afmfLayerManifestPath)
        }
        for fwName in payloadFwFiles {
            planned.append("\(GarnetPaths.firmwareDir)/\(fwName)")
        }
        if resolvedSelfCLIURL != nil {
            planned.append(GarnetPaths.selfContainedCLIPath)
        }
        for f in nativeSupportFiles where f != "MANIFEST.txt" {
            planned.append("\(nativeSupportDir)/\(f)")
        }
        if !denylistExists {
            planned.append(DenylistManager.denylistPath)
        }
        let payloadVulkanLoaderSrc = payloadRootResolved.appendingPathComponent("optional/vulkan/libvulkan.1.dylib")
        let payloadVulkanBridgeSrc = payloadRootResolved.appendingPathComponent("optional/vulkan/garnet-mvk-bridge/libMoltenVK.dylib")
        let hasPayloadVulkanLoader = FileManager.default.fileExists(atPath: payloadVulkanLoaderSrc.path)
        let hasPayloadVulkanBridge = FileManager.default.fileExists(atPath: payloadVulkanBridgeSrc.path)

        let payloadGLDir = payloadRootResolved.appendingPathComponent("optional/gl")
        var payloadGLIsDir: ObjCBool = false
        let hasPayloadOpenGL = FileManager.default.fileExists(atPath: payloadGLDir.path, isDirectory: &payloadGLIsDir)
            && payloadGLIsDir.boolValue
            && FileManager.default.fileExists(atPath: payloadGLDir.appendingPathComponent("libEGL.1.dylib").path)
        let payloadGLWin64Dir = payloadGLDir.appendingPathComponent("win64")
        var payloadGLWin64IsDir: ObjCBool = false
        let hasPayloadOpenGLWin64 = hasPayloadOpenGL
            && FileManager.default.fileExists(atPath: payloadGLWin64Dir.path, isDirectory: &payloadGLWin64IsDir)
            && payloadGLWin64IsDir.boolValue
        let payloadGLTestSrc = payloadGLDir.appendingPathComponent("garnet-gl-test")
        let hasPayloadOpenGLTest = hasPayloadOpenGL && FileManager.default.fileExists(atPath: payloadGLTestSrc.path)

        var payloadGLGalliumName: String? = nil
        if hasPayloadOpenGL {
            try assertNotSymlink(url: payloadGLDir)
            let discoveredGallium: String
            do {
                discoveredGallium = try OpenGLRoutingManager.discoverSingleGalliumDylibName(inDirectory: payloadGLDir)
            } catch {
                throw SystemInstallError.payloadInvalid("optional/gl libgallium-*.dylib discovery failed: \(error)")
            }
            payloadGLGalliumName = discoveredGallium
            for libName in OpenGLRoutingManager.fixedNativeDylibNames + [discoveredGallium] {
                let libURL = payloadGLDir.appendingPathComponent(libName)
                try assertNotSymlink(url: libURL)
                guard FileManager.default.fileExists(atPath: libURL.path) else {
                    throw SystemInstallError.payloadInvalid("optional/gl/\(libName) missing in payload")
                }
                if useSigVerify {
                    let cs = env.runner.run("/usr/bin/codesign", ["--verify", "--strict", libURL.path])
                    if cs.exitCode != 0 {
                        throw SystemInstallError.payloadInvalid("optional/gl/\(libName) code signature failed: \(cs.stderr)")
                    }
                }
            }
            if hasPayloadOpenGLTest {
                try assertNotSymlink(url: payloadGLTestSrc)
                if useSigVerify {
                    let cs = env.runner.run("/usr/bin/codesign", ["--verify", "--strict", payloadGLTestSrc.path])
                    if cs.exitCode != 0 {
                        throw SystemInstallError.payloadInvalid("optional/gl/garnet-gl-test code signature failed: \(cs.stderr)")
                    }
                }
            }
            if hasPayloadOpenGLWin64 {
                do {
                    _ = try OpenGLRoutingManager.verifyWin64Manifest(inDirectory: payloadGLWin64Dir)
                } catch {
                    throw SystemInstallError.payloadInvalid("optional/gl/win64 verification failed: \(error)")
                }
            }
        }

        if options.installVulkanICD {
            planned.append(vulkanICDPath)
            if hasPayloadVulkanLoader {
                planned.append(GarnetPaths.vulkanLoaderDylibPath)
            }
            if hasPayloadVulkanBridge {
                planned.append(GarnetPaths.vulkanMvkBridgeDylibPath)
            }
            planned.append(GarnetPaths.vulkanEnvAgentPath)
            planned.append(GarnetPaths.vulkanRoutingConfigPath)
            planned.append(radvAppBinPath)
        }
        if hasPayloadOpenGL || hasZinkGLBundle {
            planned.append(GarnetPaths.openglRootDir)
            planned.append(GarnetPaths.openglEnvAgentPath)
            planned.append(GarnetPaths.openGLRoutingConfigPath)
        }
        if !isBootKC {
            planned.append(auxKCPath)
        }

        if options.dryRun {
            return InstallPlanResult(
                executed: false,
                dryRun: true,
                installMode: options.installMode,
                payloadVersion: verified.garnetVersion,
                matchedLayoutId: matchedLayoutId,
                matchedShortId: matchedShortId,
                matchedVariantRelPath: matchedVariantRel,
                preservedForeignAuxKexts: foreignKexts,
                plannedPaths: planned,
                vulkanICDInstalled: options.installVulkanICD,
                vaDriverInstalled: hasVADriver,
                zinkGLBundleInstalled: hasZinkGLBundle,
                denylistPreservedOnUpgrade: willPreserveOrMigrateDenylist,
                firmwareStagedCount: payloadFwFiles.count,
                legacyAuxKCKextsDetected: legacyAuxKCKextsDetected,
                backupDirectory: nil,
                message: isBootKC
                    ? "Dry-run verified Full SIP BootKC payload \(verified.garnetVersion) (layout \(matchedShortId), \(payloadFwFiles.count) firmware file(s)); /Library/Extensions, AuxKC, and ESP untouched.\(legacyAuxAdvisory)"
                    : "Dry-run verified payload \(verified.garnetVersion) and layout \(matchedShortId); ESP untouched; \(foreignKexts.count) foreign AuxKC kext(s) preserved"
            )
        }

        try checkGPUBundlesSIPWritable(
            env: env,
            targetPaths: planned,
            operation: "install/upgrade",
            sip: preflight.sip
        )

        let fm = FileManager.default
        let payloadRoot = payloadURL.standardizedFileURL.resolvingSymlinksInPath()

        // Verify all parent directories & target paths are not symlinks
        for abs in [
            extensionsDir, gpuBundlesDir, launchDaemonsDir,
            GarnetPaths.supportRoot, nativeSupportDir, GarnetPaths.backupsDir,
            GarnetPaths.logsDir, GarnetPaths.translateLogsDir,
            GarnetPaths.xlateDumpDir, GarnetPaths.spvCacheDir,
            "/Library/KernelCollections",
            "/usr/local", GarnetPaths.usrLocalLibDir,
            "/usr/local/share"
        ] {
            try assertNotSymlink(url: env.url(forSystemPath: abs))
        }
        if hasAFMF {
            for abs in ["/usr/local/share/vulkan", GarnetPaths.vulkanImplicitLayerDir] {
                try assertNotSymlink(url: env.url(forSystemPath: abs))
            }
        }
        if options.installVulkanICD {
            for abs in [
                GarnetPaths.vulkanRootDir, vulkanICDDir, GarnetPaths.vulkanLibDir,
                GarnetPaths.vulkanMvkBridgeDir, GarnetPaths.launchAgentsDir,
                "/usr/local/bin"
            ] {
                try assertNotSymlink(url: env.url(forSystemPath: abs))
            }
        }
        let skipUsrLocalVulkanICDSymlink = options.installVulkanICD && (
            isSymlink(url: env.url(forSystemPath: "/usr/local/share/vulkan")) ||
            isSymlink(url: env.url(forSystemPath: GarnetPaths.usrLocalVulkanICDDir))
        )
        if hasPayloadOpenGL || hasZinkGLBundle {
            for abs in [
                GarnetPaths.vulkanRootDir, GarnetPaths.openglRootDir,
                GarnetPaths.openglWin64Dir, GarnetPaths.launchAgentsDir
            ] {
                try assertNotSymlink(url: env.url(forSystemPath: abs))
            }
        }
        for abs in planned + retiredSystemPaths + GarnetPaths.legacyRuntimeCleanupPaths {
            try assertNotSymlink(url: env.url(forSystemPath: abs))
        }
        if legacyDenylistExists {
            try assertNotSymlink(url: legacyDenylistURL)
        }

        // Stage extracted GarnetMetal.bundle outside target paths first and verify codesign before mutating disk
        let stageDir = fm.temporaryDirectory.appendingPathComponent("garnet-install-stage-\(UUID().uuidString)")
        try fm.createDirectory(at: stageDir, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: stageDir) }

        let tarURL = payloadRoot.appendingPathComponent("GarnetMetal.bundle.tar")
        let extractDir = stageDir.appendingPathComponent("metal-extract")
        try fm.createDirectory(at: extractDir, withIntermediateDirectories: true)
        let untar = env.runner.run("/usr/bin/tar", ["-xf", tarURL.path, "-C", extractDir.path])
        if untar.exitCode != 0 {
            throw SystemInstallError.payloadInvalid("Failed extracting GarnetMetal.bundle.tar: \(untar.stderr)")
        }
        let stagedMetal = extractDir.appendingPathComponent("GarnetMetal.bundle")
        guard fm.fileExists(atPath: stagedMetal.path) else {
            throw SystemInstallError.payloadInvalid("GarnetMetal.bundle missing after extracting tarball")
        }
        if useSigVerify {
            let cs = env.runner.run("/usr/bin/codesign", ["--verify", "--deep", "--strict", stagedMetal.path])
            if cs.exitCode != 0 {
                throw SystemInstallError.payloadInvalid("GarnetMetal.bundle code signature failed: \(cs.stderr)")
            }
        }

        // Create backup directory for atomic rollback (journal-on-mutation: only paths actually mutated are tracked)
        let backupsRoot = env.url(forSystemPath: GarnetPaths.backupsDir)
        let timestamp = ISO8601DateFormatter().string(from: Date()).replacingOccurrences(of: ":", with: "")
        let backupDir = backupsRoot.appendingPathComponent("install-\(timestamp)-\(UUID().uuidString.prefix(6))")
        try fm.createDirectory(at: backupDir, withIntermediateDirectories: true)

        var journal: [(target: URL, backup: URL?)] = []
        var journaledPaths: Set<String> = []
        var backupIndex = 0
        var createdVulkanSymlinks: [URL] = []
        var bootedOutDaemonPlists: [String] = []

        func recordAndBackup(target: URL) throws {
            let key = target.standardizedFileURL.path
            guard journaledPaths.insert(key).inserted else { return }
            try assertNotSymlink(url: target)
            if fm.fileExists(atPath: target.path) {
                let bak = backupDir.appendingPathComponent("item-\(backupIndex)-\(target.lastPathComponent)")
                backupIndex += 1
                try fm.copyItem(at: target, to: bak)
                journal.append((target, bak))
            } else {
                journal.append((target, nil))
            }
        }

        func rollback() {
            for symURL in createdVulkanSymlinks.reversed() {
                _ = try? VulkanRoutingManager.removeManagedSymlinkIfOwned(at: symURL)
            }
            for item in journal.reversed() {
                restoreJournaledItem(target: item.target, backup: item.backup, isSandbox: isSandbox, env: env)
            }
            if !isSandbox {
                for plistPath in bootedOutDaemonPlists {
                    if fm.fileExists(atPath: env.url(forSystemPath: plistPath).path) {
                        _ = env.runner.run("/bin/launchctl", ["bootstrap", "system", plistPath])
                    }
                }
            }
            if backupIndex == 0 {
                try? fm.removeItem(at: backupDir)
            }
        }

        do {
            // AuxKC-first gate: stage ONLY /Library/Extensions/Garnet*.kext and verify the rebuilt
            // AuxKC in stageDir BEFORE booting out LaunchDaemons or mutating any shared Data-volume
            // assets (GarnetMetal.bundle, GarnetVADriver.bundle, firmware/, AuxiliaryKernelExtensions.kc).
            // In BootKC mode, kexts live strictly in EFI/OC/Kexts/ and AuxKC is NEVER touched.
            var stagedAuxKCURL: URL? = nil
            if !isBootKC {
                let extDirURL = env.url(forSystemPath: extensionsDir)
                try assertNotSymlink(url: extDirURL)
                try fm.createDirectory(at: extDirURL, withIntermediateDirectories: true)

                let garnetDst = env.url(forSystemPath: "\(extensionsDir)/Garnet.kext")
                let accelDst = env.url(forSystemPath: "\(extensionsDir)/GarnetAccel.kext")
                try recordAndBackup(target: garnetDst)
                try replaceItem(from: payloadRoot.appendingPathComponent("Garnet.kext"), to: garnetDst)
                try recordAndBackup(target: accelDst)
                let accelSrc = payloadRoot.appendingPathComponent(matchedVariantRel)
                try replaceItem(from: accelSrc, to: accelDst)

                if !isSandbox && env.effectiveUID == 0 {
                    for p in [garnetDst.path, accelDst.path] {
                        let ch = env.runner.run("/usr/sbin/chown", ["-R", "root:wheel", p])
                        if ch.exitCode != 0 {
                            throw SystemInstallError.transactionFailed("chown root:wheel \(p) failed: \(ch.stderr)")
                        }
                    }
                }
                let kextChmod = env.runner.run("/bin/chmod", ["-R", "go-w,a+rX", garnetDst.path, accelDst.path])
                if kextChmod.exitCode != 0 {
                    throw SystemInstallError.transactionFailed("chmod go-w,a+rX kexts failed: \(kextChmod.stderr)")
                }

                // Build temporary AuxKC with preserved foreign kexts + Garnet.kext + GarnetAccel.kext
                let tmpAuxURL = stageDir.appendingPathComponent("AuxiliaryKernelExtensions.kc")
                var kmArgs = [
                    "create", "-n", "aux", "-x", "-z", "--force", "--allow-missing-kdk",
                    "-B", env.url(forSystemPath: env.bootKCPath).path,
                    "-S", env.url(forSystemPath: env.systemKCPath).path,
                    "-A", tmpAuxURL.path
                ]
                for fk in foreignKexts {
                    kmArgs.append("-p")
                    kmArgs.append(resolveForeignKextURL(fk.bundlePath, env: env).path)
                }
                kmArgs.append("-p")
                kmArgs.append(garnetDst.path)
                kmArgs.append("-p")
                kmArgs.append(accelDst.path)

                let kmCreate = env.runner.run("/usr/bin/kmutil", kmArgs)
                if kmCreate.exitCode != 0 {
                    throw SystemInstallError.kmutilFailed("kmutil create aux failed (\(kmCreate.exitCode)): \(kmCreate.stderr)")
                }

                // Verify newly built AuxKC includes our two kexts AND all preserved foreign kexts
                let kmVerify = env.runner.run("/usr/bin/kmutil", ["inspect", "-A", tmpAuxURL.path, "--show-prelink-info", "--no-header"])
                if kmVerify.exitCode != 0 {
                    throw SystemInstallError.kmutilFailed("kmutil verify new AuxKC failed: \(kmVerify.stderr)")
                }
                let verifiedEntries = try parsePrelinkInfoEntries(from: kmVerify.stdout)
                let verifiedIDs = Set(verifiedEntries.map { $0.bundleID })
                guard verifiedIDs.contains(garnetBundleID), verifiedIDs.contains(accelBundleID) else {
                    throw SystemInstallError.kmutilFailed("Rebuilt AuxKC missing \(garnetBundleID) or \(accelBundleID)")
                }
                for fk in foreignKexts where !verifiedIDs.contains(fk.bundleID) {
                    throw SystemInstallError.kmutilFailed("Rebuilt AuxKC dropped foreign kext \(fk.bundleID)")
                }
                stagedAuxKCURL = tmpAuxURL
            }

            // Unload existing LaunchDaemons cleanly when modifying live "/", recording previously loaded labels for rollback
            if !isSandbox {
                for lbl in legacyDaemonLabels {
                    let wasLoaded = env.runner.run("/bin/launchctl", ["print", "system/\(lbl)"]).exitCode == 0
                    let plistPath = "\(launchDaemonsDir)/\(lbl).plist"
                    if wasLoaded && fm.fileExists(atPath: env.url(forSystemPath: plistPath).path) {
                        bootedOutDaemonPlists.append(plistPath)
                    }
                    _ = env.runner.run("/bin/launchctl", ["bootout", "system/\(lbl)"])
                }
            }

            // Ensure target directories exist
            var dirsToCreate = [
                gpuBundlesDir, launchDaemonsDir,
                nativeSupportDir, "\(nativeSupportDir)/variants",
                GarnetPaths.logsDir, GarnetPaths.translateLogsDir,
                GarnetPaths.xlateDumpDir, GarnetPaths.spvCacheDir
            ]
            if !isBootKC {
                dirsToCreate.append("/Library/KernelCollections")
            }
            if !payloadFwFiles.isEmpty {
                dirsToCreate.append(GarnetPaths.firmwareDir)
            }
            if hasDisplayAudio {
                dirsToCreate.append(GarnetPaths.audioHalDir)
            }
            if hasAFMF {
                dirsToCreate.append(GarnetPaths.usrLocalLibDir)
                dirsToCreate.append(GarnetPaths.vulkanImplicitLayerDir)
            }
            for dirAbs in dirsToCreate {
                try assertNotSymlink(url: env.url(forSystemPath: dirAbs))
                try fm.createDirectory(at: env.url(forSystemPath: dirAbs), withIntermediateDirectories: true)
            }
            if options.installVulkanICD {
                var vkDirs = [vulkanICDDir, GarnetPaths.launchAgentsDir, "/usr/local/bin"]
                if hasPayloadVulkanLoader { vkDirs.append(GarnetPaths.vulkanLibDir) }
                if hasPayloadVulkanBridge { vkDirs.append(GarnetPaths.vulkanMvkBridgeDir) }
                for dirAbs in vkDirs {
                    try fm.createDirectory(at: env.url(forSystemPath: dirAbs), withIntermediateDirectories: true)
                }
            }

            // Remove retired system files if present
            for retired in retiredSystemPaths {
                let rURL = env.url(forSystemPath: retired)
                if fm.fileExists(atPath: rURL.path) {
                    try recordAndBackup(target: rURL)
                    try fm.removeItem(at: rURL)
                }
            }

            // Stage externalized firmware blobs + manifest.sha256 into /Library/Application Support/Garnet/firmware/
            if !payloadFwFiles.isEmpty {
                let fwDstDir = env.url(forSystemPath: GarnetPaths.firmwareDir)
                try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: fwDstDir.path)
                for fwName in payloadFwFiles {
                    let fwSrc = payloadFwDir.appendingPathComponent(fwName)
                    let fwDst = fwDstDir.appendingPathComponent(fwName)
                    try recordAndBackup(target: fwDst)
                    try replaceItem(from: fwSrc, to: fwDst)
                    try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: fwDst.path)
                }
            }

            // Copy GarnetMetal.bundle and (when bundled) GarnetVADriver.bundle
            let metalDst = env.url(forSystemPath: "\(gpuBundlesDir)/GarnetMetal.bundle")
            try recordAndBackup(target: metalDst)
            try replaceItem(from: stagedMetal, to: metalDst)
            if hasVADriver {
                let vaSrc = payloadRoot.appendingPathComponent(GarnetPaths.vaDriverPayloadRelPath)
                try PayloadVerifier.verifyVADriverBundle(at: vaSrc)
                try recordAndBackup(target: vaDriverDstURL)
                try replaceItem(from: vaSrc, to: vaDriverDstURL)
            } else if fm.fileExists(atPath: vaDriverDstURL.path) {
                try recordAndBackup(target: vaDriverDstURL)
                try fm.removeItem(at: vaDriverDstURL)
            }
            if hasZinkGLBundle {
                try recordAndBackup(target: zinkBundleDstURL)
                try replaceItem(from: zinkBundleSrcURL, to: zinkBundleDstURL)
            }
            if hasDisplayAudio {
                try recordAndBackup(target: displayAudioDstURL)
                try replaceItem(from: displayAudioSrcURL, to: displayAudioDstURL)
            }
            if hasAFMF {
                for dirAbs in [
                    "/usr/local", GarnetPaths.usrLocalLibDir,
                    "/usr/local/share", "/usr/local/share/vulkan", GarnetPaths.vulkanImplicitLayerDir
                ] {
                    let dirURL = env.url(forSystemPath: dirAbs)
                    try assertNotSymlink(url: dirURL)
                    if let attrs = try? fm.attributesOfItem(atPath: dirURL.path),
                       let perms = attrs[.posixPermissions] as? Int,
                       (perms & 0o777) == 0o700 {
                        try? fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: dirURL.path)
                    }
                }
                let afmfDylibDst = env.url(forSystemPath: afmfDylibPath)
                try recordAndBackup(target: afmfDylibDst)
                try replaceFileAtomically(
                    from: afmfDylibSrcURL,
                    to: afmfDylibDst,
                    posixPermissions: 0o755
                )
                let afmfManifestDst = env.url(forSystemPath: afmfLayerManifestPath)
                try recordAndBackup(target: afmfManifestDst)
                try replaceFileAtomically(
                    from: afmfManifestSrcURL,
                    to: afmfManifestDst,
                    posixPermissions: 0o644
                )
            }

            // Copy native support tools & metadata
            for rel in nativeSupportFiles {
                let src = payloadRoot.appendingPathComponent(rel)
                let dst = env.url(forSystemPath: "\(nativeSupportDir)/\(rel)")
                try recordAndBackup(target: dst)
                try replaceItem(from: src, to: dst)
            }
            let varIdxDst = env.url(forSystemPath: "\(nativeSupportDir)/variants/index.json")
            try recordAndBackup(target: varIdxDst)
            try replaceItem(from: payloadRoot.appendingPathComponent("variants/index.json"), to: varIdxDst)
            let profileDst = env.url(forSystemPath: "\(nativeSupportDir)/profile")
            try recordAndBackup(target: profileDst)
            try Data("native\n".utf8).write(to: profileDst, options: .atomic)
            try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: profileDst.path)

            // Idempotent v0.1.0 -> Garnet app-denylist migration BEFORE cleaning legacy RDNA4/native:
            // preserve existing Garnet denylist; else migrate legacy RDNA4 denylist; else seed default.
            if !denylistExists {
                try recordAndBackup(target: denylistURL)
                if legacyDenylistExists {
                    try replaceItem(from: legacyDenylistURL, to: denylistURL)
                } else {
                    try replaceItem(from: payloadRoot.appendingPathComponent("default-app-denylist.txt"), to: denylistURL)
                }
            }

            // Clean retired native-translate sockets and legacy v0.1.0 runtime dirs
            // (NEVER touches RDNA4/hardware-test or its backups).
            removeLegacyTranslateSockets(env: env)
            for legacyAbs in GarnetPaths.legacyRuntimeCleanupPaths {
                let legURL = env.url(forSystemPath: legacyAbs)
                if fm.fileExists(atPath: legURL.path) {
                    try recordAndBackup(target: legURL)
                    try fm.removeItem(at: legURL)
                }
            }

            // Copy recovery LaunchDaemon (shader translation runs in-process via libgarnetxlate).
            let recoverySrc = payloadRoot.appendingPathComponent("com.garnet.recovery.plist")
            let recoveryDst = env.url(forSystemPath: GarnetPaths.recoveryDaemonPath)
            try recordAndBackup(target: recoveryDst)
            try replaceItem(from: recoverySrc, to: recoveryDst)

            // Copy self-contained garnetctl binary so com.garnet.recovery works even if Garnet.app was removed.
            if let cliSrc = resolvedSelfCLIURL {
                try assertNotSymlink(url: cliSrc)
                let cliDst = env.url(forSystemPath: GarnetPaths.selfContainedCLIPath)
                try recordAndBackup(target: cliDst)
                try replaceItem(from: cliSrc, to: cliDst)
                try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: cliDst.path)
            }

            // Copy optional Vulkan ICD, loader, MoltenVK re-export bridge, LaunchAgent, and safe /usr/local symlinks
            if options.installVulkanICD {
                let icdDst = env.url(forSystemPath: vulkanICDPath)
                try recordAndBackup(target: icdDst)
                try replaceItem(
                    from: payloadRoot.appendingPathComponent("optional/vulkan/radeon_icd.x86_64.json"),
                    to: icdDst
                )
                try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: icdDst.path)

                if hasPayloadVulkanLoader {
                    let loaderDst = env.url(forSystemPath: GarnetPaths.vulkanLoaderDylibPath)
                    try recordAndBackup(target: loaderDst)
                    try replaceItem(from: payloadVulkanLoaderSrc, to: loaderDst)
                    try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: loaderDst.path)
                    let sym1 = env.url(forSystemPath: GarnetPaths.usrLocalLibVulkan1Path)
                    if try VulkanRoutingManager.installManagedSymlinkIfSafe(
                        linkURL: sym1,
                        targetPath: GarnetPaths.vulkanLoaderDylibPath
                    ) == .created {
                        createdVulkanSymlinks.append(sym1)
                    }
                    let sym2 = env.url(forSystemPath: GarnetPaths.usrLocalLibVulkanPath)
                    if try VulkanRoutingManager.installManagedSymlinkIfSafe(
                        linkURL: sym2,
                        targetPath: GarnetPaths.vulkanLoaderDylibPath
                    ) == .created {
                        createdVulkanSymlinks.append(sym2)
                    }
                }
                if hasPayloadVulkanBridge {
                    let bridgeDst = env.url(forSystemPath: GarnetPaths.vulkanMvkBridgeDylibPath)
                    try recordAndBackup(target: bridgeDst)
                    try replaceItem(from: payloadVulkanBridgeSrc, to: bridgeDst)
                    try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: bridgeDst.path)
                }

                if !skipUsrLocalVulkanICDSymlink {
                    let icdSym = env.url(forSystemPath: GarnetPaths.usrLocalVulkanICDPath)
                    if try VulkanRoutingManager.installManagedSymlinkIfSafe(
                        linkURL: icdSym,
                        targetPath: GarnetPaths.vulkanICDPath
                    ) == .created {
                        createdVulkanSymlinks.append(icdSym)
                    }
                }

                let agentData = try VulkanRoutingManager.generateLaunchAgentPlist()
                let agentDst = env.url(forSystemPath: GarnetPaths.vulkanEnvAgentPath)
                try recordAndBackup(target: agentDst)
                try writeDataReplacingItem(agentData, to: agentDst)
                try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: agentDst.path)

                let vkCfgDst = env.url(forSystemPath: GarnetPaths.vulkanRoutingConfigPath)
                try recordAndBackup(target: vkCfgDst)
                var vkCfg = VulkanRoutingManager.loadConfig(env: env)
                vkCfg.globalRoutingEnabled = true
                try VulkanRoutingManager.saveConfig(vkCfg, env: env, scope: .system)

                let radvDst = env.url(forSystemPath: radvAppBinPath)
                try recordAndBackup(target: radvDst)
                try replaceItem(
                    from: payloadRoot.appendingPathComponent("optional/vulkan/radv-app.sh"),
                    to: radvDst
                )
                try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: radvDst.path)
            }

            // Copy optional OpenGL 4.6 Zink runtime (/Library/Vulkan/gl/) + com.garnet.opengl-env.plist
            if hasPayloadOpenGL || hasZinkGLBundle {
                let glDstDir = env.url(forSystemPath: GarnetPaths.openglRootDir)
                try assertNotSymlink(url: glDstDir)
                try recordAndBackup(target: glDstDir)
                if fm.fileExists(atPath: glDstDir.path) {
                    try fm.removeItem(at: glDstDir)
                }
                try fm.createDirectory(at: glDstDir, withIntermediateDirectories: true)
                try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: glDstDir.path)
                try fm.createDirectory(at: env.url(forSystemPath: GarnetPaths.launchAgentsDir), withIntermediateDirectories: true)

                if hasPayloadOpenGL {
                    var glDylibsToCopy = OpenGLRoutingManager.fixedNativeDylibNames
                    if let galliumName = payloadGLGalliumName {
                        glDylibsToCopy.append(galliumName)
                    }
                    for libName in glDylibsToCopy {
                        let src = payloadGLDir.appendingPathComponent(libName)
                        let dst = glDstDir.appendingPathComponent(libName)
                        try replaceItem(from: src, to: dst)
                        try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: dst.path)
                    }
                    try fm.createSymbolicLink(
                        atPath: glDstDir.appendingPathComponent("libEGL.dylib").path,
                        withDestinationPath: "libEGL.1.dylib"
                    )
                    try fm.createSymbolicLink(
                        atPath: glDstDir.appendingPathComponent("libGLESv2.dylib").path,
                        withDestinationPath: "libGLESv2.2.dylib"
                    )
                    try fm.createSymbolicLink(
                        atPath: glDstDir.appendingPathComponent("libglfw.dylib").path,
                        withDestinationPath: "libglfw.3.dylib"
                    )
                    if hasPayloadOpenGLTest {
                        let dst = glDstDir.appendingPathComponent("garnet-gl-test")
                        try replaceItem(from: payloadGLTestSrc, to: dst)
                        try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: dst.path)
                    }
                    if hasPayloadOpenGLWin64 {
                        let win64DstDir = glDstDir.appendingPathComponent("win64")
                        try fm.createDirectory(at: win64DstDir, withIntermediateDirectories: true)
                        try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: win64DstDir.path)
                        for fname in OpenGLRoutingManager.win64DLLNames + ["MANIFEST.sha256"] {
                            let src = payloadGLWin64Dir.appendingPathComponent(fname)
                            let dst = win64DstDir.appendingPathComponent(fname)
                            try replaceItem(from: src, to: dst)
                            try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: dst.path)
                        }
                    }
                } else {
                    // Compatibility symlinks into /Library/GPUBundles/GarnetZinkGLDriver.bundle
                    try fm.createSymbolicLink(
                        atPath: glDstDir.appendingPathComponent("libGLzink.dylib").path,
                        withDestinationPath: GarnetPaths.zinkGLExecutablePath
                    )
                    var bundleResLinks = ["libEGL.1.dylib", "libGLESv2.2.dylib", "libglfw.3.dylib"]
                    if let galliumName = zinkBundleGalliumName {
                        bundleResLinks.append(galliumName)
                    }
                    for libName in bundleResLinks {
                        try fm.createSymbolicLink(
                            atPath: glDstDir.appendingPathComponent(libName).path,
                            withDestinationPath: "\(GarnetPaths.zinkGLResourcesDir)/\(libName)"
                        )
                    }
                    try fm.createSymbolicLink(
                        atPath: glDstDir.appendingPathComponent("libEGL.dylib").path,
                        withDestinationPath: "libEGL.1.dylib"
                    )
                    try fm.createSymbolicLink(
                        atPath: glDstDir.appendingPathComponent("libGLESv2.dylib").path,
                        withDestinationPath: "libGLESv2.2.dylib"
                    )
                    try fm.createSymbolicLink(
                        atPath: glDstDir.appendingPathComponent("libglfw.dylib").path,
                        withDestinationPath: "libglfw.3.dylib"
                    )
                }

                let glAgentData = try OpenGLRoutingManager.generateLaunchAgentPlist()
                let glAgentDst = env.url(forSystemPath: GarnetPaths.openglEnvAgentPath)
                try recordAndBackup(target: glAgentDst)
                try writeDataReplacingItem(glAgentData, to: glAgentDst)
                try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: glAgentDst.path)

                let glCfgURL = env.url(forSystemPath: GarnetPaths.openGLRoutingConfigPath)
                if !fm.fileExists(atPath: glCfgURL.path) {
                    try recordAndBackup(target: glCfgURL)
                    try OpenGLRoutingManager.saveConfig(
                        OpenGLRoutingConfig(
                            version: 2,
                            enabled: true,
                            globalLWJGLEnabled: false,
                            mode: .whitelist
                        ),
                        env: env,
                        scope: .system
                    )
                }
            }

            // Permissions & ownership on real system root (set permissions AFTER chown so special bits like 01777 stick)
            let execNames = ["recover-uninstall.sh", "garnettest", "native-bundle-check", "mtlprobe-direct"]
            for name in execNames {
                let p = env.url(forSystemPath: "\(nativeSupportDir)/\(name)").path
                try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: p)
            }
            if !isSandbox && env.effectiveUID == 0 {
                var chownPaths = [metalDst.path,
                                  env.url(forSystemPath: GarnetPaths.recoveryDaemonPath).path,
                                  env.url(forSystemPath: GarnetPaths.supportRoot).path,
                                  env.url(forSystemPath: GarnetPaths.xlateDumpDir).path]
                if hasVADriver {
                    chownPaths.append(vaDriverDstURL.path)
                }
                if hasZinkGLBundle {
                    chownPaths.append(zinkBundleDstURL.path)
                }
                if hasDisplayAudio {
                    chownPaths.append(displayAudioDstURL.path)
                }
                if hasAFMF {
                    chownPaths.append(env.url(forSystemPath: afmfDylibPath).path)
                    chownPaths.append(env.url(forSystemPath: afmfLayerManifestPath).path)
                }
                if options.installVulkanICD {
                    chownPaths.append(env.url(forSystemPath: GarnetPaths.vulkanRootDir).path)
                    chownPaths.append(env.url(forSystemPath: GarnetPaths.vulkanEnvAgentPath).path)
                    chownPaths.append(env.url(forSystemPath: radvAppBinPath).path)
                }
                if hasPayloadOpenGL || hasZinkGLBundle {
                    chownPaths.append(env.url(forSystemPath: GarnetPaths.openglRootDir).path)
                    chownPaths.append(env.url(forSystemPath: GarnetPaths.openglEnvAgentPath).path)
                }
                for p in chownPaths {
                    let ch = env.runner.run("/usr/sbin/chown", ["-R", "root:wheel", p])
                    if ch.exitCode != 0 {
                        throw SystemInstallError.transactionFailed("chown root:wheel \(p) failed: \(ch.stderr)")
                    }
                }
                try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: env.url(forSystemPath: GarnetPaths.recoveryDaemonPath).path)
                let chSpv = env.runner.run("/usr/sbin/chown", ["-hR", "nobody:nobody", GarnetPaths.spvCacheDir])
                if chSpv.exitCode != 0 {
                    throw SystemInstallError.transactionFailed("chown nobody:nobody \(GarnetPaths.spvCacheDir) failed: \(chSpv.stderr)")
                }
                let chLog = env.runner.run("/usr/sbin/chown", ["nobody:nobody", GarnetPaths.translateLogsDir])
                if chLog.exitCode != 0 {
                    throw SystemInstallError.transactionFailed("chown nobody:nobody \(GarnetPaths.translateLogsDir) failed: \(chLog.stderr)")
                }
            }
            // Enforce world-readable o+rX (required by WebKit.GPUProcess.sb) and non-writable go-w on Metal bundle.
            let cm = env.runner.run("/bin/chmod", ["-R", "go-w,a+rX", metalDst.path])
            if cm.exitCode != 0 {
                throw SystemInstallError.transactionFailed("chmod go-w,a+rX failed: \(cm.stderr)")
            }
            if hasVADriver {
                // Enforce root-owned, non-group/world-writable 0755/0644 modes for kernel MACF checks.
                let vaChmod = env.runner.run("/bin/chmod", ["-R", "go-w,a+rX", vaDriverDstURL.path])
                if vaChmod.exitCode != 0 {
                    throw SystemInstallError.transactionFailed("chmod go-w,a+rX \(vaDriverDstURL.path) failed: \(vaChmod.stderr)")
                }
                try enforceVADriverPermissions(at: vaDriverDstURL)
            }
            if hasZinkGLBundle {
                let zinkChmod = env.runner.run("/bin/chmod", ["-R", "go-w,a+rX", zinkBundleDstURL.path])
                if zinkChmod.exitCode != 0 {
                    throw SystemInstallError.transactionFailed("chmod go-w,a+rX \(zinkBundleDstURL.path) failed: \(zinkChmod.stderr)")
                }
                try enforceZinkGLBundlePermissions(at: zinkBundleDstURL)
            }
            if hasDisplayAudio {
                let audioChmod = env.runner.run("/bin/chmod", ["-R", "go-w,a+rX", displayAudioDstURL.path])
                if audioChmod.exitCode != 0 {
                    throw SystemInstallError.transactionFailed("chmod go-w,a+rX \(displayAudioDstURL.path) failed: \(audioChmod.stderr)")
                }
                try fm.setAttributes(
                    [.posixPermissions: 0o755],
                    ofItemAtPath: displayAudioDstURL.appendingPathComponent("Contents/MacOS/\(GarnetPaths.displayAudioExecutableName)").path
                )
                try fm.setAttributes(
                    [.posixPermissions: 0o644],
                    ofItemAtPath: displayAudioDstURL.appendingPathComponent("Contents/Info.plist").path
                )
            }
            if hasAFMF {
                try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: env.url(forSystemPath: afmfDylibPath).path)
                try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: env.url(forSystemPath: afmfLayerManifestPath).path)
            }
            try fm.setAttributes([.posixPermissions: 0o1777], ofItemAtPath: env.url(forSystemPath: GarnetPaths.xlateDumpDir).path)
            try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: env.url(forSystemPath: GarnetPaths.spvCacheDir).path)

            // Commit pre-verified AuxKC atomically last once all Data-volume assets are in place.
            if let tmpAuxURL = stagedAuxKCURL {
                let auxDst = env.url(forSystemPath: auxKCPath)
                try recordAndBackup(target: auxDst)
                try replaceItem(from: tmpAuxURL, to: auxDst)
                try? fm.setAttributes([.posixPermissions: 0o600], ofItemAtPath: auxDst.path)
                if !isSandbox && env.effectiveUID == 0 {
                    _ = env.runner.run("/usr/sbin/chown", ["root:wheel", auxDst.path])
                }
            }
        } catch let err as SystemInstallError {
            rollback()
            throw err
        } catch {
            rollback()
            throw SystemInstallError.transactionFailed("\(error)")
        }

        let clearedIconCaches = clearIconCachesBestEffort(env: env)
        let cacheNote = clearedIconCaches.isEmpty ? "" : "; cleared \(clearedIconCaches.count) macOS icon cache path(s)"
        let mediaExtReg = DiagnosticsManager.registerMediaExtension(
            env: env,
            forceRegister: true,
            attemptEnable: true,
            overrideExplicitDisable: false
        )
        let watchdogArm = armPostInstallBootWatchdog(env: env)
        let watchdogNote: String
        if watchdogArm.armed {
            watchdogNote = "; armed one-shot boot watchdog (GarnetBootWatchdog=1)"
        } else if let warn = watchdogArm.warning {
            watchdogNote = "; warning: \(warn)"
        } else {
            watchdogNote = ""
        }

        let usrLocalVulkanNote = skipUsrLocalVulkanICDSymlink
            ? "; skipped optional /usr/local/share/vulkan/icd.d convenience link because a parent Vulkan directory is a symlink (primary ICD installed under /Library/Vulkan/icd.d)"
            : ""

        return InstallPlanResult(
            executed: true,
            dryRun: false,
            installMode: options.installMode,
            payloadVersion: verified.garnetVersion,
            matchedLayoutId: matchedLayoutId,
            matchedShortId: matchedShortId,
            matchedVariantRelPath: matchedVariantRel,
            preservedForeignAuxKexts: foreignKexts,
            plannedPaths: planned,
            vulkanICDInstalled: options.installVulkanICD,
            vaDriverInstalled: hasVADriver,
            zinkGLBundleInstalled: hasZinkGLBundle,
            denylistPreservedOnUpgrade: willPreserveOrMigrateDenylist,
            firmwareStagedCount: payloadFwFiles.count,
            legacyAuxKCKextsDetected: legacyAuxKCKextsDetected,
            mediaExtension: mediaExtReg.status,
            backupDirectory: backupDir.path,
            message: isBootKC
                ? "Installed Garnet \(verified.garnetVersion) Data-volume components and \(payloadFwFiles.count) externalized firmware file(s) (Full SIP BootKC mode; /Library/Extensions, AuxKC & ESP untouched)\(cacheNote)\(watchdogNote)\(usrLocalVulkanNote). Configure EFI/OC/Kexts/ with garnetctl configure-oc --mode bootkc (or OpenCore Assistant) and reboot.\(legacyAuxAdvisory)"
                : "Installed Garnet \(verified.garnetVersion) (layout \(matchedShortId)) to system disk & AuxKC\(cacheNote)\(watchdogNote)\(usrLocalVulkanNote); reboot required to activate. ESP was not modified."
        )
    }

    public static func uninstall(options: UninstallOptions, env: HostEnvironment) throws -> UninstallPlanResult {
        let isSandbox = env.sysRoot.path != "/"
        if !options.dryRun {
            if !isSandbox && env.effectiveUID != 0 {
                throw SystemInstallError.permissionDenied("Real system disk uninstall requires root privileges")
            }
            if isSandbox && env.effectiveUID != 0 && !options.allowNonRootSandbox {
                throw SystemInstallError.permissionDenied("Sandbox uninstall requires allowNonRootSandbox=true when non-root")
            }
        }

        let auxState = try inspectAuxKCState(env: env, allowUnreadableInDryRun: options.dryRun)
        let foreignKexts = auxState.foreignKexts
        let fm = FileManager.default
        let hasGarnetOrRetiredInLE = (["\(extensionsDir)/Garnet.kext", "\(extensionsDir)/GarnetAccel.kext"]
            + retiredSystemPaths.filter { $0.hasPrefix("\(extensionsDir)/") })
            .contains { fm.fileExists(atPath: env.url(forSystemPath: $0).path) }
        let needsAuxKCMutation = auxState.hasGarnetOrRetired || hasGarnetOrRetiredInLE

        var managedPaths = [
            "\(extensionsDir)/Garnet.kext",
            "\(extensionsDir)/GarnetAccel.kext",
            "\(gpuBundlesDir)/GarnetMetal.bundle",
            GarnetPaths.vaDriverBundlePath,
            GarnetPaths.zinkGLBundlePath,
            "/Library/Audio/Plug-Ins/HAL/GarnetDisplayAudio.driver",
            "/Library/Audio/Plug-Ins/HAL/GarnetDisplayAudioPlugIn.driver",
            "/usr/local/lib/libgarnetopencl.dylib",
            "/etc/OpenCL/vendors/garnet.icd",
            GarnetPaths.vulkanAFMFLayerPath,
            "/Library/Vulkan/implicit_layer.d/garnet_afmf_layer.json",
            "/usr/local/lib/libgarnet_afmf_layer.dylib",
            "/Library/Vulkan/lib/libgarnet_afmf_layer.dylib",
            "\(launchDaemonsDir)/com.garnet.native-translate.plist",
            "\(launchDaemonsDir)/org.garnet.cache-janitor.plist",
            "\(GarnetPaths.launchAgentsDir)/org.garnet.cache-janitor.plist",
            GarnetPaths.recoveryDaemonPath,
            GarnetPaths.vulkanEnvAgentPath,
            GarnetPaths.vulkanRoutingConfigPath,
            GarnetPaths.openglEnvAgentPath,
            GarnetPaths.openglRoutingConfigPath,
            GarnetPaths.selfContainedCLIPath,
            GarnetPaths.vulkanICDDir,
            GarnetPaths.vulkanLibDir,
            GarnetPaths.vulkanMvkBridgeDir,
            GarnetPaths.vulkanCXRootMirrorDir,
            GarnetPaths.openglRootDir,
            radvAppBinPath
        ]
        for rel in nativeSupportFiles {
            managedPaths.append("\(nativeSupportDir)/\(rel)")
        }
        managedPaths.append("\(nativeSupportDir)/profile")
        managedPaths.append("\(nativeSupportDir)/variants/index.json")
        managedPaths.append(GarnetPaths.firmwareDir)
        managedPaths.append(GarnetPaths.xlateDumpDir)
        managedPaths.append(GarnetPaths.spvCacheDir)
        if options.removeDenylist {
            managedPaths.append(DenylistManager.denylistPath)
            managedPaths.append(GarnetPaths.vulkanDenylistPath)
            managedPaths.append(GarnetPaths.openglDenylistPath)
        }
        managedPaths.append(contentsOf: retiredSystemPaths)
        managedPaths.append(contentsOf: GarnetPaths.legacyRuntimeCleanupPaths)

        // Enumerate runtime/kill-switch markers under /private/tmp and /private/var/tmp matching garnet-* or rdna4m-*
        var seenPaths = Set(managedPaths)
        for tmpDir in ["/private/tmp", "/private/var/tmp"] {
            let tmpURL = env.url(forSystemPath: tmpDir)
            if let names = try? fm.contentsOfDirectory(atPath: tmpURL.path) {
                for name in names.sorted() where name.hasPrefix("garnet-") || name.hasPrefix("rdna4m-") {
                    let candidate = "\(tmpDir)/\(name)"
                    let candURL = env.url(forSystemPath: candidate)
                    if let attrs = try? fm.attributesOfItem(atPath: candURL.path),
                       (attrs[.type] as? FileAttributeType) == .typeSymbolicLink {
                        continue
                    }
                    if seenPaths.insert(candidate).inserted {
                        managedPaths.append(candidate)
                    }
                }
            }
        }

        let newDenylistURL = env.url(forSystemPath: DenylistManager.denylistPath)
        let legacyDenylistURL = env.url(forSystemPath: GarnetPaths.legacyDenylistPath)
        let migrateLegacyDenylistBeforeCleanup = !options.removeDenylist
            && !fm.fileExists(atPath: newDenylistURL.path)
            && fm.fileExists(atPath: legacyDenylistURL.path)

        let vaUninstallURL = env.url(forSystemPath: GarnetPaths.vaDriverBundlePath)
        try assertNotSymlink(url: vaUninstallURL)
        let zinkUninstallURL = env.url(forSystemPath: GarnetPaths.zinkGLBundlePath)
        try assertNotSymlink(url: zinkUninstallURL)
        let existingTargets = managedPaths.filter { fm.fileExists(atPath: env.url(forSystemPath: $0).path) }
        if existingTargets.contains(GarnetPaths.vaDriverBundlePath) {
            try verifyManagedVADriverIdentity(at: vaUninstallURL)
        }
        if existingTargets.contains(GarnetPaths.zinkGLBundlePath) {
            try verifyManagedZinkGLBundleIdentity(at: zinkUninstallURL)
        }
        let auxRemoved = needsAuxKCMutation && foreignKexts.isEmpty

        if options.dryRun {
            return UninstallPlanResult(
                executed: false,
                dryRun: true,
                removedPaths: existingTargets,
                preservedDenylist: !options.removeDenylist,
                preservedForeignAuxKexts: foreignKexts,
                auxKCRemoved: auxRemoved,
                backupDirectory: nil,
                message: needsAuxKCMutation
                    ? "Dry-run: would remove \(existingTargets.count) path(s), preserve \(foreignKexts.count) foreign AuxKC kext(s); ESP untouched"
                    : "Dry-run: would remove \(existingTargets.count) path(s); AuxKC untouched (no Garnet kexts in AuxKC or /Library/Extensions); ESP untouched"
            )
        }

        let symlinkCheckTargets = needsAuxKCMutation ? (existingTargets + [auxKCPath]) : existingTargets
        for abs in symlinkCheckTargets {
            try assertNotSymlink(url: env.url(forSystemPath: abs))
        }
        if migrateLegacyDenylistBeforeCleanup {
            try assertNotSymlink(url: legacyDenylistURL)
            try assertNotSymlink(url: newDenylistURL)
        }

        try checkGPUBundlesSIPWritable(
            env: env,
            targetPaths: existingTargets,
            operation: "uninstall"
        )

        // Build & verify replacement foreign-only AuxKC BEFORE booting out LaunchDaemons or deleting any files.
        let uninstallStageDir = fm.temporaryDirectory.appendingPathComponent("garnet-uninstall-stage-\(UUID().uuidString)")
        var stagedAuxKCURL: URL? = nil
        defer { try? fm.removeItem(at: uninstallStageDir) }
        if needsAuxKCMutation && !foreignKexts.isEmpty {
            try fm.createDirectory(at: uninstallStageDir, withIntermediateDirectories: true)
            let tmpAuxURL = uninstallStageDir.appendingPathComponent("AuxiliaryKernelExtensions.kc")
            var kmArgs = [
                "create", "-n", "aux", "-x", "-z", "--force", "--allow-missing-kdk",
                "-B", env.url(forSystemPath: env.bootKCPath).path,
                "-S", env.url(forSystemPath: env.systemKCPath).path,
                "-A", tmpAuxURL.path
            ]
            for fk in foreignKexts {
                kmArgs.append("-p")
                kmArgs.append(resolveForeignKextURL(fk.bundlePath, env: env).path)
            }
            let kmCreate = env.runner.run("/usr/bin/kmutil", kmArgs)
            if kmCreate.exitCode != 0 {
                throw SystemInstallError.kmutilFailed("kmutil create aux during uninstall failed: \(kmCreate.stderr)")
            }
            let kmVerify = env.runner.run("/usr/bin/kmutil", ["inspect", "-A", tmpAuxURL.path, "--show-prelink-info", "--no-header"])
            if kmVerify.exitCode != 0 {
                throw SystemInstallError.kmutilFailed("kmutil inspect during uninstall failed: \(kmVerify.stderr)")
            }
            let verifiedIDs = Set(try parsePrelinkInfoEntries(from: kmVerify.stdout).map { $0.bundleID })
            for fk in foreignKexts where !verifiedIDs.contains(fk.bundleID) {
                throw SystemInstallError.kmutilFailed("Uninstall AuxKC rebuild dropped foreign kext \(fk.bundleID)")
            }
            stagedAuxKCURL = tmpAuxURL
        }

        let backupsRoot = env.url(forSystemPath: GarnetPaths.backupsDir)
        let timestamp = ISO8601DateFormatter().string(from: Date()).replacingOccurrences(of: ":", with: "")
        let backupDir = backupsRoot.appendingPathComponent("uninstall-\(timestamp)-\(UUID().uuidString.prefix(6))")
        try fm.createDirectory(at: backupDir, withIntermediateDirectories: true)

        var journal: [(target: URL, backup: URL?)] = []
        var journaledPaths: Set<String> = []
        var backupIndex = 0
        var bootedOutDaemonPlists: [String] = []

        func recordAndBackup(target: URL) throws {
            let key = target.standardizedFileURL.path
            guard journaledPaths.insert(key).inserted else { return }
            try assertNotSymlink(url: target)
            if fm.fileExists(atPath: target.path) {
                let bak = backupDir.appendingPathComponent("item-\(backupIndex)-\(target.lastPathComponent)")
                backupIndex += 1
                try fm.copyItem(at: target, to: bak)
                journal.append((target, bak))
            } else {
                journal.append((target, nil))
            }
        }

        func rollback() {
            for item in journal.reversed() {
                restoreJournaledItem(target: item.target, backup: item.backup, isSandbox: isSandbox, env: env)
            }
            if !isSandbox {
                for plistPath in bootedOutDaemonPlists {
                    if fm.fileExists(atPath: env.url(forSystemPath: plistPath).path) {
                        _ = env.runner.run("/bin/launchctl", ["bootstrap", "system", plistPath])
                    }
                }
            }
            if backupIndex == 0 {
                try? fm.removeItem(at: backupDir)
            }
        }

        do {
            if !isSandbox {
                for lbl in bootoutLabelsForUninstall(skipRecoveryDaemonBootout: options.skipRecoveryDaemonBootout) {
                    let wasLoaded = env.runner.run("/bin/launchctl", ["print", "system/\(lbl)"]).exitCode == 0
                    let plistPath = "\(launchDaemonsDir)/\(lbl).plist"
                    if wasLoaded && fm.fileExists(atPath: env.url(forSystemPath: plistPath).path) {
                        bootedOutDaemonPlists.append(plistPath)
                    }
                    _ = env.runner.run("/bin/launchctl", ["bootout", "system/\(lbl)"])
                }
                if let guiUID = activeConsoleUIDForUninstall(env: env) {
                    _ = env.runner.run("/bin/launchctl", ["bootout", "gui/\(guiUID)/\(GarnetPaths.cacheJanitorAgentLabel)"])
                }
            }

            // Preserve unmigrated v0.1.0 denylist before deleting legacy RDNA4/native directory
            if migrateLegacyDenylistBeforeCleanup {
                try recordAndBackup(target: newDenylistURL)
                try fm.createDirectory(at: newDenylistURL.deletingLastPathComponent(), withIntermediateDirectories: true)
                try fm.copyItem(at: legacyDenylistURL, to: newDenylistURL)
                try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: newDenylistURL.path)
            }

            for abs in existingTargets {
                let u = env.url(forSystemPath: abs)
                if fm.fileExists(atPath: u.path) {
                    try recordAndBackup(target: u)
                    try fm.removeItem(at: u)
                }
            }
            removeLegacyTranslateSockets(env: env)
            let variantsDir = env.url(forSystemPath: "\(nativeSupportDir)/variants")
            if fm.fileExists(atPath: variantsDir.path) {
                try? fm.removeItem(at: variantsDir)
            }

            if needsAuxKCMutation {
                let auxURL = env.url(forSystemPath: auxKCPath)
                if foreignKexts.isEmpty {
                    if fm.fileExists(atPath: auxURL.path) {
                        try recordAndBackup(target: auxURL)
                        try fm.removeItem(at: auxURL)
                    }
                } else if let tmpAuxURL = stagedAuxKCURL {
                    try recordAndBackup(target: auxURL)
                    try replaceItem(from: tmpAuxURL, to: auxURL)
                    try? fm.setAttributes([.posixPermissions: 0o600], ofItemAtPath: auxURL.path)
                    if !isSandbox && env.effectiveUID == 0 {
                        _ = env.runner.run("/usr/sbin/chown", ["root:wheel", auxURL.path])
                    }
                }
            }
        } catch let err as SystemInstallError {
            rollback()
            throw err
        } catch {
            rollback()
            throw SystemInstallError.transactionFailed("\(error)")
        }

        let clearedIconCaches = clearIconCachesBestEffort(env: env)
        let clearedNVRAMKeys = clearBootWatchdogAndRecoveryNVRAMBestEffort(env: env)
        let vulkanCleanupActions = VulkanRoutingManager.performUninstallCleanup(env: env, dryRun: false)
        let openglCleanupActions = OpenGLRoutingManager.performUninstallCleanup(env: env, dryRun: false)
        removeUserCacheJanitorLaunchAgents(env: env)
        let vulkanRootURL = env.url(forSystemPath: GarnetPaths.vulkanRootDir)
        if let remaining = try? fm.contentsOfDirectory(atPath: vulkanRootURL.path), remaining.isEmpty {
            try? fm.removeItem(at: vulkanRootURL)
        }
        let cacheNote = clearedIconCaches.isEmpty ? "" : "; cleared \(clearedIconCaches.count) macOS icon cache path(s)"
        let nvramNote = clearedNVRAMKeys.isEmpty ? "" : "; cleared \(clearedNVRAMKeys.count) Garnet NVRAM watchdog/recovery key(s)"
        let vkNote = vulkanCleanupActions.isEmpty ? "" : "; cleaned \(vulkanCleanupActions.count) Vulkan routing action(s)"
        let glNote = openglCleanupActions.isEmpty ? "" : "; cleaned \(openglCleanupActions.count) OpenGL 4.6 action(s)"

        return UninstallPlanResult(
            executed: true,
            dryRun: false,
            removedPaths: existingTargets,
            preservedDenylist: !options.removeDenylist,
            preservedForeignAuxKexts: foreignKexts,
            auxKCRemoved: auxRemoved,
            backupDirectory: backupDir.path,
            message: "Uninstalled Garnet system-disk components (\(foreignKexts.count) foreign AuxKC kext(s) preserved)\(cacheNote)\(nvramNote)\(vkNote)\(glNote); reboot required. Remember to disable GarnetPCIBarCompat.kext / garnet* boot-args in OpenCore if reverting completely."
        )
    }

    public static func rebuildAuxKC(options: RebuildAuxOptions = RebuildAuxOptions(), env: HostEnvironment) throws -> RebuildAuxResult {
        let isSandbox = env.sysRoot.path != "/"
        let fm = FileManager.default
        var diagnostics: [String] = []

        // 1. Verify SIP policy allows AuxKC rebuild (bits 0x003; SSV 0x0800 not required).
        let sip = env.readSIPStatus()
        guard sip.readyForAuxKC else {
            throw SystemInstallError.preflightFailed(
                "SIP blocks AuxKC rebuild (\(sip.detail)). Set OpenCore csr-active-config = <03000000> (0x0003) and reboot."
            )
        }
        diagnostics.append("SIP verified for AuxKC rebuild (\(sip.csrActiveConfigHex ?? "custom"))")

        if !options.dryRun {
            if !isSandbox && env.effectiveUID != 0 {
                throw SystemInstallError.permissionDenied("Real system disk AuxKC rebuild requires root privileges (use Garnet.app elevation or sudo garnetctl rebuild-aux)")
            }
            if isSandbox && env.effectiveUID != 0 && !options.allowNonRootSandbox {
                throw SystemInstallError.permissionDenied("Sandbox AuxKC rebuild requires allowNonRootSandbox=true when non-root")
            }
        }

        // 2. Reject symlinks and verify installed Garnet.kext & GarnetAccel.kext identity + ownership.
        let extDirURL = env.url(forSystemPath: extensionsDir)
        let kcDirURL = env.url(forSystemPath: "/Library/KernelCollections")
        let auxURL = env.url(forSystemPath: auxKCPath)
        let garnetURL = env.url(forSystemPath: "\(extensionsDir)/Garnet.kext")
        let accelURL = env.url(forSystemPath: "\(extensionsDir)/GarnetAccel.kext")

        for u in [extDirURL, kcDirURL, auxURL, garnetURL, accelURL, env.url(forSystemPath: GarnetPaths.backupsDir)] {
            try assertNotSymlink(url: u)
        }

        func verifyInstalledKext(_ kextURL: URL, expectedBundleID: String) throws {
            var st = stat()
            guard lstat(kextURL.path, &st) == 0 else {
                throw SystemInstallError.preflightFailed("Missing installed kext: \(kextURL.path)")
            }
            if (st.st_mode & S_IFMT) == S_IFLNK {
                throw SystemInstallError.symlinkRefused(kextURL.path)
            }
            guard (st.st_mode & S_IFMT) == S_IFDIR else {
                throw SystemInstallError.preflightFailed("Expected regular kext bundle directory at \(kextURL.path)")
            }
            if !isSandbox && st.st_uid != 0 {
                throw SystemInstallError.preflightFailed("Refusing non-root-owned kext at \(kextURL.path) (uid=\(st.st_uid))")
            }
            let plistURL = kextURL.appendingPathComponent("Contents/Info.plist")
            try assertNotSymlink(url: plistURL)
            guard let data = try? Data(contentsOf: plistURL),
                  let dict = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any],
                  let bid = dict["CFBundleIdentifier"] as? String,
                  bid == expectedBundleID else {
                throw SystemInstallError.preflightFailed(
                    "Installed kext at \(kextURL.path) failed CFBundleIdentifier check (expected \(expectedBundleID))"
                )
            }
        }

        try verifyInstalledKext(garnetURL, expectedBundleID: garnetBundleID)
        try verifyInstalledKext(accelURL, expectedBundleID: accelBundleID)
        diagnostics.append("Verified installed Garnet.kext (\(garnetBundleID)) and GarnetAccel.kext (\(accelBundleID))")

        // 3. Fail-closed host KernelCollection layout verification against installed layout-fingerprint.json.
        let fpURL = env.url(forSystemPath: "\(nativeSupportDir)/layout-fingerprint.json")
        try assertNotSymlink(url: fpURL)
        guard fm.fileExists(atPath: fpURL.path) else {
            throw SystemInstallError.preflightFailed(
                "Missing installed layout fingerprint at \(fpURL.path); reinstall Garnet to restore layout metadata before rebuilding AuxKC."
            )
        }
        let layoutRes: LayoutMatchResult
        do {
            layoutRes = try MachOKCVerifier.verifyInstalledLayout(
                fingerprintURL: fpURL,
                bootKCPath: env.url(forSystemPath: env.bootKCPath).path,
                systemKCPath: env.url(forSystemPath: env.systemKCPath).path
            )
        } catch {
            throw SystemInstallError.preflightFailed("Host KernelCollection layout verification failed: \(error)")
        }
        guard layoutRes.matched else {
            throw SystemInstallError.preflightFailed(
                "Installed GarnetAccel layout (\(layoutRes.matchedShortId ?? "unknown")) is incompatible with the current host KernelCollection: \(layoutRes.summary). Install an updated Garnet release before rebuilding AuxKC."
            )
        }
        diagnostics.append(layoutRes.summary)

        // 4. Preserve all existing third-party AuxKC extensions (and never touch userspace bundles or ESP).
        let foreignKexts = try inspectAuxKCForeignKexts(env: env, allowUnreadableInDryRun: options.dryRun)
        diagnostics.append("Preserving \(foreignKexts.count) third-party AuxKC extension(s); userspace bundles and ESP untouched")

        if options.dryRun {
            return RebuildAuxResult(
                executed: false,
                dryRun: true,
                verifiedLayoutId: layoutRes.matchedLayoutId,
                verifiedShortId: layoutRes.matchedShortId,
                preservedForeignAuxKexts: foreignKexts,
                backupDirectory: nil,
                auxKCPath: auxKCPath,
                diagnostics: diagnostics,
                message: "Dry-run passed: installed kexts and layout \(layoutRes.matchedShortId ?? "?") match host KC; would rebuild \(auxKCPath) preserving \(foreignKexts.count) foreign kext(s) (ESP & userspace untouched)."
            )
        }

        // 5. Build & verify AuxKC in stageDir FIRST so failed kmutil never touches existing AuxKC;
        //    then back up and atomically swap into place with non-destructive rollback on commit error.
        let stageDir = fm.temporaryDirectory.appendingPathComponent("garnet-rebuild-aux-\(UUID().uuidString)")
        try fm.createDirectory(at: stageDir, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: stageDir) }

        let tmpAuxURL = stageDir.appendingPathComponent("AuxiliaryKernelExtensions.kc")
        var kmArgs = [
            "create", "-n", "aux", "-x", "-z", "--force", "--allow-missing-kdk",
            "-B", env.url(forSystemPath: env.bootKCPath).path,
            "-S", env.url(forSystemPath: env.systemKCPath).path,
            "-A", tmpAuxURL.path
        ]
        for fk in foreignKexts {
            kmArgs.append("-p")
            kmArgs.append(resolveForeignKextURL(fk.bundlePath, env: env).path)
        }
        kmArgs.append("-p")
        kmArgs.append(garnetURL.path)
        kmArgs.append("-p")
        kmArgs.append(accelURL.path)

        let kmCreate = env.runner.run("/usr/bin/kmutil", kmArgs)
        if kmCreate.exitCode != 0 {
            throw SystemInstallError.kmutilFailed("kmutil create aux failed (\(kmCreate.exitCode)): \(kmCreate.stderr)")
        }

        let kmVerify = env.runner.run("/usr/bin/kmutil", ["inspect", "-A", tmpAuxURL.path, "--show-prelink-info", "--no-header"])
        if kmVerify.exitCode != 0 {
            throw SystemInstallError.kmutilFailed("kmutil verify rebuilt AuxKC failed: \(kmVerify.stderr)")
        }
        let verifiedEntries = try parsePrelinkInfoEntries(from: kmVerify.stdout)
        let verifiedIDs = Set(verifiedEntries.map { $0.bundleID })
        guard verifiedIDs.contains(garnetBundleID), verifiedIDs.contains(accelBundleID) else {
            throw SystemInstallError.kmutilFailed("Rebuilt AuxKC missing \(garnetBundleID) or \(accelBundleID)")
        }
        for fk in foreignKexts where !verifiedIDs.contains(fk.bundleID) {
            throw SystemInstallError.kmutilFailed("Rebuilt AuxKC dropped foreign kext \(fk.bundleID)")
        }

        let backupsRoot = env.url(forSystemPath: GarnetPaths.backupsDir)
        let timestamp = ISO8601DateFormatter().string(from: Date()).replacingOccurrences(of: ":", with: "")
        let backupDir = backupsRoot.appendingPathComponent("rebuild-aux-\(timestamp)-\(UUID().uuidString.prefix(6))")
        try fm.createDirectory(at: backupDir, withIntermediateDirectories: true)

        let hadExistingAux = fm.fileExists(atPath: auxURL.path)
        let auxBackupURL = backupDir.appendingPathComponent("AuxiliaryKernelExtensions.kc")
        if hadExistingAux {
            try fm.copyItem(at: auxURL, to: auxBackupURL)
            diagnostics.append("Backed up existing AuxKC to \(auxBackupURL.path)")
        }

        var mutatedAuxKC = false
        do {
            try fm.createDirectory(at: kcDirURL, withIntermediateDirectories: true)
            mutatedAuxKC = true
            try replaceItem(from: tmpAuxURL, to: auxURL)
            try? fm.setAttributes([.posixPermissions: 0o600], ofItemAtPath: auxURL.path)
            if !isSandbox && env.effectiveUID == 0 {
                _ = env.runner.run("/usr/sbin/chown", ["root:wheel", auxURL.path])
            }
            diagnostics.append("Atomically installed verified AuxKC at \(auxKCPath)")
        } catch let err as SystemInstallError {
            if mutatedAuxKC {
                restoreJournaledItem(target: auxURL, backup: hadExistingAux ? auxBackupURL : nil, isSandbox: isSandbox, env: env)
            }
            throw err
        } catch {
            if mutatedAuxKC {
                restoreJournaledItem(target: auxURL, backup: hadExistingAux ? auxBackupURL : nil, isSandbox: isSandbox, env: env)
            }
            throw SystemInstallError.transactionFailed("\(error)")
        }

        var watchdogRebuildNote = ""
        if !isSandbox {
            let wdKey = DiagnosticsManager.bootWatchdogNVRAMKey
            let wdRead = env.runner.run("/usr/sbin/nvram", [wdKey])
            let wdVal = (wdRead.exitCode == 0) ? DiagnosticsManager.nvramValue(from: wdRead.stdout, key: wdKey) : nil
            let wdCount = BootWatchdogStatus.parseFailCount(wdVal)
            if wdCount >= 2 {
                let rearm = armPostInstallBootWatchdog(env: env)
                if rearm.armed {
                    diagnostics.append("Reset parked boot watchdog in NVRAM (GarnetBootWatchdog=\(wdCount) -> 1)")
                    watchdogRebuildNote = "; reset parked boot watchdog (GarnetBootWatchdog=1)"
                } else {
                    let warn = rearm.warning ?? "boot watchdog remains parked (GarnetBootWatchdog=\(wdCount)); run sudo garnetctl watchdog reset before rebooting"
                    diagnostics.append("WARNING: \(warn)")
                    watchdogRebuildNote = "; WARNING: \(warn)"
                }
            }
        }

        return RebuildAuxResult(
            executed: true,
            dryRun: false,
            verifiedLayoutId: layoutRes.matchedLayoutId,
            verifiedShortId: layoutRes.matchedShortId,
            preservedForeignAuxKexts: foreignKexts,
            backupDirectory: backupDir.path,
            auxKCPath: auxKCPath,
            diagnostics: diagnostics,
            message: "Rebuilt \(auxKCPath) (layout \(layoutRes.matchedShortId ?? "?"), \(foreignKexts.count) foreign AuxKC kext(s) preserved; userspace bundles and ESP untouched)\(watchdogRebuildNote). Reboot required to activate."
        )
    }

    public static func exportPCIBarCompat(fromPayload payloadURL: URL, toDestination destDir: URL) throws -> URL {
        let src = payloadURL.appendingPathComponent("optional/GarnetPCIBarCompat.kext")
        var isDir: ObjCBool = false
        guard FileManager.default.fileExists(atPath: src.path, isDirectory: &isDir), isDir.boolValue else {
            throw SystemInstallError.payloadInvalid("optional/GarnetPCIBarCompat.kext missing in payload")
        }
        try FileManager.default.createDirectory(at: destDir, withIntermediateDirectories: true)
        let dst = destDir.appendingPathComponent("GarnetPCIBarCompat.kext")
        try replaceItem(from: src, to: dst)
        return dst
    }

    public static func exportRecoverEFI(fromPayload payloadURL: URL, toDestination destDir: URL) throws -> URL {
        let src = payloadURL.appendingPathComponent("optional/GarnetRecover.efi")
        try assertNotSymlink(url: src)
        var isDir: ObjCBool = false
        guard FileManager.default.fileExists(atPath: src.path, isDirectory: &isDir), !isDir.boolValue else {
            throw SystemInstallError.payloadInvalid("optional/GarnetRecover.efi missing in payload")
        }
        do {
            try PayloadVerifier.verifyPE32PlusEFI(at: src)
        } catch {
            throw SystemInstallError.payloadInvalid("\(error)")
        }
        try FileManager.default.createDirectory(at: destDir, withIntermediateDirectories: true)
        let dst = destDir.appendingPathComponent("GarnetRecover.efi")
        try replaceItem(from: src, to: dst)
        return dst
    }

    public static func exportAnchorInjector(fromPayload payloadURL: URL, toDestination destDir: URL) throws -> URL {
        let src = payloadURL.appendingPathComponent("optional/GarnetAnchorInjector.kext")
        try assertNotSymlink(url: src)
        var isDir: ObjCBool = false
        guard FileManager.default.fileExists(atPath: src.path, isDirectory: &isDir), isDir.boolValue else {
            throw SystemInstallError.payloadInvalid("optional/GarnetAnchorInjector.kext missing in payload (build with GARNET_SIGN_CA_DIR)")
        }
        try FileManager.default.createDirectory(at: destDir, withIntermediateDirectories: true)
        let dst = destDir.appendingPathComponent("GarnetAnchorInjector.kext")
        try replaceItem(from: src, to: dst)
        return dst
    }

    public static func exportAMFIAnchor(fromPayload payloadURL: URL, toDestination destDir: URL) throws -> URL? {
        let src = payloadURL.appendingPathComponent("optional/AMFIAnchor.kext")
        try assertNotSymlink(url: src)
        var isDir: ObjCBool = false
        guard FileManager.default.fileExists(atPath: src.path, isDirectory: &isDir), isDir.boolValue else {
            return nil
        }
        try FileManager.default.createDirectory(at: destDir, withIntermediateDirectories: true)
        let dst = destDir.appendingPathComponent("AMFIAnchor.kext")
        try replaceItem(from: src, to: dst)
        return dst
    }

    /// Arm the one-shot post-install boot watchdog (GarnetBootWatchdog=1) so the first boot
    /// after install/upgrade increments 1 -> 2 ("armed"), hard power-cycle auto-parks the next boot,
    /// an unhealthy desktop triggers a one-shot recovery reboot, and the first healthy desktop clears
    /// NVRAM back to zero-wear standby (0). Verifies readback so a failed overwrite of a parked
    /// watchdog (>= 2) surfaces an explicit recovery action instead of failing silently.
    public static func armPostInstallBootWatchdog(env: HostEnvironment) -> (armed: Bool, warning: String?) {
        if env.sysRoot.path != "/" {
            return (false, "skipped one-shot boot watchdog NVRAM arming on test sysroot (\(env.sysRoot.path))")
        }
        let key = DiagnosticsManager.bootWatchdogNVRAMKey
        let beforeRes = env.runner.run("/usr/sbin/nvram", [key])
        let beforeVal = (beforeRes.exitCode == 0) ? DiagnosticsManager.nvramValue(from: beforeRes.stdout, key: key) : nil
        let beforeCount = BootWatchdogStatus.parseFailCount(beforeVal)

        let arg = "\(key)=1"
        let res = env.runner.run("/usr/sbin/nvram", [arg])
        let afterRes = env.runner.run("/usr/sbin/nvram", [key])
        let afterVal = (afterRes.exitCode == 0) ? DiagnosticsManager.nvramValue(from: afterRes.stdout, key: key) : nil
        let afterCount = BootWatchdogStatus.parseFailCount(afterVal)

        if res.exitCode == 0 && afterCount == 1 {
            return (true, nil)
        }

        let reason: String
        if res.exitCode != 0 {
            let detail = res.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
            reason = detail.isEmpty ? "nvram exited \(res.exitCode)" : detail
        } else {
            reason = "readback returned \(afterVal ?? "<empty>") instead of 1"
        }

        if afterCount >= 2 || beforeCount >= 2 {
            let parkedCount = afterCount >= 2 ? afterCount : beforeCount
            return (
                false,
                "ACTION REQUIRED: boot watchdog is still PARKED in NVRAM (GarnetBootWatchdog=\(parkedCount)) because arming \(arg) failed (\(reason)). Run sudo garnetctl watchdog reset (or click Reset Watchdog & Re-enable in Garnet.app) before rebooting or Garnet will stay paused."
            )
        }
        return (false, "could not write \(arg) (\(reason))")
    }

    /// Best-effort deletion of GarnetBootWatchdog and recovery NVRAM keys after live-root uninstall
    /// commit (matching recover-uninstall.sh). Never touches host NVRAM on test sysroots.
    @discardableResult
    public static func clearBootWatchdogAndRecoveryNVRAMBestEffort(env: HostEnvironment) -> [String] {
        guard env.sysRoot.path == "/" else { return [] }
        let keys = [
            DiagnosticsManager.bootWatchdogNVRAMKey,
            DiagnosticsManager.recoverActionNVRAMKey,
            DiagnosticsManager.recoverEspStatusNVRAMKey
        ]
        var cleared: [String] = []
        for key in keys {
            let res = env.runner.run("/usr/sbin/nvram", ["-d", key])
            if res.exitCode == 0 {
                cleared.append(key)
            }
        }
        _ = DiagnosticsManager.clearUnprovenWatchdogStrikeFile(env: env)
        return cleared
    }

    /// Best-effort deletion of macOS icon bitmap caches so iconservicesagent and Dock regenerate
    /// fresh icons after rebooting into a new (or removed) GarnetMetal stack. Never kills running
    /// daemons, never follows symlinks, and ignores missing/EPERM paths so install/uninstall cannot fail.
    @discardableResult
    public static func clearIconCachesBestEffort(env: HostEnvironment) -> [String] {
        let fm = FileManager.default
        var cleared: [String] = []

        func isRegularOrDir(_ url: URL) -> Bool {
            var st = stat()
            guard lstat(url.path, &st) == 0 else { return false }
            let kind = st.st_mode & S_IFMT
            return kind == S_IFREG || kind == S_IFDIR
        }

        func isRealDir(_ url: URL) -> Bool {
            var st = stat()
            return lstat(url.path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR
        }

        let sysStore = env.url(forSystemPath: GarnetPaths.systemIconCacheStorePath)
        if isRegularOrDir(sysStore) {
            do {
                try fm.removeItem(at: sysStore)
                cleared.append(GarnetPaths.systemIconCacheStorePath)
            } catch {}
        }

        let varFoldersURL = env.url(forSystemPath: GarnetPaths.varFoldersDir)
        if isRealDir(varFoldersURL),
           let buckets = try? fm.contentsOfDirectory(atPath: varFoldersURL.path) {
            for bucket in buckets.sorted() {
                let bucketURL = varFoldersURL.appendingPathComponent(bucket)
                guard isRealDir(bucketURL),
                      let users = try? fm.contentsOfDirectory(atPath: bucketURL.path) else {
                    continue
                }
                for userHash in users.sorted() {
                    let cDirURL = bucketURL.appendingPathComponent(userHash).appendingPathComponent("C")
                    guard isRealDir(cDirURL) else { continue }
                    for targetName in ["com.apple.iconservices", "com.apple.dock.iconcache"] {
                        let targetURL = cDirURL.appendingPathComponent(targetName)
                        guard isRegularOrDir(targetURL) else { continue }
                        do {
                            try fm.removeItem(at: targetURL)
                            cleared.append("\(GarnetPaths.varFoldersDir)/\(bucket)/\(userHash)/C/\(targetName)")
                        } catch {}
                    }
                }
            }
        }
        return cleared
    }

    private static func resolveForeignKextURL(_ bundlePath: String, env: HostEnvironment) -> URL {
        if env.sysRoot.path != "/" {
            let prefix = env.sysRoot.path.hasSuffix("/") ? env.sysRoot.path : env.sysRoot.path + "/"
            if bundlePath.hasPrefix(prefix) {
                return URL(fileURLWithPath: bundlePath)
            }
        }
        return env.url(forSystemPath: bundlePath)
    }

    private static func verifyManagedVADriverIdentity(at bundleURL: URL) throws {
        let plistURL = bundleURL.appendingPathComponent("Contents/Info.plist")
        try assertNotSymlink(url: bundleURL.appendingPathComponent("Contents"))
        try assertNotSymlink(url: plistURL)
        guard let data = try? Data(contentsOf: plistURL),
              let dict = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any],
              (dict["CFBundleIdentifier"] as? String) == GarnetPaths.vaDriverBundleID,
              (dict["CFBundleExecutable"] as? String) == GarnetPaths.vaDriverExecutableName else {
            throw SystemInstallError.preflightFailed(
                "Refusing unmanaged bundle at \(bundleURL.path) (expected \(GarnetPaths.vaDriverBundleID))"
            )
        }
    }

    private static func verifyManagedZinkGLBundleIdentity(at bundleURL: URL) throws {
        let contentsURL = bundleURL.appendingPathComponent("Contents")
        let plistURL = bundleURL.appendingPathComponent("Contents/Info.plist")
        let execURL = bundleURL.appendingPathComponent("Contents/MacOS/\(GarnetPaths.zinkGLExecutableName)")
        try assertNotSymlink(url: bundleURL)
        try assertNotSymlink(url: contentsURL)
        try assertNotSymlink(url: plistURL)
        try assertNotSymlink(url: execURL)
        var execSt = stat()
        guard lstat(execURL.path, &execSt) == 0, (execSt.st_mode & S_IFMT) == S_IFREG,
              let data = try? Data(contentsOf: plistURL),
              let dict = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any],
              (dict["CFBundleIdentifier"] as? String) == GarnetPaths.zinkGLBundleID,
              (dict["CFBundleExecutable"] as? String) == GarnetPaths.zinkGLExecutableName else {
            throw SystemInstallError.preflightFailed(
                "Refusing unmanaged bundle at \(bundleURL.path) (expected \(GarnetPaths.zinkGLBundleID))"
            )
        }
    }

    private static func verifyZinkGLBundlePayload(at bundleURL: URL) throws -> String {
        var st = stat()
        guard lstat(bundleURL.path, &st) == 0, (st.st_mode & S_IFMT) == S_IFDIR else {
            throw SystemInstallError.payloadInvalid("\(GarnetPaths.zinkGLPayloadRelPath) must be a directory")
        }
        try verifyManagedZinkGLBundleIdentity(at: bundleURL)
        let fm = FileManager.default
        if let enumr = fm.enumerator(atPath: bundleURL.path) {
            while let rel = enumr.nextObject() as? String {
                let itemURL = bundleURL.appendingPathComponent(rel)
                try assertNotSymlink(url: itemURL)
                let base = itemURL.lastPathComponent
                if base == "libvulkan_radeon.dylib" || base == "libgarnetxlate.dylib" {
                    throw SystemInstallError.payloadInvalid(
                        "\(GarnetPaths.zinkGLBundleName) must load shared /Library/Vulkan/lib instead of bundling duplicate \(rel)"
                    )
                }
            }
        }
        let resDir = bundleURL.appendingPathComponent("Contents/Resources")
        var resSt = stat()
        guard lstat(resDir.path, &resSt) == 0, (resSt.st_mode & S_IFMT) == S_IFDIR else {
            throw SystemInstallError.payloadInvalid("\(GarnetPaths.zinkGLBundleName) missing Contents/Resources directory")
        }
        for reqLib in ["libEGL.1.dylib", "libGLESv2.2.dylib", "libglfw.3.dylib"] {
            let libURL = resDir.appendingPathComponent(reqLib)
            try assertNotSymlink(url: libURL)
            var libSt = stat()
            guard lstat(libURL.path, &libSt) == 0, (libSt.st_mode & S_IFMT) == S_IFREG else {
                throw SystemInstallError.payloadInvalid("\(GarnetPaths.zinkGLBundleName) missing Contents/Resources/\(reqLib)")
            }
        }
        do {
            return try OpenGLRoutingManager.discoverSingleGalliumDylibName(inDirectory: resDir)
        } catch {
            throw SystemInstallError.payloadInvalid("\(GarnetPaths.zinkGLBundleName) Contents/Resources libgallium-*.dylib discovery failed: \(error)")
        }
    }

    private static func verifyManagedDisplayAudioIdentity(at bundleURL: URL) throws {
        let plistURL = bundleURL.appendingPathComponent("Contents/Info.plist")
        let execURL = bundleURL.appendingPathComponent("Contents/MacOS/\(GarnetPaths.displayAudioExecutableName)")
        try assertNotSymlink(url: bundleURL.appendingPathComponent("Contents"))
        try assertNotSymlink(url: plistURL)
        try assertNotSymlink(url: execURL)
        guard FileManager.default.isExecutableFile(atPath: execURL.path),
              let data = try? Data(contentsOf: plistURL),
              let dict = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any],
              (dict["CFBundleIdentifier"] as? String) == GarnetPaths.displayAudioBundleID,
              (dict["CFBundleExecutable"] as? String) == GarnetPaths.displayAudioExecutableName else {
            throw SystemInstallError.preflightFailed(
                "Refusing unmanaged bundle at \(bundleURL.path) (expected \(GarnetPaths.displayAudioBundleID))"
            )
        }
    }

    private static func verifyAFMFManifest(at url: URL) throws {
        let data: Data
        do {
            data = try Data(contentsOf: url)
        } catch {
            throw SystemInstallError.payloadInvalid("Cannot read \(afmfPayloadRelDir)/garnet_afmf_layer.json: \(error)")
        }
        guard let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
              let layer = obj["layer"] as? [String: Any],
              (layer["library_path"] as? String) == afmfDylibPath,
              (layer["name"] as? String) == "VK_LAYER_GARNET_afmf",
              let disableEnv = layer["disable_environment"] as? [String: String],
              disableEnv == ["GARNET_AFMF": "0"] else {
            throw SystemInstallError.payloadInvalid(
                "Invalid \(afmfPayloadRelDir)/garnet_afmf_layer.json (expected library_path=\(afmfDylibPath), name=VK_LAYER_GARNET_afmf, disable_environment={\"GARNET_AFMF\":\"0\"})"
            )
        }
    }

    private static func replaceFileAtomically(from src: URL, to dst: URL, posixPermissions: Int) throws {
        let fm = FileManager.default
        try assertNotSymlink(url: dst)
        let parent = dst.deletingLastPathComponent()
        try fm.createDirectory(at: parent, withIntermediateDirectories: true)
        let tmp = parent.appendingPathComponent(".\(dst.lastPathComponent).garnet-next-\(UUID().uuidString)")
        do {
            try fm.copyItem(at: src, to: tmp)
            try fm.setAttributes([.posixPermissions: posixPermissions], ofItemAtPath: tmp.path)
            try assertNotSymlink(url: dst)
            if rename(tmp.path, dst.path) != 0 {
                let code = errno
                throw NSError(
                    domain: NSPOSIXErrorDomain,
                    code: Int(code),
                    userInfo: [NSLocalizedDescriptionKey: "rename(\(tmp.path) -> \(dst.path)) failed with errno \(code)"]
                )
            }
        } catch {
            try? fm.removeItem(at: tmp)
            throw error
        }
    }

    private static func enforceVADriverPermissions(at bundleURL: URL) throws {
        let fm = FileManager.default
        let dirPaths = [
            bundleURL.path,
            bundleURL.appendingPathComponent("Contents").path,
            bundleURL.appendingPathComponent("Contents/MacOS").path
        ]
        for dirPath in dirPaths {
            try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: dirPath)
        }
        let resPath = bundleURL.appendingPathComponent("Contents/Resources").path
        var isDir: ObjCBool = false
        if fm.fileExists(atPath: resPath, isDirectory: &isDir), isDir.boolValue {
            try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: resPath)
        }
        try fm.setAttributes(
            [.posixPermissions: 0o755],
            ofItemAtPath: bundleURL.appendingPathComponent("Contents/MacOS/\(GarnetPaths.vaDriverExecutableName)").path
        )
        try fm.setAttributes(
            [.posixPermissions: 0o644],
            ofItemAtPath: bundleURL.appendingPathComponent("Contents/Info.plist").path
        )
        if let enumr = fm.enumerator(atPath: bundleURL.path) {
            while let rel = enumr.nextObject() as? String {
                let itemURL = bundleURL.appendingPathComponent(rel)
                var st = stat()
                guard lstat(itemURL.path, &st) == 0 else { continue }
                let ftype = st.st_mode & S_IFMT
                if ftype == S_IFDIR {
                    try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: itemURL.path)
                } else if ftype == S_IFREG {
                    let isExec = (rel == "Contents/MacOS/\(GarnetPaths.vaDriverExecutableName)")
                    try fm.setAttributes([.posixPermissions: isExec ? 0o755 : 0o644], ofItemAtPath: itemURL.path)
                }
            }
        }
    }

    private static func enforceZinkGLBundlePermissions(at bundleURL: URL) throws {
        let fm = FileManager.default
        let dirPaths = [
            bundleURL.path,
            bundleURL.appendingPathComponent("Contents").path,
            bundleURL.appendingPathComponent("Contents/MacOS").path,
            bundleURL.appendingPathComponent("Contents/Resources").path
        ]
        for dirPath in dirPaths {
            try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: dirPath)
        }
        try fm.setAttributes(
            [.posixPermissions: 0o755],
            ofItemAtPath: bundleURL.appendingPathComponent("Contents/MacOS/\(GarnetPaths.zinkGLExecutableName)").path
        )
        try fm.setAttributes(
            [.posixPermissions: 0o644],
            ofItemAtPath: bundleURL.appendingPathComponent("Contents/Info.plist").path
        )
        if let enumr = fm.enumerator(atPath: bundleURL.path) {
            while let rel = enumr.nextObject() as? String {
                let itemURL = bundleURL.appendingPathComponent(rel)
                var st = stat()
                guard lstat(itemURL.path, &st) == 0 else { continue }
                let ftype = st.st_mode & S_IFMT
                if ftype == S_IFDIR {
                    try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: itemURL.path)
                } else if ftype == S_IFREG {
                    let isExec = (rel == "Contents/MacOS/\(GarnetPaths.zinkGLExecutableName)") || rel.hasSuffix(".dylib")
                    try fm.setAttributes([.posixPermissions: isExec ? 0o755 : 0o644], ofItemAtPath: itemURL.path)
                }
            }
        }
    }

    private static func isSymlink(url: URL) -> Bool {
        var st = stat()
        return lstat(url.path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFLNK
    }

    private static func assertNotSymlink(url: URL) throws {
        if isSymlink(url: url) {
            throw SystemInstallError.symlinkRefused(url.path)
        }
    }

    private static func replaceItem(from src: URL, to dst: URL) throws {
        let fm = FileManager.default
        var srcSt = stat()
        guard lstat(src.path, &srcSt) == 0 else {
            throw NSError(
                domain: NSPOSIXErrorDomain,
                code: Int(errno),
                userInfo: [NSLocalizedDescriptionKey: "Source missing for replaceItem: \(src.path)"]
            )
        }
        try assertNotSymlink(url: dst)
        let parent = dst.deletingLastPathComponent()
        try fm.createDirectory(at: parent, withIntermediateDirectories: true)
        let tmp = parent.appendingPathComponent(".\(dst.lastPathComponent).garnet-stage-\(UUID().uuidString)")
        do {
            try fm.copyItem(at: src, to: tmp)
            try assertNotSymlink(url: dst)
            var dstSt = stat()
            if lstat(dst.path, &dstSt) != 0 {
                try fm.moveItem(at: tmp, to: dst)
                return
            }
            #if canImport(Darwin)
            do {
                _ = try fm.replaceItemAt(
                    dst,
                    withItemAt: tmp,
                    backupItemName: nil,
                    options: [.usingNewMetadataOnly]
                )
                return
            } catch {
                guard fm.fileExists(atPath: tmp.path) else { throw error }
            }
            #endif
            var dstCheck = stat()
            if lstat(dst.path, &dstCheck) != 0 {
                try fm.moveItem(at: tmp, to: dst)
                return
            }
            let oldTmp = parent.appendingPathComponent(".\(dst.lastPathComponent).garnet-old-\(UUID().uuidString)")
            try fm.moveItem(at: dst, to: oldTmp)
            do {
                try fm.moveItem(at: tmp, to: dst)
            } catch {
                try? fm.moveItem(at: oldTmp, to: dst)
                throw error
            }
            try? fm.removeItem(at: oldTmp)
        } catch {
            if fm.fileExists(atPath: tmp.path) {
                try? fm.removeItem(at: tmp)
            }
            throw error
        }
    }

    private static func restoreJournaledItem(
        target: URL,
        backup: URL?,
        isSandbox: Bool,
        env: HostEnvironment
    ) {
        let fm = FileManager.default
        if let bak = backup {
            var bakSt = stat()
            guard lstat(bak.path, &bakSt) == 0 else { return }
            do {
                try replaceItem(from: bak, to: target)
            } catch {
                return
            }
            let isAuxKC = (target.lastPathComponent == "AuxiliaryKernelExtensions.kc")
            if isAuxKC {
                try? fm.setAttributes([.posixPermissions: 0o600], ofItemAtPath: target.path)
            }
            if !isSandbox && env.effectiveUID == 0 {
                let p = target.path
                let isBundle = p.hasSuffix(".kext") || p.hasSuffix(".bundle") || p.hasSuffix(".driver")
                let isLaunchPlist = (p.hasPrefix("\(launchDaemonsDir)/") || p.hasPrefix("\(GarnetPaths.launchAgentsDir)/"))
                    && p.hasSuffix(".plist")
                if isAuxKC {
                    _ = env.runner.run("/usr/sbin/chown", ["root:wheel", p])
                    try? fm.setAttributes([.posixPermissions: 0o600], ofItemAtPath: p)
                } else if isBundle {
                    _ = env.runner.run("/usr/sbin/chown", ["-R", "root:wheel", p])
                    _ = env.runner.run("/bin/chmod", ["-R", "go-w,a+rX", p])
                    if target.lastPathComponent == GarnetPaths.vaDriverBundleName {
                        try? enforceVADriverPermissions(at: target)
                    } else if target.lastPathComponent == GarnetPaths.zinkGLBundleName {
                        try? enforceZinkGLBundlePermissions(at: target)
                    }
                } else if isLaunchPlist {
                    _ = env.runner.run("/usr/sbin/chown", ["root:wheel", p])
                    try? fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: p)
                } else if p == GarnetPaths.spvCacheDir {
                    _ = env.runner.run("/usr/sbin/chown", ["-hR", "nobody:nobody", p])
                    try? fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: p)
                } else if p == GarnetPaths.xlateDumpDir {
                    _ = env.runner.run("/usr/sbin/chown", ["-R", "root:wheel", p])
                    try? fm.setAttributes([.posixPermissions: 0o1777], ofItemAtPath: p)
                } else if p.hasPrefix("/Library/") || p.hasPrefix("/usr/local/") || p.hasPrefix("/etc/") {
                    _ = env.runner.run("/usr/sbin/chown", ["-R", "root:wheel", p])
                }
            }
        } else {
            var targetSt = stat()
            guard lstat(target.path, &targetSt) == 0,
                  (targetSt.st_mode & S_IFMT) != S_IFLNK else {
                return
            }
            try? fm.removeItem(at: target)
        }
    }

    private static func activeConsoleUIDForUninstall(env: HostEnvironment) -> UInt32? {
        if env.effectiveUID != 0 {
            return env.effectiveUID
        }
        var st = stat()
        if stat("/dev/console", &st) == 0 && st.st_uid != 0 {
            return st.st_uid
        }
        if let raw = ProcessInfo.processInfo.environment["SUDO_UID"], let uid = UInt32(raw), uid != 0 {
            return uid
        }
        return nil
    }

    private static func removeUserCacheJanitorLaunchAgents(env: HostEnvironment) {
        let fm = FileManager.default
        let isSandbox = env.sysRoot.path != "/"
        var candidateHomes: [URL] = []
        let usersDir = env.url(forSystemPath: "/Users")
        if let names = try? fm.contentsOfDirectory(atPath: usersDir.path) {
            for name in names.sorted() {
                candidateHomes.append(usersDir.appendingPathComponent(name))
            }
        }
        if !isSandbox,
           let guiUID = activeConsoleUIDForUninstall(env: env),
           let pw = getpwuid(guiUID),
           let dirPtr = pw.pointee.pw_dir {
            let homePath = String(cString: dirPtr)
            if !homePath.isEmpty {
                let homeURL = URL(fileURLWithPath: homePath)
                if !candidateHomes.contains(where: { $0.path == homeURL.path }) {
                    candidateHomes.append(homeURL)
                }
            }
        }
        for homeURL in candidateHomes {
            let libURL = homeURL.appendingPathComponent("Library")
            let agentsURL = libURL.appendingPathComponent("LaunchAgents")
            let plistURL = agentsURL.appendingPathComponent("\(GarnetPaths.cacheJanitorAgentLabel).plist")
            var safe = true
            for comp in [homeURL, libURL, agentsURL, plistURL] {
                var st = stat()
                if lstat(comp.path, &st) != 0 || (st.st_mode & S_IFMT) == S_IFLNK {
                    safe = false
                    break
                }
            }
            guard safe else { continue }
            var pst = stat()
            if lstat(plistURL.path, &pst) == 0 && (pst.st_mode & S_IFMT) == S_IFREG {
                _ = unlink(plistURL.path)
            }
        }
    }

    private static func writeDataReplacingItem(_ data: Data, to dst: URL) throws {
        let fm = FileManager.default
        try assertNotSymlink(url: dst)
        try fm.createDirectory(at: dst.deletingLastPathComponent(), withIntermediateDirectories: true)
        try data.write(to: dst, options: .atomic)
    }
}
