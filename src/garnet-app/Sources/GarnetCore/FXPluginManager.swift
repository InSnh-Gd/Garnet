import Foundation
import Dispatch
import CryptoKit
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif
#if canImport(Security)
import Security
#endif

// MARK: - MetalFX & Frame Generation Configuration Model

public enum FXUpscalerBackend: String, Codable, CaseIterable, Equatable, Sendable {
    case auto
    case fsr3
    case apple
    case off

    public var displayName: String {
        switch self {
        case .auto: return "Auto"
        case .fsr3: return "FSR 3.1"
        case .apple: return "Apple"
        case .off: return "Off"
        }
    }
}

public enum FXFrameGenBackend: String, Codable, CaseIterable, Equatable, Sendable {
    case auto
    case fsr3
    case mlfg
    case plugin
    case off

    public var displayName: String {
        switch self {
        case .auto: return "Auto"
        case .fsr3: return "Built-in FSR 3.1"
        case .mlfg: return "Built-in WMMA ML-FG"
        case .plugin: return "External Plugin"
        case .off: return "Off"
        }
    }
}

public struct FXAppOverride: Codable, Equatable, Sendable {
    public var upscaler: FXUpscalerBackend?
    public var framegen: FXFrameGenBackend?
    public var pluginId: String?

    public init(
        upscaler: FXUpscalerBackend? = nil,
        framegen: FXFrameGenBackend? = nil,
        pluginId: String? = nil
    ) {
        self.upscaler = upscaler
        self.framegen = framegen
        self.pluginId = pluginId
    }
}

public struct FXConfig: Codable, Equatable, Sendable {
    public var schemaVersion: Int
    public var upscaler: FXUpscalerBackend
    public var framegen: FXFrameGenBackend
    public var pluginId: String?
    public var appOverrides: [String: FXAppOverride]

    public init(
        schemaVersion: Int = 1,
        upscaler: FXUpscalerBackend = .auto,
        framegen: FXFrameGenBackend = .auto,
        pluginId: String? = nil,
        appOverrides: [String: FXAppOverride] = [:]
    ) {
        self.schemaVersion = schemaVersion
        self.upscaler = upscaler
        self.framegen = framegen
        self.pluginId = pluginId
        self.appOverrides = appOverrides
    }

    private enum CodingKeys: String, CodingKey {
        case schemaVersion
        case upscaler
        case framegen
        case pluginId
        case appOverrides
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.schemaVersion = try c.decodeIfPresent(Int.self, forKey: .schemaVersion) ?? 1
        self.upscaler = try c.decodeIfPresent(FXUpscalerBackend.self, forKey: .upscaler) ?? .auto
        self.framegen = try c.decodeIfPresent(FXFrameGenBackend.self, forKey: .framegen) ?? .auto
        let pid = try c.decodeIfPresent(String.self, forKey: .pluginId)
        self.pluginId = (pid?.isEmpty == false) ? pid : nil
        self.appOverrides = try c.decodeIfPresent([String: FXAppOverride].self, forKey: .appOverrides) ?? [:]
    }
}

public struct FXResolvedConfig: Codable, Equatable, Sendable {
    public let upscaler: FXUpscalerBackend
    public let framegen: FXFrameGenBackend
    public let pluginId: String?
    public let matchedAppOverride: Bool

    public init(
        upscaler: FXUpscalerBackend,
        framegen: FXFrameGenBackend,
        pluginId: String?,
        matchedAppOverride: Bool
    ) {
        self.upscaler = upscaler
        self.framegen = framegen
        self.pluginId = pluginId
        self.matchedAppOverride = matchedAppOverride
    }
}

// MARK: - Plugin Metadata, Inspection, and Probe Models

public enum FXPluginCompatibilityBadge: String, Codable, Equatable, Sendable {
    case allAppsAMFIAnchor = "All Apps (AMFIAnchor)"
    case nonLVAppsOnly = "Steam / CrossOver / Non-LV Apps"
}

public struct FXPluginManifest: Codable, Equatable, Sendable {
    public var schemaVersion: Int
    public var abiVersion: Int
    public var pluginId: String
    public var displayName: String
    public var version: String
    public var vendor: String
    public var library: String
    public var sha256: String
    public var interfaces: [String]
    public var capabilities: [String]

    public init(
        schemaVersion: Int = 1,
        abiVersion: Int = 1,
        pluginId: String,
        displayName: String,
        version: String,
        vendor: String,
        library: String,
        sha256: String,
        interfaces: [String],
        capabilities: [String]
    ) {
        self.schemaVersion = schemaVersion
        self.abiVersion = abiVersion
        self.pluginId = pluginId
        self.displayName = displayName
        self.version = version
        self.vendor = vendor
        self.library = library
        self.sha256 = sha256
        self.interfaces = interfaces
        self.capabilities = capabilities
    }

    private enum CodingKeys: String, CodingKey {
        case schemaVersion = "schema_version"
        case abiVersion = "abi_version"
        case pluginId = "plugin_id"
        case displayName = "display_name"
        case version
        case vendor
        case library
        case sha256
        case interfaces
        case capabilities
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.schemaVersion = try c.decodeIfPresent(Int.self, forKey: .schemaVersion) ?? 1
        self.abiVersion = try c.decode(Int.self, forKey: .abiVersion)
        self.pluginId = try c.decode(String.self, forKey: .pluginId)
        self.displayName = try c.decodeIfPresent(String.self, forKey: .displayName) ?? self.pluginId
        self.version = try c.decodeIfPresent(String.self, forKey: .version) ?? "0.0.0"
        self.vendor = try c.decodeIfPresent(String.self, forKey: .vendor) ?? "Unknown"
        self.library = try c.decode(String.self, forKey: .library)
        self.sha256 = try c.decode(String.self, forKey: .sha256).lowercased()
        self.interfaces = try c.decodeIfPresent([String].self, forKey: .interfaces) ?? []
        self.capabilities = try c.decodeIfPresent([String].self, forKey: .capabilities) ?? []
    }
}

public struct FXPluginMachOInfo: Codable, Equatable, Sendable {
    public let isValidDylib: Bool
    public let architectures: [String]
    public let hasX86_64: Bool
    public let detail: String

