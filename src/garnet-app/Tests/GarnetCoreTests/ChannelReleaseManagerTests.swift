import Foundation
import CryptoKit
#if canImport(GarnetCore)
import GarnetCore
#endif

func runChannelReleaseManagerTests(tempRoot: URL, check: (String, Bool) -> Void) throws {
    let fm = FileManager.default
    let workDir = tempRoot.appendingPathComponent("channel-release-manager")
    try fm.createDirectory(at: workDir, withIntermediateDirectories: true)

    // 1. VERSION.json parsing against real garnet-version-v1 schema (cutting-edge & stable).
    let realCEVersionJSON = """
    {
      "schema": "garnet-version-v1",
      "semver": {
        "major": 0,
        "minor": 3,
        "patch": 0
      },
      "channel": "cutting-edge",
      "prerelease": "alpha.0",
      "bundle_build": 30000,
      "abi": {
        "native_grnt": "2.0",
        "metal_ops": 6,
        "display_ops": 3,
        "xlate_v4": 4,
        "fx_plugin": 1
      },
      "min_darwin_kernel": "24.0.0",
      "max_darwin_kernel": "25.99.99"
    }
    """
    let parsedCE = try ChannelReleaseManager.parseVersionJSON(Data(realCEVersionJSON.utf8))
    check("VERSION.json parser decodes real garnet-version-v1 cutting-edge schema",
          parsedCE.schema == "garnet-version-v1"
          && parsedCE.semver == GarnetSemVerTriplet(major: 0, minor: 3, patch: 0)
          && parsedCE.channel == .cuttingEdge
          && parsedCE.prerelease == "alpha.0"
          && parsedCE.displayVersion == "0.3.0-alpha.0"
          && parsedCE.bundleBuild == 30000
          && parsedCE.abi.nativeGrnt == "2.0"
          && parsedCE.abi.metalOps == 6
          && parsedCE.minDarwinKernel == "24.0.0"
          && parsedCE.maxDarwinKernel == "25.99.99")

    let stableVersionJSON = """
    {
      "schema": "garnet-version-v1",
      "semver": { "major": 0, "minor": 3, "patch": 0 },
      "channel": "stable",
      "prerelease": "",
      "bundle_build": 30100,
      "abi": {
        "native_grnt": "2.0",
        "metal_ops": 7,
        "display_ops": 3,
        "xlate_v4": 4,
        "fx_plugin": 1,
        "core_hw_ops": 1
      },
      "min_darwin_kernel": "24.0.0",
      "max_darwin_kernel": "25.99.99"
    }
    """
    let parsedStable = try ChannelReleaseManager.parseVersionJSON(Data(stableVersionJSON.utf8))
    check("VERSION.json parser decodes stable schema with empty prerelease and optional core_hw_ops",
          parsedStable.channel == .stable
          && parsedStable.displayVersion == "0.3.0"
          && parsedStable.abi.coreHwOps == 1)

    let badStableWithPre = stableVersionJSON.replacingOccurrences(of: "\"prerelease\": \"\"", with: "\"prerelease\": \"beta.1\"")
    let badInvertedKernel = stableVersionJSON.replacingOccurrences(of: "\"min_darwin_kernel\": \"24.0.0\"", with: "\"min_darwin_kernel\": \"26.0.0\"")
    var rejectedBadStable = false
    do { _ = try ChannelReleaseManager.parseVersionJSON(Data(badStableWithPre.utf8)) }
    catch ChannelReleaseError.invalidVersionJSON(_) { rejectedBadStable = true }
    var rejectedInvertedKernel = false
    do { _ = try ChannelReleaseManager.parseVersionJSON(Data(badInvertedKernel.utf8)) }
    catch ChannelReleaseError.invalidVersionJSON(_) { rejectedInvertedKernel = true }
    check("VERSION.json parser rejects stable prerelease and inverted Darwin kernel range",
          rejectedBadStable && rejectedInvertedKernel)

    // 2. MANIFEST.txt parsing.
    let manifestText = """
    # Garnet release manifest
    FORMAT=garnet-delivery-v1
    GARNET_CHANNEL=cutting-edge
    GARNET_DISPLAY_VERSION=0.3.0-ce.20261203.3481c18
    TARGET_SILICON=rdna4
    """
    let parsedManifest = try ChannelReleaseManager.parseManifest(manifestText)
    check("MANIFEST.txt parser extracts format, channel, display version, and target silicon",
          parsedManifest.format == "garnet-delivery-v1"
          && parsedManifest.channel == .cuttingEdge
          && parsedManifest.displayVersion == "0.3.0-ce.20261203.3481c18"
          && parsedManifest.targetSilicon == "rdna4")

    // 3. SHA256SUMS verification, tamper detection, path traversal rejection, and symlink rejection.
    let bundleDir = workDir.appendingPathComponent("release-bundle")
    let nestedDir = bundleDir.appendingPathComponent("kexts")
    try fm.createDirectory(at: nestedDir, withIntermediateDirectories: true)
    let fileAData = Data("garnet-manifest-bytes\n".utf8)
    let fileBData = Data("garnet-kext-payload-bytes\n".utf8)
    try fileAData.write(to: bundleDir.appendingPathComponent("MANIFEST.txt"))
    try fileBData.write(to: nestedDir.appendingPathComponent("Garnet.bin"))
    let hashA = ChannelReleaseManager.sha256Hex(of: fileAData)
    let hashB = ChannelReleaseManager.sha256Hex(of: fileBData)
    let validSums = "\(hashA)  ./MANIFEST.txt\n\(hashB)  kexts/Garnet.bin\n"
    try Data(validSums.utf8).write(to: bundleDir.appendingPathComponent("SHA256SUMS"))

    let verifyReport = try ChannelReleaseManager.verifySHA256Sums(in: bundleDir, requireCompleteCoverage: true)
    check("SHA256SUMS verifier validates all regular files with complete coverage",
          verifyReport.fileCount == 2 && verifyReport.verifiedFiles == ["MANIFEST.txt", "kexts/Garnet.bin"])

    let tamperedSums = "\(String(repeating: "0", count: 64))  ./MANIFEST.txt\n\(hashB)  kexts/Garnet.bin\n"
    var rejectedTamper = false
    do { _ = try ChannelReleaseManager.verifySHA256Sums(in: bundleDir, sumsText: tamperedSums) }
    catch ChannelReleaseError.digestMismatch(path: "MANIFEST.txt", expected: _, actual: _) { rejectedTamper = true }

    var rejectedDotDot = false
    do { _ = try ChannelReleaseManager.parseSHA256Sums("\(hashA)  ../escape.txt\n") }
    catch ChannelReleaseError.pathTraversalRefused(_) { rejectedDotDot = true }

    var rejectedNestedDotDot = false
    do { _ = try ChannelReleaseManager.parseSHA256Sums("\(hashA)  ./kexts/../../escape.txt\n") }
    catch ChannelReleaseError.pathTraversalRefused(_) { rejectedNestedDotDot = true }

    var rejectedAbsPath = false
    do { _ = try ChannelReleaseManager.parseSHA256Sums("\(hashA)  /etc/passwd\n") }
    catch ChannelReleaseError.pathTraversalRefused(_) { rejectedAbsPath = true }

    let outsideSecret = workDir.appendingPathComponent("outside-secret.bin")
    try Data("outside".utf8).write(to: outsideSecret)
    let secretHash = ChannelReleaseManager.sha256Hex(of: Data("outside".utf8))
    let symlinkFile = bundleDir.appendingPathComponent("escape-link.bin")
    try fm.createSymbolicLink(at: symlinkFile, withDestinationURL: outsideSecret)
    var rejectedSymlinkFile = false
    do { _ = try ChannelReleaseManager.verifySHA256Sums(in: bundleDir, sumsText: "\(secretHash)  escape-link.bin\n") }
    catch ChannelReleaseError.symlinkRefused("escape-link.bin") { rejectedSymlinkFile = true }
    try fm.removeItem(at: symlinkFile)

    let outsideDir = workDir.appendingPathComponent("outside-dir")
    try fm.createDirectory(at: outsideDir, withIntermediateDirectories: true)
    try Data("outside".utf8).write(to: outsideDir.appendingPathComponent("payload.bin"))
    let symlinkDir = bundleDir.appendingPathComponent("symdir")
    try fm.createSymbolicLink(at: symlinkDir, withDestinationURL: outsideDir)
    var rejectedSymlinkDir = false
    do { _ = try ChannelReleaseManager.verifySHA256Sums(in: bundleDir, sumsText: "\(secretHash)  symdir/payload.bin\n") }
    catch ChannelReleaseError.symlinkRefused("symdir/payload.bin") { rejectedSymlinkDir = true }
    try fm.removeItem(at: symlinkDir)

    check("SHA256SUMS verifier rejects hash tampering, .. traversal, absolute paths, and file/dir symlinks",
          rejectedTamper && rejectedDotDot && rejectedNestedDotDot && rejectedAbsPath
          && rejectedSymlinkFile && rejectedSymlinkDir)

    // 4. SemVer + ce.YYYYMMDD.<sha> comparison and channel upgrade/downgrade policy.
    let v025 = try GarnetReleaseVersion.parse("0.2.5")
    let v030Alpha0 = try GarnetReleaseVersion.parse("0.3.0-alpha.0")
    let v030CE1 = try GarnetReleaseVersion.parse("0.3.0-ce.20261203.3481c18")
    let v030CE2 = try GarnetReleaseVersion.parse("v0.3.0-ce.20261204.1111111")
    let v030RC1 = try GarnetReleaseVersion.parse("0.3.0-rc.1")
    let v030GA = try GarnetReleaseVersion.parse("0.3.0")

    var rejectedBadCE = false
    do { _ = try GarnetReleaseVersion.parse("0.3.0-ce.20261301.3481c18") }
    catch ChannelReleaseError.invalidVersionString(_) { rejectedBadCE = true }
    var rejectedUpperCESha = false
    do { _ = try GarnetReleaseVersion.parse("0.3.0-ce.20261203.3481C18") }
    catch ChannelReleaseError.invalidVersionString(_) { rejectedUpperCESha = true }

    check("SemVer + ce.YYYYMMDD.<sha> ordering ranks alpha < CE dates < rc < GA and rejects malformed CE stamps",
          v025 < v030Alpha0
          && v030Alpha0 < v030CE1
          && v030CE1 < v030CE2
          && v030CE2 < v030RC1
          && v030RC1 < v030GA
          && v030CE1.ceStamp == CuttingEdgeStamp(dateYYYYMMDD: 20261203, gitSha: "3481c18")
          && rejectedBadCE && rejectedUpperCESha)

    let instStable025 = ChannelReleaseDescriptor(version: v025, channel: .stable)
    let instCE1 = ChannelReleaseDescriptor(version: v030CE1, channel: .cuttingEdge)
    let candCE2 = ChannelReleaseDescriptor(version: v030CE2, channel: .cuttingEdge)
    let candStable030 = ChannelReleaseDescriptor(version: v030GA, channel: .stable)

    let upCE = ChannelReleaseManager.evaluateTransition(installed: instCE1, candidate: candCE2, targetChannel: .cuttingEdge)
    let switchToCE = ChannelReleaseManager.evaluateTransition(installed: instStable025, candidate: instCE1, targetChannel: .cuttingEdge)
    let graduateToStable = ChannelReleaseManager.evaluateTransition(installed: instCE1, candidate: candStable030, targetChannel: .stable)
    let blockedMismatch = ChannelReleaseManager.evaluateTransition(installed: instStable025, candidate: instCE1, targetChannel: .stable, forceChannel: false)
    let blockedDowngrade = ChannelReleaseManager.evaluateTransition(installed: instCE1, candidate: instStable025, targetChannel: .stable, forceChannel: false)
    let forcedDowngrade = ChannelReleaseManager.evaluateTransition(installed: instCE1, candidate: instStable025, targetChannel: .stable, forceChannel: true)

    check("Channel policy allows upgrades/channel switches and blocks downgrades or channel mismatch unless forceChannel is true",
          upCE.allowed && upCE.kind == .upgrade
          && switchToCE.allowed && switchToCE.kind == .channelSwitch
          && graduateToStable.allowed && graduateToStable.kind == .channelSwitch
          && !blockedMismatch.allowed && blockedMismatch.kind == .blockedChannelMismatch
          && !blockedDowngrade.allowed && blockedDowngrade.kind == .blockedDowngrade
          && forcedDowngrade.allowed && forcedDowngrade.kind == .forcedDowngrade)

    // 5. Local CA self-signing planner (garnetctl sign init-local-ca) target completeness & key isolation.
    let caOutPath = workDir.appendingPathComponent("local-ca").path
    let repoPath = workDir.appendingPathComponent("repo").path
    let caPlan = try ChannelReleaseManager.planInitLocalCA(LocalCAInitRequest(
        caDirectoryPath: caOutPath,
        commonNamePrefix: "Garnet Mac Local",
        repositoryRootPath: repoPath
    ))
    let targetNames = caPlan.signableTargets.map(\.name)
    let requiredNames = [
        "Garnet.app",
        "garnetctl",
        "GarnetDisplayAudio.driver",
        "libgarnetopencl.dylib",
        "libgarnet_afmf_layer.dylib"
    ]
    let allRequiredPresent = requiredNames.allSatisfy { targetNames.contains($0) }
    let afmfIdx = targetNames.firstIndex(of: "libgarnet_afmf_layer.dylib") ?? Int.max
    let metalIdx = targetNames.firstIndex(of: "GarnetMetal.bundle") ?? -1
    let cliIdx = targetNames.firstIndex(of: "garnetctl") ?? Int.max
    let appIdx = targetNames.firstIndex(of: "Garnet.app") ?? -1

    check("Local CA planner covers all required Full-AMFI targets in inner-to-outer order using local offline keys only",
          caPlan.command == "garnetctl sign init-local-ca"
          && caPlan.keySource == .localOfflineOnly
          && caPlan.applePlatformMarkerOID == "1.2.840.113635.100.6.22"
          && caPlan.privateKeyPaths.count == 3
          && caPlan.certificatePaths.count == 3
          && caPlan.anchorInjectorPath.hasSuffix("/GarnetAnchorInjector.kext")
          && allRequiredPresent
          && afmfIdx < metalIdx
          && cliIdx < appIdx)

    // Omitting each required Full-AMFI target must fail closed.
    var allOmissionsRejected = true
    for omitName in requiredNames {
        let incomplete = ChannelReleaseManager.defaultSignableTargets.filter { $0.name != omitName }
        do {
            _ = try ChannelReleaseManager.planInitLocalCA(LocalCAInitRequest(caDirectoryPath: caOutPath, targets: incomplete))
            allOmissionsRejected = false
        } catch ChannelReleaseError.missingRequiredSignableTargets(let missing) {
            if !missing.contains(omitName) { allOmissionsRejected = false }
        }
    }

    var rejectedCloudURI = false
    do {
        _ = try ChannelReleaseManager.planInitLocalCA(LocalCAInitRequest(
            caDirectoryPath: caOutPath,
            keySourceURI: "kms://cloud-provider/garnet-root-key"
        ))
    } catch ChannelReleaseError.cloudKeyForbidden(_) { rejectedCloudURI = true }

    var rejectedCloudDir = false
    do {
        _ = try ChannelReleaseManager.planInitLocalCA(LocalCAInitRequest(
            caDirectoryPath: "/var/tmp/Mobile Documents/garnet-ca"
        ))
    } catch ChannelReleaseError.cloudKeyForbidden(_) { rejectedCloudDir = true }

    var rejectedInsideRepo = false
    do {
        _ = try ChannelReleaseManager.planInitLocalCA(LocalCAInitRequest(
            caDirectoryPath: repoPath + "/keys",
            repositoryRootPath: repoPath
        ))
    } catch ChannelReleaseError.unsafeCADirectory(_) { rejectedInsideRepo = true }

    check("Local CA planner rejects missing required Full-AMFI targets, cloud key URIs, cloud-synced dirs, and repo paths",
          allOmissionsRejected && rejectedCloudURI && rejectedCloudDir && rejectedInsideRepo)
}