    public init(isValidDylib: Bool, architectures: [String], hasX86_64: Bool, detail: String) {
        self.isValidDylib = isValidDylib
        self.architectures = architectures
        self.hasX86_64 = hasX86_64
        self.detail = detail
    }
}

public struct FXPluginSignatureInfo: Codable, Equatable, Sendable {
    public let signed: Bool
    public let adHoc: Bool
    public let amfiAnchorSigned: Bool
    public let authority: String
    public let teamIdentifier: String?
    public let compatibilityBadge: FXPluginCompatibilityBadge

    public init(
        signed: Bool,
        adHoc: Bool,
        amfiAnchorSigned: Bool,
        authority: String,
        teamIdentifier: String?,
        compatibilityBadge: FXPluginCompatibilityBadge
    ) {
        self.signed = signed
        self.adHoc = adHoc
        self.amfiAnchorSigned = amfiAnchorSigned
        self.authority = authority
        self.teamIdentifier = teamIdentifier
        self.compatibilityBadge = compatibilityBadge
    }
}

public struct FXPluginStaticInspection: Codable, Equatable, Sendable {
    public let sourcePath: String
    public let isBareDylib: Bool
    public let libraryPath: String
    public let sha256: String
    public let hasQuarantine: Bool
    public let machO: FXPluginMachOInfo
    public let signature: FXPluginSignatureInfo
    public let manifest: FXPluginManifest?

    public init(
        sourcePath: String,
        isBareDylib: Bool,
        libraryPath: String,
        sha256: String,
        hasQuarantine: Bool,
        machO: FXPluginMachOInfo,
        signature: FXPluginSignatureInfo,
        manifest: FXPluginManifest?
    ) {
        self.sourcePath = sourcePath
        self.isBareDylib = isBareDylib
        self.libraryPath = libraryPath
        self.sha256 = sha256
        self.hasQuarantine = hasQuarantine
        self.machO = machO
        self.signature = signature
        self.manifest = manifest
    }
}

public struct FXPluginProbeResult: Codable, Equatable, Sendable {
    public let ok: Bool
    public let pluginId: String
    public let displayName: String
    public let version: String
    public let vendor: String
    public let abiVersion: Int
    public let interfaces: [String]
    public let capabilities: [String]
    public let requiredHostFeatures: UInt64
    public let sha256: String
    public let hasQuarantine: Bool
    public let compatibilityBadge: FXPluginCompatibilityBadge
    public let error: String?

    public init(
        ok: Bool,
        pluginId: String,
        displayName: String,
        version: String,
        vendor: String,
        abiVersion: Int,
        interfaces: [String],
        capabilities: [String],
        requiredHostFeatures: UInt64,
        sha256: String,
        hasQuarantine: Bool,
        compatibilityBadge: FXPluginCompatibilityBadge,
        error: String?
    ) {
        self.ok = ok
        self.pluginId = pluginId
        self.displayName = displayName
        self.version = version
        self.vendor = vendor
        self.abiVersion = abiVersion
        self.interfaces = interfaces
        self.capabilities = capabilities
        self.requiredHostFeatures = requiredHostFeatures
        self.sha256 = sha256
        self.hasQuarantine = hasQuarantine
        self.compatibilityBadge = compatibilityBadge
        self.error = error
    }
}

public struct FXInstalledPlugin: Codable, Equatable, Identifiable, Sendable {
    public var id: String { manifest.pluginId }
    public let bundlePath: String
    public let libraryPath: String
    public let manifest: FXPluginManifest
    public let sha256Verified: Bool
    public let hasQuarantine: Bool
    public let signature: FXPluginSignatureInfo
    public let probe: FXPluginProbeResult?

    public init(
        bundlePath: String,
        libraryPath: String,
        manifest: FXPluginManifest,
        sha256Verified: Bool,
        hasQuarantine: Bool,
        signature: FXPluginSignatureInfo,
        probe: FXPluginProbeResult? = nil
    ) {
        self.bundlePath = bundlePath
        self.libraryPath = libraryPath
        self.manifest = manifest
        self.sha256Verified = sha256Verified
        self.hasQuarantine = hasQuarantine
        self.signature = signature
        self.probe = probe
    }
}

public enum FXPluginError: Error, CustomStringConvertible, Equatable, Sendable {
    case invalidPluginId(String)
    case symlinkRefused(String)
    case invalidBundle(String)
    case invalidManifest(String)
    case sha256Mismatch(expected: String, actual: String)
    case invalidMachO(String)
    case quarantineConfirmationRequired(FXPluginStaticInspection)
    case probeFailed(String)
    case notFound(String)
    case fileError(String)

    public var description: String {
        switch self {
        case .invalidPluginId(let id):
            return "Invalid plugin identifier: \(id)"
        case .symlinkRefused(let p):
            return "Refusing symbolic link path: \(p)"
        case .invalidBundle(let m):
            return "Invalid plugin package: \(m)"
        case .invalidManifest(let m):
            return "Invalid plugin manifest: \(m)"
        case .sha256Mismatch(let exp, let act):
            return "Plugin SHA-256 mismatch (expected \(exp.prefix(12)), got \(act.prefix(12)))"
        case .invalidMachO(let m):
            return "Invalid Mach-O dylib: \(m)"
        case .quarantineConfirmationRequired(let info):
            return "Plugin carries com.apple.quarantine and requires explicit confirmation (\(info.sourcePath))"
        case .probeFailed(let m):
            return "Isolated plugin probe failed: \(m)"
        case .notFound(let id):
            return "Plugin not found: \(id)"
        case .fileError(let m):
            return "Plugin storage error: \(m)"
        }
    }
}

// MARK: - C ABI Mirror Structs for Isolated Subprocess Probe

private struct CGarnetPluginDescriptorV1 {
    var struct_size: UInt32
    var abi_version: UInt32
    var plugin_id: UnsafePointer<CChar>?
    var display_name: UnsafePointer<CChar>?
    var version_string: UnsafePointer<CChar>?
    var vendor: UnsafePointer<CChar>?
    var interface_count: UInt32
    var reserved_u32: UInt32
    var interface_ids: UnsafePointer<UnsafePointer<CChar>?>?
}

private struct CGarnetPluginEntryV1 {
    var struct_size: UInt32
    var abi_version: UInt32
    var describe: (@convention(c) (UnsafeMutablePointer<CGarnetPluginDescriptorV1>?) -> Int32)?
    var query_interface: (@convention(c) (UnsafePointer<CChar>?, UInt32, UInt32) -> UnsafeRawPointer?)?
}

private struct CGarnetFramegenV1Header {
    var struct_size: UInt32
    var abi_version: UInt32
    var capabilities: UInt32
    var reserved_u32: UInt32
    var required_host_features: UInt64
}

// MARK: - FX Plugin Manager

public enum FXPluginManager {
    private static let maxConfigBytes: Int64 = 64 * 1024
    private static let maxBinaryBytes: Int64 = 128 * 1024 * 1024

    public static func isValidPluginID(_ id: String) -> Bool {
        guard !id.isEmpty, id.count < 128, !id.hasPrefix("."), !id.contains("..") else {
            return false
        }
        return id.unicodeScalars.allSatisfy { s in
            (s.value >= 48 && s.value <= 57) ||  // 0-9
            (s.value >= 65 && s.value <= 90) ||  // A-Z
            (s.value >= 97 && s.value <= 122) || // a-z
            s == "." || s == "_" || s == "-"
        }
    }

    public static func sanitizePluginID(fromFilename filename: String) -> String {
        let stem = URL(fileURLWithPath: filename).deletingPathExtension().lastPathComponent
        let cleaned = stem.map { ch -> Character in
            let s = String(ch)
            return isValidPluginID(s) ? ch : "-"
        }
        var result = String(cleaned).trimmingCharacters(in: CharacterSet(charactersIn: ".-"))
        if result.isEmpty { result = "external-plugin" }
        while result.contains("..") {
            result = result.replacingOccurrences(of: "..", with: ".")
        }
        let id = "local.imported.\(result.lowercased())"
        return String(id.prefix(120))
    }

    public static func fxConfigURL(homeDir: URL? = nil) -> URL {
        let base = homeDir ?? FileManager.default.homeDirectoryForCurrentUser
        return base.appendingPathComponent(GarnetPaths.userFXConfigRelPath)
    }

    public static func pluginsDirURL(homeDir: URL? = nil) -> URL {
        let base = homeDir ?? FileManager.default.homeDirectoryForCurrentUser
        return base.appendingPathComponent(GarnetPaths.userFXPluginsRelPath, isDirectory: true)
    }

    private static func isSymlink(_ url: URL) -> Bool {
        var st = stat()
        guard lstat(url.path, &st) == 0 else { return false }
        return (st.st_mode & S_IFMT) == S_IFLNK
    }

    // MARK: - FX Config Persistence & Resolution

    public static func loadFXConfig(configURL: URL? = nil) throws -> FXConfig {
        let url = configURL ?? fxConfigURL()
        if isSymlink(url) {
            throw FXPluginError.symlinkRefused(url.path)
        }
        guard FileManager.default.fileExists(atPath: url.path) else {
            return FXConfig()
        }
        var st = stat()
        guard lstat(url.path, &st) == 0,
              (st.st_mode & S_IFMT) == S_IFREG,
              Int64(st.st_size) <= maxConfigBytes else {
            throw FXPluginError.fileError("fx-config.json is not a valid regular file within size limit")
        }
        let data = try Data(contentsOf: url)
        return try JSONDecoder().decode(FXConfig.self, from: data)
    }

    public static func saveFXConfig(_ config: FXConfig, configURL: URL? = nil) throws {
        let url = configURL ?? fxConfigURL()
        let dir = url.deletingLastPathComponent()
        if isSymlink(dir) || isSymlink(url) {
            throw FXPluginError.symlinkRefused(url.path)
        }
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        let enc = JSONEncoder()
        enc.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        let data = try enc.encode(config)
        let tmp = dir.appendingPathComponent(".fx-config.\(UUID().uuidString).tmp")
        try data.write(to: tmp, options: .atomic)
        defer { try? FileManager.default.removeItem(at: tmp) }
        if rename(tmp.path, url.path) != 0 {
            throw FXPluginError.fileError("Failed to atomically write \(url.path)")
        }
    }

    public static func resolveConfig(_ config: FXConfig, forApp appId: String?) -> FXResolvedConfig {
        if let appId, !appId.isEmpty {
            let lowered = appId.lowercased()
            if let entry = config.appOverrides.first(where: { $0.key.lowercased() == lowered })?.value {
                return FXResolvedConfig(
                    upscaler: entry.upscaler ?? config.upscaler,
                    framegen: entry.framegen ?? config.framegen,
                    pluginId: entry.pluginId ?? config.pluginId,
                    matchedAppOverride: true
                )
            }
        }
        return FXResolvedConfig(
            upscaler: config.upscaler,
            framegen: config.framegen,
            pluginId: config.pluginId,
            matchedAppOverride: false
        )
    }

    // MARK: - Pure Swift Mach-O Dylib Validation

    private static func readLE32(_ data: Data, at off: Int) -> UInt32 {
        UInt32(data[off])
            | (UInt32(data[off + 1]) << 8)
            | (UInt32(data[off + 2]) << 16)
            | (UInt32(data[off + 3]) << 24)
    }

    private static func readBE32(_ data: Data, at off: Int) -> UInt32 {
        (UInt32(data[off]) << 24)
            | (UInt32(data[off + 1]) << 16)
            | (UInt32(data[off + 2]) << 8)
            | UInt32(data[off + 3])
    }

    private static func archName(for cpuType: UInt32) -> String {
        switch cpuType {
        case 0x01000007: return "x86_64"
        case 0x0100000C: return "arm64"
        default: return String(format: "0x%08x", cpuType)
        }
    }

    public static func parseMachODylibHeader(data: Data) -> FXPluginMachOInfo {
        guard data.count >= 32 else {
            return FXPluginMachOInfo(isValidDylib: false, architectures: [], hasX86_64: false, detail: "File smaller than Mach-O header")
        }
        let magicLE = readLE32(data, at: 0)
        let magicBE = readBE32(data, at: 0)

        // Thin 64-bit little-endian Mach-O (MH_MAGIC_64 = 0xFEEDFACF)
        if magicLE == 0xFEEDFACF {
            let cpuType = readLE32(data, at: 4)
            let fileType = readLE32(data, at: 12)
            let arch = archName(for: cpuType)
            let isDylib = (fileType == 6) // MH_DYLIB
            return FXPluginMachOInfo(
                isValidDylib: isDylib,
                architectures: [arch],
                hasX86_64: cpuType == 0x01000007,
                detail: isDylib ? "Mach-O 64-bit dylib (\(arch))" : "Mach-O filetype \(fileType) is not MH_DYLIB"
            )
        }

        // Universal / Fat Mach-O (FAT_MAGIC = 0xCAFEBABE big-endian)
        if magicBE == 0xCAFEBABE {
            let nfat = Int(readBE32(data, at: 4))
            guard nfat > 0 && nfat <= 8 && data.count >= 8 + nfat * 20 else {
                return FXPluginMachOInfo(isValidDylib: false, architectures: [], hasX86_64: false, detail: "Malformed universal Mach-O header")
            }
            var archs: [String] = []
            var allDylib = true
            var hasX64 = false
            for i in 0..<nfat {
                let entryOff = 8 + i * 20
                let cpuType = readBE32(data, at: entryOff)
                let sliceOffset = Int(readBE32(data, at: entryOff + 8))
                let sliceSize = Int(readBE32(data, at: entryOff + 12))
                guard sliceOffset >= 0, sliceSize >= 32, sliceOffset + 32 <= data.count else {
                    return FXPluginMachOInfo(isValidDylib: false, architectures: archs, hasX86_64: hasX64, detail: "Universal Mach-O slice out of bounds")
                }
                let sliceMagic = readLE32(data, at: sliceOffset)
                let sliceFileType = readLE32(data, at: sliceOffset + 12)
                if sliceMagic != 0xFEEDFACF || sliceFileType != 6 {
                    allDylib = false
                }
                let name = archName(for: cpuType)
                if !archs.contains(name) { archs.append(name) }
                if cpuType == 0x01000007 { hasX64 = true }
            }
            return FXPluginMachOInfo(
                isValidDylib: allDylib && !archs.isEmpty,
                architectures: archs,
                hasX86_64: hasX64,
                detail: allDylib ? "Universal Mach-O dylib (\(archs.joined(separator: ", ")))" : "Universal Mach-O contains non-MH_DYLIB slice"
            )
        }

        return FXPluginMachOInfo(isValidDylib: false, architectures: [], hasX86_64: false, detail: "Not a 64-bit Mach-O binary")
    }

    // MARK: - Quarantine & Code Signing Inspection

    public static func hasQuarantineAttribute(at url: URL) -> Bool {
        #if canImport(Darwin)
        return getxattr(url.path, "com.apple.quarantine", nil, 0, 0, XATTR_NOFOLLOW) >= 0
        #elseif canImport(Glibc)
        return lgetxattr(url.path, "user.com.apple.quarantine", nil, 0) >= 0 ||
               lgetxattr(url.path, "com.apple.quarantine", nil, 0) >= 0
        #else
        return false
        #endif
    }

    public static func removeQuarantineAttributeRecursively(at rootURL: URL) throws {
        let fm = FileManager.default
        var targets: [URL] = [rootURL]
        if let enumerator = fm.enumerator(at: rootURL, includingPropertiesForKeys: nil) {
            for case let u as URL in enumerator {
                targets.append(u)
            }
        }
        for u in targets {
            if isSymlink(u) { continue }
            #if canImport(Darwin)
            _ = removexattr(u.path, "com.apple.quarantine", XATTR_NOFOLLOW)
            #elseif canImport(Glibc)
            _ = lremovexattr(u.path, "user.com.apple.quarantine")
            _ = lremovexattr(u.path, "com.apple.quarantine")
            #endif
        }
    }

    public static func classifyCompatibilityBadge(
        signed: Bool,
        adHoc: Bool,
        authorities: [String]
    ) -> FXPluginCompatibilityBadge {
        guard signed && !adHoc else { return .nonLVAppsOnly }
        let matchedAnchor = authorities.contains { auth in
            let low = auth.lowercased()
            return low.contains("amfianchor") ||
                   low.contains("garnet code signing") ||
                   low.contains("org.garnet.code-signing")
        }
        return matchedAnchor ? .allAppsAMFIAnchor : .nonLVAppsOnly
    }

    public static func inspectSignature(
        at url: URL,
        runner: CommandRunning = ProcessCommandRunner()
    ) -> FXPluginSignatureInfo {
        #if canImport(Security)
        if runner is ProcessCommandRunner {
            var staticCode: SecStaticCode?
            if SecStaticCodeCreateWithPath(url as CFURL, SecCSFlags(), &staticCode) == errSecSuccess,
               let code = staticCode {
                var infoCF: CFDictionary?
                let flags = SecCSFlags(rawValue: UInt32(kSecCSSigningInformation))
                if SecCodeCopySigningInformation(code, flags, &infoCF) == errSecSuccess,
                   let dict = infoCF as? [String: Any] {
                    let flagsNum = (dict[kSecCodeInfoFlags as String] as? NSNumber)?.uint32Value ?? 0
                    let isAdHoc = (flagsNum & 0x0002) != 0 // kSecCodeSignatureAdhoc
                    let teamID = dict[kSecCodeInfoTeamIdentifier as String] as? String
                    var authorities: [String] = []
                    if let certs = dict[kSecCodeInfoCertificates as String] as? [SecCertificate] {
                        for cert in certs {
                            var summary: CFString?
                            if SecCertificateCopyCommonName(cert, &summary) == errSecSuccess, let s = summary as String? {
                                authorities.append(s)
                            }
                        }
                    }
                    let signed = (dict[kSecCodeInfoIdentifier as String] != nil)
                    let badge = classifyCompatibilityBadge(signed: signed, adHoc: isAdHoc, authorities: authorities)
                    let authLabel: String
                    if !signed {
                        authLabel = "Unsigned"
                    } else if isAdHoc {
                        authLabel = "Ad-hoc signed"
                    } else {
                        authLabel = authorities.first ?? "Signed"
                    }
                    return FXPluginSignatureInfo(
                        signed: signed,
                        adHoc: isAdHoc,
                        amfiAnchorSigned: badge == .allAppsAMFIAnchor,
                        authority: authLabel,
                        teamIdentifier: teamID,
                        compatibilityBadge: badge
                    )
                }
            }
        }
        #endif

        // Fallback via codesign -dvv (also used by unit tests with MockCommandRunner).
        let res = runner.run("/usr/bin/codesign", ["-dvv", url.path])
        let combined = res.stdout + "\n" + res.stderr
        if res.exitCode != 0 || combined.contains("code object is not signed at all") {
            return FXPluginSignatureInfo(
                signed: false,
                adHoc: false,
                amfiAnchorSigned: false,
                authority: "Unsigned",
                teamIdentifier: nil,
                compatibilityBadge: .nonLVAppsOnly
            )
        }
        let isAdHoc = combined.contains("Signature=adhoc")
        var authorities: [String] = []
        var teamID: String?
        for line in combined.split(separator: "\n") {
            let trimmed = line.trimmingCharacters(in: .whitespaces)
            if trimmed.hasPrefix("Authority=") {
                authorities.append(String(trimmed.dropFirst("Authority=".count)))
            } else if trimmed.hasPrefix("TeamIdentifier=") {
                let v = String(trimmed.dropFirst("TeamIdentifier=".count))
                if v != "not set" && !v.isEmpty { teamID = v }
            }
        }
        let badge = classifyCompatibilityBadge(signed: true, adHoc: isAdHoc, authorities: authorities)
        let authLabel = isAdHoc ? "Ad-hoc signed" : (authorities.first ?? "Signed")
        return FXPluginSignatureInfo(
            signed: true,
            adHoc: isAdHoc,
            amfiAnchorSigned: badge == .allAppsAMFIAnchor,
            authority: authLabel,
            teamIdentifier: teamID,
            compatibilityBadge: badge
        )
    }

    // MARK: - Static Precheck

    public static func sha256Hex(of fileURL: URL) throws -> String {
        var st = stat()
        guard lstat(fileURL.path, &st) == 0 else {
            throw FXPluginError.fileError("Cannot stat \(fileURL.path)")
        }
        guard (st.st_mode & S_IFMT) == S_IFREG else {
            throw FXPluginError.symlinkRefused(fileURL.path)
        }
        guard Int64(st.st_size) > 0 && Int64(st.st_size) <= maxBinaryBytes else {
            throw FXPluginError.invalidBundle("Plugin binary size out of bounds")
        }
        let data = try Data(contentsOf: fileURL)
        return SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
    }

    public static func staticPrecheck(
        at sourceURL: URL,
        runner: CommandRunning = ProcessCommandRunner()
    ) throws -> FXPluginStaticInspection {
        let fm = FileManager.default
        if isSymlink(sourceURL) {
            throw FXPluginError.symlinkRefused(sourceURL.path)
        }
        var isDir: ObjCBool = false
        guard fm.fileExists(atPath: sourceURL.path, isDirectory: &isDir) else {
            throw FXPluginError.notFound(sourceURL.path)
        }

        if !isDir.boolValue {
            // Bare .dylib or .so import path
            let ext = sourceURL.pathExtension.lowercased()
            guard ext == "dylib" || ext == "so" else {
                throw FXPluginError.invalidBundle("Expected a .garnetfx bundle or .dylib library")
            }
            let sha = try sha256Hex(of: sourceURL)
            let data = try Data(contentsOf: sourceURL)
            let machO = parseMachODylibHeader(data: data)
            if ext == "dylib" && !machO.isValidDylib {
                throw FXPluginError.invalidMachO(machO.detail)
            }
            let quarantined = hasQuarantineAttribute(at: sourceURL)
            let sig = inspectSignature(at: sourceURL, runner: runner)
            return FXPluginStaticInspection(
                sourcePath: sourceURL.path,
                isBareDylib: true,
                libraryPath: sourceURL.path,
                sha256: sha,
                hasQuarantine: quarantined,
                machO: machO,
                signature: sig,
                manifest: nil
            )
        }

        // .garnetfx bundle path
        let manifestURL = sourceURL.appendingPathComponent("Contents/manifest.json")
        if isSymlink(sourceURL.appendingPathComponent("Contents")) || isSymlink(manifestURL) {
            throw FXPluginError.symlinkRefused(manifestURL.path)
        }
        guard fm.fileExists(atPath: manifestURL.path) else {
            throw FXPluginError.invalidManifest("Missing Contents/manifest.json")
        }
        let manifestData = try Data(contentsOf: manifestURL)
        let manifest: FXPluginManifest
        do {
            manifest = try JSONDecoder().decode(FXPluginManifest.self, from: manifestData)
        } catch {
            throw FXPluginError.invalidManifest("Failed to decode manifest.json: \(error)")
        }
        guard manifest.abiVersion == 1 else {
            throw FXPluginError.invalidManifest("Unsupported plugin abi_version \(manifest.abiVersion)")
        }
        guard isValidPluginID(manifest.pluginId) else {
            throw FXPluginError.invalidPluginId(manifest.pluginId)
        }
        guard !manifest.library.isEmpty,
              !manifest.library.hasPrefix("/"),
              !manifest.library.contains("..") else {
            throw FXPluginError.invalidManifest("Unsafe relative library path '\(manifest.library)'")
        }
        guard manifest.sha256.count == 64 else {
            throw FXPluginError.invalidManifest("manifest.json sha256 must be 64 hex characters")
        }

        let libURL = sourceURL.appendingPathComponent(manifest.library)
        if isSymlink(libURL) || isSymlink(libURL.deletingLastPathComponent()) {
            throw FXPluginError.symlinkRefused(libURL.path)
        }
        guard fm.fileExists(atPath: libURL.path) else {
            throw FXPluginError.invalidBundle("Declared library missing: \(manifest.library)")
        }

        let actualSha = try sha256Hex(of: libURL)
        guard actualSha == manifest.sha256.lowercased() else {
            throw FXPluginError.sha256Mismatch(expected: manifest.sha256, actual: actualSha)
        }

        let libData = try Data(contentsOf: libURL)
        let machO = parseMachODylibHeader(data: libData)
        if libURL.pathExtension.lowercased() == "dylib" && !machO.isValidDylib {
            throw FXPluginError.invalidMachO(machO.detail)
        }

        let quarantined = hasQuarantineAttribute(at: sourceURL) || hasQuarantineAttribute(at: libURL)
        let sig = inspectSignature(at: libURL, runner: runner)
        return FXPluginStaticInspection(
            sourcePath: sourceURL.path,
            isBareDylib: false,
            libraryPath: libURL.path,
            sha256: actualSha,
            hasQuarantine: quarantined,
            machO: machO,
            signature: sig,
            manifest: manifest
        )
    }

    // MARK: - Isolated Subprocess Probe

    public static func capabilityNames(from bits: UInt32) -> [String] {
        var out: [String] = []
        if (bits & (1 << 0)) != 0 { out.append("engine_assisted") }
        if (bits & (1 << 1)) != 0 { out.append("color_only") }
        if (bits & (1 << 2)) != 0 { out.append("multi_frame") }
        if (bits & (1 << 3)) != 0 { out.append("fp16_hdr") }
        if (bits & (1 << 4)) != 0 { out.append("bgra8_sdr") }
        if (bits & (1 << 5)) != 0 { out.append("bgr10a2_hdr10") }
        return out
    }

    /// Runs inside the isolated `garnetctl plugin probe --json` child process ONLY.
    /// Never call this directly from the Garnet.app GUI process.
    public static func probeInProcess(
        at sourceURL: URL,
        runner: CommandRunning = ProcessCommandRunner()
    ) -> FXPluginProbeResult {
        let inspection: FXPluginStaticInspection
        do {
            inspection = try staticPrecheck(at: sourceURL, runner: runner)
        } catch {
            return FXPluginProbeResult(
                ok: false,
                pluginId: "",
                displayName: sourceURL.lastPathComponent,
                version: "",
                vendor: "",
                abiVersion: 0,
                interfaces: [],
                capabilities: [],
                requiredHostFeatures: 0,
                sha256: "",
                hasQuarantine: hasQuarantineAttribute(at: sourceURL),
                compatibilityBadge: .nonLVAppsOnly,
                error: "\(error)"
            )
        }

        if inspection.hasQuarantine {
            return FXPluginProbeResult(
                ok: false,
                pluginId: inspection.manifest?.pluginId ?? "",
                displayName: inspection.manifest?.displayName ?? sourceURL.lastPathComponent,
                version: inspection.manifest?.version ?? "",
                vendor: inspection.manifest?.vendor ?? "",
                abiVersion: inspection.manifest?.abiVersion ?? 0,
                interfaces: inspection.manifest?.interfaces ?? [],
                capabilities: inspection.manifest?.capabilities ?? [],
                requiredHostFeatures: 0,
                sha256: inspection.sha256,
                hasQuarantine: true,
                compatibilityBadge: inspection.signature.compatibilityBadge,
                error: "Binary carries com.apple.quarantine; confirm trust during installation before probing"
            )
        }

        #if canImport(Darwin) || canImport(Glibc)
        let flags = RTLD_NOW | RTLD_LOCAL
        guard let handle = dlopen(inspection.libraryPath, flags) else {
            let dlErr = dlerror().map { String(cString: $0) } ?? "dlopen failed"
            return FXPluginProbeResult(
                ok: false,
                pluginId: inspection.manifest?.pluginId ?? "",
                displayName: inspection.manifest?.displayName ?? sourceURL.lastPathComponent,
                version: inspection.manifest?.version ?? "",
                vendor: inspection.manifest?.vendor ?? "",
                abiVersion: inspection.manifest?.abiVersion ?? 0,
                interfaces: inspection.manifest?.interfaces ?? [],
                capabilities: inspection.manifest?.capabilities ?? [],
                requiredHostFeatures: 0,
                sha256: inspection.sha256,
                hasQuarantine: false,
                compatibilityBadge: inspection.signature.compatibilityBadge,
                error: dlErr
            )
        }
        defer { dlclose(handle) }

        guard let rawSym = dlsym(handle, "garnet_plugin_get_entry_v1") else {
            return FXPluginProbeResult(
                ok: false,
                pluginId: inspection.manifest?.pluginId ?? "",
                displayName: inspection.manifest?.displayName ?? sourceURL.lastPathComponent,
                version: "",
                vendor: "",
                abiVersion: 0,
                interfaces: [],
                capabilities: [],
                requiredHostFeatures: 0,
                sha256: inspection.sha256,
                hasQuarantine: false,
                compatibilityBadge: inspection.signature.compatibilityBadge,
                error: "Missing required symbol garnet_plugin_get_entry_v1"
            )
        }

        typealias GetEntryFn = @convention(c) () -> UnsafePointer<CGarnetPluginEntryV1>?
        let getEntry = unsafeBitCast(rawSym, to: GetEntryFn.self)
        guard let entryPtr = getEntry() else {
            return FXPluginProbeResult(
                ok: false, pluginId: "", displayName: sourceURL.lastPathComponent,
                version: "", vendor: "", abiVersion: 0, interfaces: [], capabilities: [],
                requiredHostFeatures: 0, sha256: inspection.sha256, hasQuarantine: false,
                compatibilityBadge: inspection.signature.compatibilityBadge,
                error: "garnet_plugin_get_entry_v1 returned NULL"
            )
        }
        let entry = entryPtr.pointee
        guard entry.abi_version == 1, let describeFn = entry.describe, let queryFn = entry.query_interface else {
            return FXPluginProbeResult(
                ok: false, pluginId: "", displayName: sourceURL.lastPathComponent,
                version: "", vendor: "", abiVersion: Int(entry.abi_version), interfaces: [], capabilities: [],
                requiredHostFeatures: 0, sha256: inspection.sha256, hasQuarantine: false,
                compatibilityBadge: inspection.signature.compatibilityBadge,
                error: "Invalid garnet_plugin_entry_v1 table"
            )
        }

        var desc = CGarnetPluginDescriptorV1(
            struct_size: UInt32(MemoryLayout<CGarnetPluginDescriptorV1>.size),
            abi_version: 0,
            plugin_id: nil,
            display_name: nil,
            version_string: nil,
            vendor: nil,
            interface_count: 0,
            reserved_u32: 0,
            interface_ids: nil
        )
        guard describeFn(&desc) == 0, let pidPtr = desc.plugin_id else {
            return FXPluginProbeResult(
                ok: false, pluginId: "", displayName: sourceURL.lastPathComponent,
                version: "", vendor: "", abiVersion: Int(entry.abi_version), interfaces: [], capabilities: [],
                requiredHostFeatures: 0, sha256: inspection.sha256, hasQuarantine: false,
                compatibilityBadge: inspection.signature.compatibilityBadge,
                error: "Plugin describe() failed"
            )
        }

        let pluginId = String(cString: pidPtr)
        let displayName = desc.display_name.map { String(cString: $0) } ?? pluginId
        let version = desc.version_string.map { String(cString: $0) } ?? "0.0.0"
        let vendor = desc.vendor.map { String(cString: $0) } ?? "Unknown"
        var interfaces: [String] = []
        if let ids = desc.interface_ids {
            for i in 0..<Int(min(desc.interface_count, 16)) {
                if let ptr = ids[i] {
                    interfaces.append(String(cString: ptr))
                }
            }
        }

        var caps: [String] = []
        var reqFeats: UInt64 = 0
        let fgIface = "garnet.framegen.v1"
        fgIface.withCString { cstr in
            if let vtRaw = queryFn(cstr, 1, 1) {
                let hdr = vtRaw.assumingMemoryBound(to: CGarnetFramegenV1Header.self).pointee
                if hdr.abi_version == 1 {
                    caps = capabilityNames(from: hdr.capabilities)
                    reqFeats = hdr.required_host_features
                }
            }
        }

        if let manifest = inspection.manifest, manifest.pluginId != pluginId {
            return FXPluginProbeResult(
                ok: false, pluginId: pluginId, displayName: displayName,
                version: version, vendor: vendor, abiVersion: Int(desc.abi_version),
                interfaces: interfaces, capabilities: caps, requiredHostFeatures: reqFeats,
                sha256: inspection.sha256, hasQuarantine: false,
                compatibilityBadge: inspection.signature.compatibilityBadge,
                error: "manifest plugin_id '\(manifest.pluginId)' does not match describe() '\(pluginId)'"
            )
        }

        return FXPluginProbeResult(
            ok: true,
            pluginId: pluginId,
            displayName: displayName,
            version: version,
            vendor: vendor,
            abiVersion: Int(desc.abi_version),
            interfaces: interfaces,
            capabilities: caps,
            requiredHostFeatures: reqFeats,
            sha256: inspection.sha256,
            hasQuarantine: false,
            compatibilityBadge: inspection.signature.compatibilityBadge,
            error: nil
        )
        #else
        return FXPluginProbeResult(
            ok: false, pluginId: "", displayName: sourceURL.lastPathComponent,
            version: "", vendor: "", abiVersion: 0, interfaces: [], capabilities: [],
            requiredHostFeatures: 0, sha256: inspection.sha256, hasQuarantine: false,
            compatibilityBadge: inspection.signature.compatibilityBadge,
            error: "dlopen unavailable on this platform"
        )
        #endif
    }

    /// Runs `garnetctl plugin probe --json` in a timeout-bounded isolated child process
    /// with GPU/Vulkan env vars stripped so untrusted plugin constructors cannot crash Garnet.app.
    public static func probeSubprocess(
        at sourceURL: URL,
        cliExecutable: URL,
        timeoutSeconds: TimeInterval = 5.0
    ) -> FXPluginProbeResult {
        let proc = Process()
        proc.executableURL = cliExecutable
        proc.arguments = ["plugin", "probe", "--json", sourceURL.path]
        var env: [String: String] = [
            "PATH": "/usr/bin:/bin",
            "GARNET_METALFX_BACKEND": "off",
            "GARNET_AFMF": "0"
        ]
        if let home = ProcessInfo.processInfo.environment["HOME"] {
            env["HOME"] = home
        }
        proc.environment = env

        let outPipe = Pipe()
        let errPipe = Pipe()
        proc.standardOutput = outPipe
        proc.standardError = errPipe

        let done = DispatchSemaphore(value: 0)
        proc.terminationHandler = { _ in done.signal() }

        do {
            try proc.run()
        } catch {
            return FXPluginProbeResult(
                ok: false, pluginId: "", displayName: sourceURL.lastPathComponent,
                version: "", vendor: "", abiVersion: 0, interfaces: [], capabilities: [],
                requiredHostFeatures: 0, sha256: "", hasQuarantine: false,
                compatibilityBadge: .nonLVAppsOnly,
                error: "Failed to launch isolated probe subprocess: \(error)"
            )
        }

        let waitRes = done.wait(timeout: .now() + timeoutSeconds)
        if waitRes == .timedOut {
            proc.terminate()
            return FXPluginProbeResult(
                ok: false, pluginId: "", displayName: sourceURL.lastPathComponent,
                version: "", vendor: "", abiVersion: 0, interfaces: [], capabilities: [],
                requiredHostFeatures: 0, sha256: "", hasQuarantine: false,
                compatibilityBadge: .nonLVAppsOnly,
                error: "Isolated plugin probe timed out after \(Int(timeoutSeconds))s"
            )
        }

        let outData = outPipe.fileHandleForReading.readDataToEndOfFile()
        if let decoded = try? JSONDecoder().decode(FXPluginProbeResult.self, from: outData) {
            return decoded
        }
        let errStr = String(data: errPipe.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
        return FXPluginProbeResult(
            ok: false, pluginId: "", displayName: sourceURL.lastPathComponent,
            version: "", vendor: "", abiVersion: 0, interfaces: [], capabilities: [],
            requiredHostFeatures: 0, sha256: "", hasQuarantine: false,
            compatibilityBadge: .nonLVAppsOnly,
            error: "Probe subprocess exited with code \(proc.terminationStatus): \(errStr.trimmingCharacters(in: .whitespacesAndNewlines))"
        )
    }

    // MARK: - Installation, Listing, and Removal

    public static func installPlugin(
        from sourceURL: URL,
        pluginsDir: URL? = nil,
        trustQuarantine: Bool = false,
        probeResult: FXPluginProbeResult? = nil,
        runner: CommandRunning = ProcessCommandRunner()
    ) throws -> FXInstalledPlugin {
        let inspection = try staticPrecheck(at: sourceURL, runner: runner)
        if inspection.hasQuarantine && !trustQuarantine {
            throw FXPluginError.quarantineConfirmationRequired(inspection)
        }

        let destRoot = pluginsDir ?? pluginsDirURL()
        if isSymlink(destRoot) {
            throw FXPluginError.symlinkRefused(destRoot.path)
        }
        let fm = FileManager.default
        try fm.createDirectory(at: destRoot, withIntermediateDirectories: true)

        let manifest: FXPluginManifest
        if let existing = inspection.manifest {
            manifest = existing
        } else {
            // Auto-wrap bare .dylib into a standard <plugin_id>.garnetfx bundle.
            let libName = sourceURL.lastPathComponent
            let pid = (probeResult?.ok == true && isValidPluginID(probeResult!.pluginId))
                ? probeResult!.pluginId
                : sanitizePluginID(fromFilename: libName)
            let displayName = (probeResult?.ok == true && !probeResult!.displayName.isEmpty)
                ? probeResult!.displayName
                : sourceURL.deletingPathExtension().lastPathComponent
            let version = (probeResult?.ok == true && !probeResult!.version.isEmpty) ? probeResult!.version : "1.0.0"
            let vendor = (probeResult?.ok == true && !probeResult!.vendor.isEmpty) ? probeResult!.vendor : "Local Import"
            let interfaces = (probeResult?.ok == true && !probeResult!.interfaces.isEmpty)
                ? probeResult!.interfaces
                : ["garnet.framegen.v1"]
            let caps = (probeResult?.ok == true) ? probeResult!.capabilities : []
            manifest = FXPluginManifest(
                schemaVersion: 1,
                abiVersion: 1,
                pluginId: pid,
                displayName: displayName,
                version: version,
                vendor: vendor,
                library: "Contents/MacOS/\(libName)",
                sha256: inspection.sha256,
                interfaces: interfaces,
                capabilities: caps
            )
        }

        guard isValidPluginID(manifest.pluginId) else {
            throw FXPluginError.invalidPluginId(manifest.pluginId)
        }

        let stageDir = destRoot.appendingPathComponent(".stage-\(UUID().uuidString).garnetfx", isDirectory: true)
        defer { try? fm.removeItem(at: stageDir) }

        if inspection.isBareDylib {
            let macOSDir = stageDir.appendingPathComponent("Contents/MacOS", isDirectory: true)
            let resDir = stageDir.appendingPathComponent("Contents/Resources", isDirectory: true)
            try fm.createDirectory(at: macOSDir, withIntermediateDirectories: true)
            try fm.createDirectory(at: resDir, withIntermediateDirectories: true)
            let destLib = macOSDir.appendingPathComponent(sourceURL.lastPathComponent)
            try fm.copyItem(at: sourceURL, to: destLib)

            let infoPlist = """
            <?xml version="1.0" encoding="UTF-8"?>
            <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
            <plist version="1.0"><dict>
            <key>CFBundleIdentifier</key><string>\(manifest.pluginId)</string>
            <key>CFBundleName</key><string>\(manifest.displayName)</string>
            <key>CFBundleShortVersionString</key><string>\(manifest.version)</string>
            <key>CFBundlePackageType</key><string>BNDL</string>
            <key>CFBundleExecutable</key><string>\(sourceURL.lastPathComponent)</string>
            </dict></plist>
            """
            try infoPlist.write(
                to: stageDir.appendingPathComponent("Contents/Info.plist"),
                atomically: true,
                encoding: .utf8
            )
            let enc = JSONEncoder()
            enc.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
            try enc.encode(manifest).write(to: stageDir.appendingPathComponent("Contents/manifest.json"))
        } else {
            try fm.copyItem(at: sourceURL, to: stageDir)
        }

        if trustQuarantine {
            try removeQuarantineAttributeRecursively(at: stageDir)
        }

        let finalBundle = destRoot.appendingPathComponent("\(manifest.pluginId).garnetfx", isDirectory: true)
        if fm.fileExists(atPath: finalBundle.path) {
            try fm.removeItem(at: finalBundle)
        }
        try fm.moveItem(at: stageDir, to: finalBundle)

        let installedLib = finalBundle.appendingPathComponent(manifest.library)
        let installedSha = try sha256Hex(of: installedLib)
        let installedSig = inspectSignature(at: installedLib, runner: runner)
        let installedQuarantine = hasQuarantineAttribute(at: finalBundle) || hasQuarantineAttribute(at: installedLib)

        return FXInstalledPlugin(
            bundlePath: finalBundle.path,
            libraryPath: installedLib.path,
            manifest: manifest,
            sha256Verified: installedSha == manifest.sha256.lowercased(),
            hasQuarantine: installedQuarantine,
            signature: installedSig,
            probe: probeResult
        )
    }

    public static func listInstalledPlugins(
        pluginsDir: URL? = nil,
        runner: CommandRunning = ProcessCommandRunner()
    ) -> [FXInstalledPlugin] {
        let dir = pluginsDir ?? pluginsDirURL()
        let fm = FileManager.default
        guard !isSymlink(dir),
              let items = try? fm.contentsOfDirectory(at: dir, includingPropertiesForKeys: nil) else {
            return []
        }

        var result: [FXInstalledPlugin] = []
        for item in items.sorted(by: { $0.lastPathComponent < $1.lastPathComponent }) {
            guard item.pathExtension == "garnetfx", !isSymlink(item) else { continue }
            guard let inspection = try? staticPrecheck(at: item, runner: runner),
                  let manifest = inspection.manifest else {
                continue
            }
            result.append(FXInstalledPlugin(
                bundlePath: item.path,
                libraryPath: inspection.libraryPath,
                manifest: manifest,
                sha256Verified: inspection.sha256 == manifest.sha256.lowercased(),
                hasQuarantine: inspection.hasQuarantine,
                signature: inspection.signature,
                probe: nil
            ))
        }
        return result
    }

    public static func removePlugin(id: String, pluginsDir: URL? = nil) throws {
        guard isValidPluginID(id) else {
            throw FXPluginError.invalidPluginId(id)
        }
        let dir = pluginsDir ?? pluginsDirURL()
        let bundle = dir.appendingPathComponent("\(id).garnetfx", isDirectory: true)
        if isSymlink(bundle) {
            throw FXPluginError.symlinkRefused(bundle.path)
        }
        guard FileManager.default.fileExists(atPath: bundle.path) else {
            throw FXPluginError.notFound(id)
        }
        try FileManager.default.removeItem(at: bundle)
    }
}
