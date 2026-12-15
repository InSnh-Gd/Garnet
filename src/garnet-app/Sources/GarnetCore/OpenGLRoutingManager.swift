import Foundation
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif

public typealias OpenGLDenylistScope = VulkanDenylistScope

/// Exact JSON schema consumed by libglfw.3.dylib / libGLzink.dylib's C denylist parser (garnet_gl_denylist.c).
public struct OpenGLDenylistEntry: Codable, Equatable, Identifiable, Sendable {
    public let bundleId: String
    public let executablePath: String
    public let basename: String
    public let addedAt: String

    public var id: String {
        "\(bundleId)|\(executablePath)|\(basename)"
    }

    public var displayLabel: String {
        if !bundleId.isEmpty { return bundleId }
        if !basename.isEmpty { return basename }
        return executablePath
    }

    public init(bundleId: String, executablePath: String, basename: String, addedAt: String) {
        self.bundleId = bundleId
        self.executablePath = executablePath
        self.basename = basename
        self.addedAt = addedAt
    }
}

public struct OpenGLDenylistDocument: Codable, Equatable, Sendable {
    public let version: Int
    public let denied: [OpenGLDenylistEntry]

    public init(version: Int = 1, denied: [OpenGLDenylistEntry]) {
        self.version = version
        self.denied = denied
    }
}

public enum OpenGLRoutingMode: String, Codable, Equatable, Sendable {
    case whitelist = "whitelist"
    case denylist = "denylist"
}

public struct OpenGLRoutingConfig: Codable, Equatable, Sendable {
    public var version: Int
    public var enabled: Bool
    public var globalLWJGLEnabled: Bool
    public var mode: OpenGLRoutingMode
    public var allowed: [OpenGLDenylistEntry]
    public var denied: [OpenGLDenylistEntry]

    private enum CodingKeys: String, CodingKey {
        case version
        case enabled
        case globalLWJGLEnabled
        case mode
        case allowed
        case denied
    }

    public init(
        version: Int = 2,
        enabled: Bool = true,
        globalLWJGLEnabled: Bool = false,
        mode: OpenGLRoutingMode = .whitelist,
        allowed: [OpenGLDenylistEntry] = [],
        denied: [OpenGLDenylistEntry] = []
    ) {
        self.version = version
        self.enabled = enabled
        self.globalLWJGLEnabled = globalLWJGLEnabled
        self.mode = mode
        self.allowed = allowed
        self.denied = denied
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.version = try c.decodeIfPresent(Int.self, forKey: .version) ?? 2
        self.enabled = try c.decodeIfPresent(Bool.self, forKey: .enabled) ?? true
        self.globalLWJGLEnabled = try c.decodeIfPresent(Bool.self, forKey: .globalLWJGLEnabled) ?? false
        self.mode = try c.decodeIfPresent(OpenGLRoutingMode.self, forKey: .mode) ?? .whitelist
        self.allowed = try c.decodeIfPresent([OpenGLDenylistEntry].self, forKey: .allowed) ?? []
        self.denied = try c.decodeIfPresent([OpenGLDenylistEntry].self, forKey: .denied) ?? []
    }
}

public struct OpenGLSessionEnvironment: Codable, Equatable, Sendable {
    public let javaToolOptions: String?
    public let garnetGLZink: String?

    public init(javaToolOptions: String?, garnetGLZink: String?) {
        self.javaToolOptions = javaToolOptions
        self.garnetGLZink = garnetGLZink
    }

    public var hasGarnetLWJGLTokens: Bool {
        guard let raw = javaToolOptions, !raw.isEmpty else { return false }
        let tokens = Set(OpenGLRoutingManager.tokenizeJavaToolOptions(raw))
        return OpenGLRoutingManager.garnetLWJGLTokens.allSatisfy { tokens.contains($0) }
    }

    public var isZinkEnvActive: Bool {
        garnetGLZink == "1"
    }
}

public struct OpenGLWin64Verification: Codable, Equatable, Sendable {
    public let manifestPath: String
    public let opengl32Path: String
    public let galliumWglPath: String
    public let opengl32Sha256: String
    public let galliumWglSha256: String

    public init(
        manifestPath: String,
        opengl32Path: String,
        galliumWglPath: String,
        opengl32Sha256: String,
        galliumWglSha256: String
    ) {
        self.manifestPath = manifestPath
        self.opengl32Path = opengl32Path
        self.galliumWglPath = galliumWglPath
        self.opengl32Sha256 = opengl32Sha256
        self.galliumWglSha256 = galliumWglSha256
    }
}

public struct OpenGLRoutingStatus: Codable, Equatable, Sendable {
    public let enabled: Bool
    public let globalLWJGLEnabled: Bool
    public let launchAgentInstalled: Bool
    public let eglInstalled: Bool
    public let galliumInstalled: Bool
    public let glesv2Installed: Bool
    public let glZinkShimInstalled: Bool
    public let glfwInstalled: Bool
    public let selfTestBinaryInstalled: Bool
    public let win64WGLInstalled: Bool
    public let win64ManifestValid: Bool
    public let sessionEnv: OpenGLSessionEnvironment
    public let denylistEntries: [OpenGLDenylistEntry]
    public let zinkBundleInstalled: Bool
    public let routingMode: OpenGLRoutingMode
    public let whitelistEntries: [OpenGLDenylistEntry]

    public var nativeRuntimeComplete: Bool {
        eglInstalled && galliumInstalled && glesv2Installed && glZinkShimInstalled && glfwInstalled
    }

    public init(
        enabled: Bool,
        globalLWJGLEnabled: Bool,
        launchAgentInstalled: Bool,
        eglInstalled: Bool,
        galliumInstalled: Bool,
        glesv2Installed: Bool,
        glZinkShimInstalled: Bool,
        glfwInstalled: Bool,
        selfTestBinaryInstalled: Bool,
        win64WGLInstalled: Bool,
        win64ManifestValid: Bool,
        sessionEnv: OpenGLSessionEnvironment,
        denylistEntries: [OpenGLDenylistEntry],
        zinkBundleInstalled: Bool = false,
        routingMode: OpenGLRoutingMode = .whitelist,
        whitelistEntries: [OpenGLDenylistEntry] = OpenGLRoutingManager.builtInWhitelistEntries
    ) {
        self.enabled = enabled
        self.globalLWJGLEnabled = globalLWJGLEnabled
        self.launchAgentInstalled = launchAgentInstalled
        self.eglInstalled = eglInstalled
        self.galliumInstalled = galliumInstalled
        self.glesv2Installed = glesv2Installed
        self.glZinkShimInstalled = glZinkShimInstalled
        self.glfwInstalled = glfwInstalled
        self.selfTestBinaryInstalled = selfTestBinaryInstalled
        self.win64WGLInstalled = win64WGLInstalled
        self.win64ManifestValid = win64ManifestValid
        self.sessionEnv = sessionEnv
        self.denylistEntries = denylistEntries
        self.zinkBundleInstalled = zinkBundleInstalled
        self.routingMode = routingMode
        self.whitelistEntries = whitelistEntries
    }
}

public struct OpenGLToggleResult: Codable, Equatable, Sendable {
    public let enabled: Bool
    public let globalLWJGLEnabled: Bool
    public let launchAgentPath: String
    public let javaToolOptions: String?
    public let garnetGLZink: String?
    public let message: String

    public init(
        enabled: Bool,
        globalLWJGLEnabled: Bool,
        launchAgentPath: String,
        javaToolOptions: String?,
        garnetGLZink: String?,
        message: String
    ) {
        self.enabled = enabled
        self.globalLWJGLEnabled = globalLWJGLEnabled
        self.launchAgentPath = launchAgentPath
        self.javaToolOptions = javaToolOptions
        self.garnetGLZink = garnetGLZink
        self.message = message
    }
}

public struct OpenGLSelfTestResult: Codable, Equatable, Sendable {
    public let passed: Bool
    public let onscreen: Bool
    public let exitCode: Int32
    public let glVersion: String?
    public let glRenderer: String?
    public let glVendor: String?
    public let computePassed: Bool
    public let ssboPassed: Bool
    public let stdout: String
    public let stderr: String
    public let summary: String

    public init(
        passed: Bool,
        onscreen: Bool,
        exitCode: Int32,
        glVersion: String?,
        glRenderer: String?,
        glVendor: String?,
        computePassed: Bool,
        ssboPassed: Bool,
        stdout: String,
        stderr: String,
        summary: String
    ) {
        self.passed = passed
        self.onscreen = onscreen
        self.exitCode = exitCode
        self.glVersion = glVersion
        self.glRenderer = glRenderer
        self.glVendor = glVendor
        self.computePassed = computePassed
        self.ssboPassed = ssboPassed
        self.stdout = stdout
        self.stderr = stderr
        self.summary = summary
    }
}

public enum OpenGLRoutingError: Error, CustomStringConvertible {
    case invalidInput(String)
    case protectedTarget(String)
    case symlinkRefused(String)
    case permissionDenied(String)
    case notFound(String)
    case integrityFailure(String)
    case fileError(String)

    public var description: String {
        switch self {
        case .invalidInput(let m): return "Invalid OpenGL routing argument: \(m)"
        case .protectedTarget(let m): return "Protected system component cannot be denylisted: \(m)"
        case .symlinkRefused(let m): return "Refusing symbolic-link path: \(m)"
        case .permissionDenied(let m): return "Administrator privileges required: \(m)"
        case .notFound(let m): return "Not found: \(m)"
        case .integrityFailure(let m): return "OpenGL payload integrity check failed: \(m)"
        case .fileError(let m): return "File operation failed: \(m)"
        }
    }
}

public enum OpenGLRoutingManager {
    public static let lwjglContextAPIToken = "-Dorg.lwjgl.opengl.contextAPI=EGL"
    public static let lwjglEGLLibToken = "-Dorg.lwjgl.egl.libname=\(GarnetPaths.openglEGLDylibPath)"
    public static let lwjglOpenGLLibToken = "-Dorg.lwjgl.opengl.libname=\(GarnetPaths.openglZinkShimDylibPath)"
    public static let lwjglGLFWLibToken = "-Dorg.lwjgl.glfw.libname=\(GarnetPaths.openglGLFWDylibPath)"

    public static let garnetLWJGLTokens: [String] = [
        lwjglContextAPIToken,
        lwjglEGLLibToken,
        lwjglOpenGLLibToken,
        lwjglGLFWLibToken
    ]

    public static let bundleLWJGLTokens: [String] = [
        lwjglContextAPIToken,
        "-Dorg.lwjgl.egl.libname=\(GarnetPaths.zinkGLResourcesDir)/libEGL.1.dylib",
        "-Dorg.lwjgl.opengl.libname=\(GarnetPaths.zinkGLExecutablePath)",
        "-Dorg.lwjgl.glfw.libname=\(GarnetPaths.zinkGLResourcesDir)/libglfw.3.dylib"
    ]

    private static let garnetLWJGLTokenSet: Set<String> = Set(garnetLWJGLTokens + bundleLWJGLTokens)

    /// Built-in default OpenGL 4.6 Zink whitelist entries (matching garnet_gl_denylist.c).
    public static let builtInWhitelistEntries: [OpenGLDenylistEntry] = [
        OpenGLDenylistEntry(bundleId: "org.prismlauncher.*", executablePath: "", basename: "", addedAt: "built-in"),
        OpenGLDenylistEntry(bundleId: "net.minecraft.*", executablePath: "", basename: "", addedAt: "built-in"),
        OpenGLDenylistEntry(bundleId: "com.mojang.*", executablePath: "", basename: "", addedAt: "built-in"),
        OpenGLDenylistEntry(bundleId: "org.blenderfoundation.blender", executablePath: "", basename: "Blender", addedAt: "built-in")
    ]

    public static let fixedNativeDylibNames: [String] = [
        "libEGL.1.dylib",
        "libGLESv2.2.dylib",
        "libGLzink.dylib",
        "libglfw.3.dylib"
    ]

    public static let win64DLLNames: [String] = [
        "opengl32.dll",
        "libgallium_wgl.dll"
    ]

    public static func isGalliumDylibFilename(_ name: String) -> Bool {
        let prefix = GarnetPaths.openglGalliumDylibPrefix
        let suffix = GarnetPaths.openglGalliumDylibSuffix
        return name.hasPrefix(prefix)
            && name.hasSuffix(suffix)
            && name.count > prefix.count + suffix.count
    }

    /// Discovers a non-symlink Mesa Gallium dylib (`libgallium-*.dylib`) inside `dirURL`.
    public static func discoverGalliumDylib(inDirectory dirURL: URL) -> URL? {
        let fm = FileManager.default
        guard let entries = try? fm.contentsOfDirectory(atPath: dirURL.path) else {
            return nil
        }
        let matches = entries
            .filter { isGalliumDylibFilename($0) }
            .sorted()
            .compactMap { name -> URL? in
                let candidate = dirURL.appendingPathComponent(name)
                var st = stat()
                guard lstat(candidate.path, &st) == 0,
                      (st.st_mode & S_IFMT) == S_IFREG else {
                    return nil
                }
                return candidate
            }
        return matches.count == 1 ? matches[0] : nil
    }

    /// Strict payload helper: requires exactly one regular (non-symlink) `libgallium-*.dylib` in `dirURL`.
    public static func discoverSingleGalliumDylibName(inDirectory dirURL: URL) throws -> String {
        let fm = FileManager.default
        let entries: [String]
        do {
            entries = try fm.contentsOfDirectory(atPath: dirURL.path)
        } catch {
            throw OpenGLRoutingError.notFound("Cannot inspect OpenGL runtime directory \(dirURL.path): \(error.localizedDescription)")
        }
        let matches = entries.filter { isGalliumDylibFilename($0) }.sorted()
        guard matches.count == 1, let matched = matches.first else {
            throw OpenGLRoutingError.integrityFailure(
                "Expected exactly 1 libgallium-*.dylib in \(dirURL.path), found \(matches.count)"
            )
        }
        let fullURL = dirURL.appendingPathComponent(matched)
        try assertNotSymlink(url: fullURL)
        var st = stat()
        guard lstat(fullURL.path, &st) == 0, (st.st_mode & S_IFMT) == S_IFREG else {
            throw OpenGLRoutingError.integrityFailure("Invalid non-regular OpenGL Gallium library: \(fullURL.path)")
        }
        return matched
    }

    // MARK: - Launcher Helper

    public static func minecraftArgsList() -> [String] {
        garnetLWJGLTokens
    }

    public static func minecraftArgs() -> String {
        garnetLWJGLTokens.joined(separator: " ")
    }

    // MARK: - Safe JAVA_TOOL_OPTIONS Merge & Precision Strip

    /// Splits a JAVA_TOOL_OPTIONS value on ASCII whitespace while keeping quoted segments intact.
    public static func tokenizeJavaToolOptions(_ raw: String) -> [String] {
        var tokens: [String] = []
        var current = ""
        var quote: Character? = nil

        for ch in raw {
            if let activeQuote = quote {
                current.append(ch)
                if ch == activeQuote {
                    quote = nil
                }
            } else if ch == "\"" || ch == "'" {
                quote = ch
                current.append(ch)
            } else if ch == " " || ch == "\t" || ch == "\n" || ch == "\r" {
                if !current.isEmpty {
                    tokens.append(current)
                    current = ""
                }
            } else {
                current.append(ch)
            }
        }
        if !current.isEmpty {
            tokens.append(current)
        }
        return tokens
    }

    public static func isGarnetManagedJavaToken(_ token: String) -> Bool {
        garnetLWJGLTokenSet.contains(token)
    }

    /// Preserves every non-Garnet user token verbatim and appends Garnet's 4 inert LWJGL 3 tokens once (idempotent).
    public static func mergeJavaToolOptions(existing: String?) -> String {
        var tokens = tokenizeJavaToolOptions(existing ?? "")
        var present = Set(tokens)
        for token in garnetLWJGLTokens {
            if !present.contains(token) {
                tokens.append(token)
                present.insert(token)
            }
        }
        return tokens.joined(separator: " ")
    }

    /// Strips ONLY Garnet's 4 managed LWJGL 3 tokens, leaving all user JVM options untouched.
    /// Returns nil when no tokens remain so the caller can unset JAVA_TOOL_OPTIONS cleanly.
    public static func stripJavaToolOptions(existing: String?) -> String? {
        guard let existing, !existing.isEmpty else { return nil }
        let kept = tokenizeJavaToolOptions(existing).filter { !isGarnetManagedJavaToken($0) }
        return kept.isEmpty ? nil : kept.joined(separator: " ")
    }

    // MARK: - LaunchAgent & Config

    public static func generateLaunchAgentPlist(cliPath: String = GarnetPaths.selfContainedCLIPath) throws -> Data {
        let dict: [String: Any] = [
            "Label": GarnetPaths.openglEnvAgentLabel,
            "ProgramArguments": [cliPath, "opengl", "apply-session-env"],
            "RunAtLoad": true,
            "LimitLoadToSessionType": "Aqua"
        ]
        return try PropertyListSerialization.data(fromPropertyList: dict, format: .xml, options: 0)
    }

    public static func configURL(scope: OpenGLDenylistScope, env: HostEnvironment) -> URL {
        switch scope {
        case .system, .merged:
            return env.url(forSystemPath: GarnetPaths.openGLRoutingConfigPath)
        case .user:
            let home = env.candidateUserHomeURLs().first ?? URL(fileURLWithPath: NSHomeDirectory())
            return home.appendingPathComponent(GarnetPaths.userOpenGLRoutingConfigRelPath)
        }
    }

    public static func isZinkBundleInstalled(env: HostEnvironment) -> Bool {
        let bundleURL = env.url(forSystemPath: GarnetPaths.zinkGLBundlePath)
        var st = stat()
        guard lstat(bundleURL.path, &st) == 0, (st.st_mode & S_IFMT) == S_IFDIR else {
            return false
        }
        let plistURL = bundleURL.appendingPathComponent("Contents/Info.plist")
        let exeURL = bundleURL.appendingPathComponent("Contents/MacOS/\(GarnetPaths.zinkGLExecutableName)")
        var plistSt = stat()
        var exeSt = stat()
        return lstat(plistURL.path, &plistSt) == 0 && (plistSt.st_mode & S_IFMT) == S_IFREG
            && lstat(exeURL.path, &exeSt) == 0 && (exeSt.st_mode & S_IFMT) == S_IFREG
    }

    private static func readConfigRecord(at url: URL) throws -> (config: OpenGLRoutingConfig, isV2: Bool)? {
        guard FileManager.default.fileExists(atPath: url.path) else {
            return nil
        }
        try assertNotSymlink(url: url)
        let data = try Data(contentsOf: url)
        let cfg = try JSONDecoder().decode(OpenGLRoutingConfig.self, from: data)
        let rawObj = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any]
        let hasModeKey = rawObj?["mode"] is String
        let isV2 = cfg.version >= 2 || hasModeKey
        return (cfg, isV2)
    }

    public static func loadConfig(env: HostEnvironment) -> OpenGLRoutingConfig {
        let sysURL = configURL(scope: .system, env: env)
        let userURL = configURL(scope: .user, env: env)

        if let rec = try? readConfigRecord(at: sysURL) {
            return rec.config
        }
        if let rec = try? readConfigRecord(at: userURL) {
            return rec.config
        }
        let fm = FileManager.default
        let agentInstalled = fm.fileExists(atPath: env.url(forSystemPath: GarnetPaths.openglEnvAgentPath).path)
        let eglInstalled = fm.fileExists(atPath: env.url(forSystemPath: GarnetPaths.openglEGLDylibPath).path)
        let bundleInstalled = isZinkBundleInstalled(env: env)
        return OpenGLRoutingConfig(
            version: 2,
            enabled: agentInstalled || eglInstalled || bundleInstalled,
            globalLWJGLEnabled: false,
            mode: .whitelist
        )
    }

    public static func effectiveRoutingMode(env: HostEnvironment) -> OpenGLRoutingMode {
        let userURL = configURL(scope: .user, env: env)
        if let userRec = try? readConfigRecord(at: userURL), userRec.isV2 {
            return userRec.config.mode
        }
        let sysURL = configURL(scope: .system, env: env)
        if let sysRec = try? readConfigRecord(at: sysURL), sysRec.isV2 {
            return sysRec.config.mode
        }
        // Legacy compatibility: when no v2 opengl-routing.json exists, fall back to
        // denylist mode if a legacy opengl-denylist.json is present.
        for scope in [OpenGLDenylistScope.system, OpenGLDenylistScope.user] {
            let legacyURL = denylistURL(scope: scope, env: env)
            var st = stat()
            if lstat(legacyURL.path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG {
                return .denylist
            }
        }
        return .whitelist
    }

    private static func loadOrInitWritableConfig(at url: URL) throws -> OpenGLRoutingConfig {
        if let rec = try readConfigRecord(at: url) {
            return rec.config
        }
        return OpenGLRoutingConfig(
            version: 2,
            enabled: true,
            globalLWJGLEnabled: false,
            mode: .whitelist
        )
    }

    @discardableResult
    public static func setRoutingMode(
        _ mode: OpenGLRoutingMode,
        scope: OpenGLDenylistScope? = nil,
        env: HostEnvironment
    ) throws -> OpenGLRoutingConfig {
        let targetScope = (scope == nil || scope == .merged) ? defaultWriteScope(env: env) : scope!
        let url = configURL(scope: targetScope, env: env)
        var cfg = try loadOrInitWritableConfig(at: url)
        cfg.version = max(cfg.version, 2)
        cfg.mode = mode
        try saveConfig(cfg, env: env, scope: targetScope)
        return cfg
    }

    public static func loadWhitelist(
        scope: OpenGLDenylistScope = .merged,
        includeBuiltIn: Bool = true,
        env: HostEnvironment
    ) throws -> [OpenGLDenylistEntry] {
        var result: [OpenGLDenylistEntry] = []
        var seen: Set<String> = []

        if includeBuiltIn {
            for item in builtInWhitelistEntries {
                if seen.insert(item.id).inserted {
                    result.append(item)
                }
            }
        }

        let scopes: [OpenGLDenylistScope]
        switch scope {
        case .system: scopes = [.system]
        case .user: scopes = [.user]
        case .merged: scopes = [.system, .user]
        }

        for s in scopes {
            let url = configURL(scope: s, env: env)
            let rec: (config: OpenGLRoutingConfig, isV2: Bool)?
            if scope == .merged {
                rec = try? readConfigRecord(at: url)
            } else {
                rec = try readConfigRecord(at: url)
            }
            if let items = rec?.config.allowed {
                for item in items {
                    if seen.insert(item.id).inserted {
                        result.append(item)
                    }
                }
            }
        }
        return result
    }

    @discardableResult
    public static func addWhitelistTarget(
        _ target: String,
        scope: OpenGLDenylistScope? = nil,
        env: HostEnvironment,
        timestamp: String? = nil
    ) throws -> (entry: OpenGLDenylistEntry, entries: [OpenGLDenylistEntry]) {
        let targetScope = (scope == nil || scope == .merged) ? defaultWriteScope(env: env) : scope!
        let entry = try resolveDenylistEntry(forTarget: target, timestamp: timestamp)
        let url = configURL(scope: targetScope, env: env)
        var cfg = try loadOrInitWritableConfig(at: url)
        cfg.version = max(cfg.version, 2)
        if !cfg.allowed.contains(where: { $0.id == entry.id }) {
            cfg.allowed.append(entry)
            try saveConfig(cfg, env: env, scope: targetScope)
        }
        return (entry, cfg.allowed)
    }

    @discardableResult
    public static func removeWhitelistTarget(
        _ target: String,
        scope: OpenGLDenylistScope? = nil,
        env: HostEnvironment
    ) throws -> (removed: Int, entries: [OpenGLDenylistEntry]) {
        let clean = target.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !clean.isEmpty else {
            throw OpenGLRoutingError.invalidInput("Target to remove cannot be empty")
        }
        let targetScope = (scope == nil || scope == .merged) ? defaultWriteScope(env: env) : scope!
        let resolvedApp = try? resolveDenylistEntry(forTarget: clean)
        let url = configURL(scope: targetScope, env: env)
        guard var cfg = try readConfigRecord(at: url)?.config else {
            return (0, [])
        }
        let before = cfg.allowed.count
        cfg.allowed.removeAll { item in
            if item.bundleId == clean || item.executablePath == clean || item.basename == clean || item.id == clean {
                return true
            }
            if let r = resolvedApp {
                if !r.bundleId.isEmpty && item.bundleId == r.bundleId { return true }
                if !r.executablePath.isEmpty && item.executablePath == r.executablePath { return true }
                if !r.basename.isEmpty && item.basename == r.basename && item.bundleId.isEmpty && item.executablePath.isEmpty {
                    return true
                }
            }
            return false
        }
        let removed = before - cfg.allowed.count
        if removed > 0 {
            cfg.version = max(cfg.version, 2)
            try saveConfig(cfg, env: env, scope: targetScope)
        }
        return (removed, cfg.allowed)
    }

    public static func matchesPattern(
        _ pattern: String,
        candidate: String?,
        caseInsensitive: Bool
    ) -> Bool {
        guard !pattern.isEmpty, let candidate, !candidate.isEmpty else { return false }
        if pattern.hasSuffix("*") {
            guard pattern.count >= 2 else { return false }
            let prefix = String(pattern.dropLast())
            guard candidate.count > prefix.count else { return false }
            if caseInsensitive {
                return candidate.lowercased().hasPrefix(prefix.lowercased())
            }
            return candidate.hasPrefix(prefix)
        }
        if caseInsensitive {
            return pattern.lowercased() == candidate.lowercased()
        }
        return pattern == candidate
    }

    public static func matchesRoutingEntry(
        _ entry: OpenGLDenylistEntry,
        bundleId: String?,
        executablePath: String?,
        basename: String?
    ) -> Bool {
        if !entry.bundleId.isEmpty &&
           matchesPattern(entry.bundleId, candidate: bundleId, caseInsensitive: true) {
            return true
        }
        if !entry.executablePath.isEmpty &&
           matchesPattern(entry.executablePath, candidate: executablePath, caseInsensitive: false) {
            return true
        }
        if !entry.basename.isEmpty &&
           matchesPattern(entry.basename, candidate: basename, caseInsensitive: false) {
            return true
        }
        return false
    }

    public static func shouldUseZink(
        bundleId: String? = nil,
        executablePath: String? = nil,
        basename: String? = nil,
        explicitLWJGLZink: Bool = false,
        env: HostEnvironment
    ) -> Bool {
        let sysRec = try? readConfigRecord(at: configURL(scope: .system, env: env))
        let userRec = try? readConfigRecord(at: configURL(scope: .user, env: env))
        if (sysRec?.config.enabled == false) || (userRec?.config.enabled == false) {
            return false
        }

        let legacyDenied = (try? loadDenylist(scope: .merged, env: env)) ?? []
        let v2Denied = (sysRec?.config.denied ?? []) + (userRec?.config.denied ?? [])
        let allDenied = legacyDenied + v2Denied
        let isDenied = allDenied.contains {
            matchesRoutingEntry($0, bundleId: bundleId, executablePath: executablePath, basename: basename)
        }

        let mode = effectiveRoutingMode(env: env)
        if mode == .denylist {
            return !isDenied
        }

        if isDenied {
            return false
        }

        let isJava = basename == "java" || basename == "javaw"
        if isJava && explicitLWJGLZink {
            return true
        }

        let allowed = (try? loadWhitelist(scope: .merged, includeBuiltIn: true, env: env)) ?? builtInWhitelistEntries
        return allowed.contains {
            matchesRoutingEntry($0, bundleId: bundleId, executablePath: executablePath, basename: basename)
        }
    }

    public static func saveConfig(
        _ config: OpenGLRoutingConfig,
        env: HostEnvironment,
        scope: OpenGLDenylistScope? = nil
    ) throws {
        let chosenScope: OpenGLDenylistScope
        if let scope, scope != .merged {
            chosenScope = scope
        } else {
            let isSandbox = env.sysRoot.path != "/"
            chosenScope = (isSandbox || env.effectiveUID == 0) ? .system : .user
        }
        let url = configURL(scope: chosenScope, env: env)
        try assertNotSymlink(url: url)
        let dir = url.deletingLastPathComponent()
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        let enc = JSONEncoder()
        enc.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        let data = try enc.encode(config)
        try data.write(to: url, options: .atomic)
        try? FileManager.default.setAttributes([.posixPermissions: 0o644], ofItemAtPath: url.path)
    }

    private static func assertNotSymlink(url: URL) throws {
        var st = stat()
        if lstat(url.path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFLNK {
            throw OpenGLRoutingError.symlinkRefused(url.path)
        }
    }

    private static func activeConsoleUID(env: HostEnvironment) -> UInt32? {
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

    private static func runLaunchctlSessionEnv(_ args: [String], env: HostEnvironment) {
        let isSandbox = env.sysRoot.path != "/"
        if !isSandbox && env.effectiveUID == 0, let guiUID = activeConsoleUID(env: env) {
            _ = env.runner.run("/bin/launchctl", ["asuser", "\(guiUID)", "/bin/launchctl"] + args)
        }
        _ = env.runner.run("/bin/launchctl", args)
    }

    private static func readLaunchctlSessionEnv(_ key: String, env: HostEnvironment) -> String? {
        let isSandbox = env.sysRoot.path != "/"
        if !isSandbox && env.effectiveUID == 0, let guiUID = activeConsoleUID(env: env) {
            let guiRes = env.runner.run("/bin/launchctl", ["asuser", "\(guiUID)", "/bin/launchctl", "getenv", key])
            if guiRes.exitCode == 0 {
                let trimmed = guiRes.stdout.trimmingCharacters(in: .whitespacesAndNewlines)
                if !trimmed.isEmpty { return trimmed }
            }
        }
        let res = env.runner.run("/bin/launchctl", ["getenv", key])
        guard res.exitCode == 0 else { return nil }
        let trimmed = res.stdout.trimmingCharacters(in: .whitespacesAndNewlines)
        return trimmed.isEmpty ? nil : trimmed
    }

    public static func readSessionEnv(env: HostEnvironment) -> OpenGLSessionEnvironment {
        return OpenGLSessionEnvironment(
            javaToolOptions: readLaunchctlSessionEnv("JAVA_TOOL_OPTIONS", env: env),
            garnetGLZink: readLaunchctlSessionEnv("GARNET_GL_ZINK", env: env)
        )
    }

    private static func writeStrippedJavaToolOptions(existing: String?, env: HostEnvironment) -> String? {
        let stripped = stripJavaToolOptions(existing: existing)
        if let remaining = stripped {
            if remaining != existing {
                runLaunchctlSessionEnv(["setenv", "JAVA_TOOL_OPTIONS", remaining], env: env)
            }
            return remaining
        } else {
            if existing != nil {
                runLaunchctlSessionEnv(["unsetenv", "JAVA_TOOL_OPTIONS"], env: env)
            }
            return nil
        }
    }

    @discardableResult
    public static func applySessionEnv(env: HostEnvironment) -> OpenGLToggleResult {
        let cfg = loadConfig(env: env)
        let current = readSessionEnv(env: env)

        if cfg.enabled && cfg.globalLWJGLEnabled {
            let merged = mergeJavaToolOptions(existing: current.javaToolOptions)
            runLaunchctlSessionEnv(["setenv", "JAVA_TOOL_OPTIONS", merged], env: env)
            runLaunchctlSessionEnv(["setenv", "GARNET_GL_ZINK", "1"], env: env)
            return OpenGLToggleResult(
                enabled: true,
                globalLWJGLEnabled: true,
                launchAgentPath: GarnetPaths.openglEnvAgentPath,
                javaToolOptions: merged,
                garnetGLZink: "1",
                message: "Applied Garnet OpenGL 4.6 Zink session environment (global LWJGL 3 enabled)."
            )
        } else if cfg.enabled {
            let remaining = writeStrippedJavaToolOptions(existing: current.javaToolOptions, env: env)
            runLaunchctlSessionEnv(["setenv", "GARNET_GL_ZINK", "1"], env: env)
            return OpenGLToggleResult(
                enabled: true,
                globalLWJGLEnabled: false,
                launchAgentPath: GarnetPaths.openglEnvAgentPath,
                javaToolOptions: remaining,
                garnetGLZink: "1",
                message: "Applied Garnet OpenGL 4.6 Zink session environment (global LWJGL 3 off; user JAVA_TOOL_OPTIONS preserved)."
            )
        } else {
            let remaining = writeStrippedJavaToolOptions(existing: current.javaToolOptions, env: env)
            runLaunchctlSessionEnv(["unsetenv", "GARNET_GL_ZINK"], env: env)
            return OpenGLToggleResult(
                enabled: false,
                globalLWJGLEnabled: cfg.globalLWJGLEnabled,
                launchAgentPath: GarnetPaths.openglEnvAgentPath,
                javaToolOptions: remaining,
                garnetGLZink: nil,
                message: "Cleared Garnet OpenGL 4.6 Zink session environment (user JAVA_TOOL_OPTIONS preserved)."
            )
        }
    }

    @discardableResult
    public static func enable(env: HostEnvironment, globalLWJGL: Bool? = nil) throws -> OpenGLToggleResult {
        let isSandbox = env.sysRoot.path != "/"
        if !isSandbox && env.effectiveUID != 0 {
            throw OpenGLRoutingError.permissionDenied(
                "Writing \(GarnetPaths.openglEnvAgentPath) requires root privileges (use sudo garnetctl opengl enable or Garnet.app)."
            )
        }

        var cfg = loadConfig(env: env)
        cfg.enabled = true
        if let globalLWJGL {
            cfg.globalLWJGLEnabled = globalLWJGL
        }
        try saveConfig(cfg, env: env, scope: .system)

        let agentURL = env.url(forSystemPath: GarnetPaths.openglEnvAgentPath)
        try assertNotSymlink(url: agentURL)
        let fm = FileManager.default
        try fm.createDirectory(at: agentURL.deletingLastPathComponent(), withIntermediateDirectories: true)
        let plistData = try generateLaunchAgentPlist()
        try plistData.write(to: agentURL, options: .atomic)
        try? fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: agentURL.path)

        if !isSandbox, let guiUID = activeConsoleUID(env: env) {
            _ = env.runner.run("/bin/launchctl", ["bootout", "gui/\(guiUID)/\(GarnetPaths.openglEnvAgentLabel)"])
            _ = env.runner.run("/bin/launchctl", ["bootstrap", "gui/\(guiUID)", GarnetPaths.openglEnvAgentPath])
        }

        let applied = applySessionEnv(env: env)
        return OpenGLToggleResult(
            enabled: true,
            globalLWJGLEnabled: cfg.globalLWJGLEnabled,
            launchAgentPath: GarnetPaths.openglEnvAgentPath,
            javaToolOptions: applied.javaToolOptions,
            garnetGLZink: applied.garnetGLZink,
            message: "Enabled Garnet OpenGL 4.6 Zink runtime (global LWJGL 3: \(cfg.globalLWJGLEnabled ? "on" : "off"))."
        )
    }

    @discardableResult
    public static func disable(env: HostEnvironment) throws -> OpenGLToggleResult {
        let isSandbox = env.sysRoot.path != "/"
        if !isSandbox && env.effectiveUID != 0 {
            throw OpenGLRoutingError.permissionDenied(
                "Removing \(GarnetPaths.openglEnvAgentPath) requires root privileges (use sudo garnetctl opengl disable or Garnet.app)."
            )
        }

        var cfg = loadConfig(env: env)
        cfg.enabled = false
        try saveConfig(cfg, env: env, scope: .system)

        if !isSandbox, let guiUID = activeConsoleUID(env: env) {
            _ = env.runner.run("/bin/launchctl", ["bootout", "gui/\(guiUID)/\(GarnetPaths.openglEnvAgentLabel)"])
        }

        let agentURL = env.url(forSystemPath: GarnetPaths.openglEnvAgentPath)
        let fm = FileManager.default
        if fm.fileExists(atPath: agentURL.path) {
            try assertNotSymlink(url: agentURL)
            try fm.removeItem(at: agentURL)
        }

        let applied = applySessionEnv(env: env)
        return OpenGLToggleResult(
            enabled: false,
            globalLWJGLEnabled: cfg.globalLWJGLEnabled,
            launchAgentPath: GarnetPaths.openglEnvAgentPath,
            javaToolOptions: applied.javaToolOptions,
            garnetGLZink: applied.garnetGLZink,
            message: "Disabled Garnet OpenGL 4.6 Zink runtime and stripped Garnet LWJGL tokens (user JAVA_TOOL_OPTIONS preserved)."
        )
    }

    @discardableResult
    public static func setGlobalLWJGL(enabled: Bool, env: HostEnvironment) throws -> OpenGLToggleResult {
        var cfg = loadConfig(env: env)
        cfg.globalLWJGLEnabled = enabled
        let isSandbox = env.sysRoot.path != "/"
        let scope: OpenGLDenylistScope = (isSandbox || env.effectiveUID == 0) ? .system : .user
        try saveConfig(cfg, env: env, scope: scope)

        let applied = applySessionEnv(env: env)
        let stateText = enabled ? "on" : "off"
        return OpenGLToggleResult(
            enabled: cfg.enabled,
            globalLWJGLEnabled: enabled,
            launchAgentPath: GarnetPaths.openglEnvAgentPath,
            javaToolOptions: applied.javaToolOptions,
            garnetGLZink: applied.garnetGLZink,
            message: "Set global LWJGL 3 JAVA_TOOL_OPTIONS routing to \(stateText) (user JVM options preserved)."
        )
    }

    // MARK: - Per-App OpenGL Denylist (opengl-denylist.json)

    public static func denylistURL(scope: OpenGLDenylistScope, env: HostEnvironment) -> URL {
        switch scope {
        case .system, .merged:
            return env.url(forSystemPath: GarnetPaths.openglDenylistPath)
        case .user:
            let home = env.candidateUserHomeURLs().first ?? URL(fileURLWithPath: NSHomeDirectory())
            return home.appendingPathComponent(GarnetPaths.userOpenGLDenylistRelPath)
        }
    }

    public static func defaultWriteScope(env: HostEnvironment) -> OpenGLDenylistScope {
        let isSandbox = env.sysRoot.path != "/"
        return (isSandbox || env.effectiveUID == 0) ? .system : .user
    }

    public static func loadDenylist(
        scope: OpenGLDenylistScope = .merged,
        env: HostEnvironment
    ) throws -> [OpenGLDenylistEntry] {
        func readFile(at url: URL) throws -> [OpenGLDenylistEntry] {
            guard FileManager.default.fileExists(atPath: url.path) else {
                return []
            }
            try assertNotSymlink(url: url)
            let data = try Data(contentsOf: url)
            let doc = try JSONDecoder().decode(OpenGLDenylistDocument.self, from: data)
            return doc.denied
        }

        switch scope {
        case .system:
            return try readFile(at: denylistURL(scope: .system, env: env))
        case .user:
            return try readFile(at: denylistURL(scope: .user, env: env))
        case .merged:
            var merged: [OpenGLDenylistEntry] = []
            var seen: Set<String> = []
            for s in [OpenGLDenylistScope.system, OpenGLDenylistScope.user] {
                let items = (try? readFile(at: denylistURL(scope: s, env: env))) ?? []
                for item in items {
                    if seen.insert(item.id).inserted {
                        merged.append(item)
                    }
                }
            }
            return merged
        }
    }

    public static func saveDenylist(
        _ entries: [OpenGLDenylistEntry],
        scope: OpenGLDenylistScope,
        env: HostEnvironment
    ) throws {
        let targetScope = (scope == .merged) ? defaultWriteScope(env: env) : scope
        let url = denylistURL(scope: targetScope, env: env)
        try assertNotSymlink(url: url)
        let dir = url.deletingLastPathComponent()
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        let doc = OpenGLDenylistDocument(version: 1, denied: entries)
        let enc = JSONEncoder()
        enc.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        let data = try enc.encode(doc)
        try data.write(to: url, options: .atomic)
        try? FileManager.default.setAttributes([.posixPermissions: 0o644], ofItemAtPath: url.path)
    }

    public static func resolveDenylistEntry(
        forTarget rawTarget: String,
        timestamp: String? = nil
    ) throws -> OpenGLDenylistEntry {
        do {
            let vkEntry = try VulkanRoutingManager.resolveDenylistEntry(forTarget: rawTarget, timestamp: timestamp)
            return OpenGLDenylistEntry(
                bundleId: vkEntry.bundleId,
                executablePath: vkEntry.executablePath,
                basename: vkEntry.basename,
                addedAt: vkEntry.addedAt
            )
        } catch let err as VulkanRoutingError {
            switch err {
            case .protectedTarget(let m): throw OpenGLRoutingError.protectedTarget(m)
            case .notFound(let m): throw OpenGLRoutingError.notFound(m)
            case .invalidInput(let m): throw OpenGLRoutingError.invalidInput(m)
            default: throw OpenGLRoutingError.invalidInput(err.description)
            }
        }
    }

    @discardableResult
    public static func addDenylistTarget(
        _ target: String,
        scope: OpenGLDenylistScope? = nil,
        env: HostEnvironment,
        timestamp: String? = nil
    ) throws -> (entry: OpenGLDenylistEntry, entries: [OpenGLDenylistEntry]) {
        let targetScope = scope ?? defaultWriteScope(env: env)
        let entry = try resolveDenylistEntry(forTarget: target, timestamp: timestamp)
        var current = try loadDenylist(scope: targetScope, env: env)
        if !current.contains(where: { $0.id == entry.id }) {
            current.append(entry)
            try saveDenylist(current, scope: targetScope, env: env)
        }
        return (entry, current)
    }

    @discardableResult
    public static func removeDenylistTarget(
        _ target: String,
        scope: OpenGLDenylistScope? = nil,
        env: HostEnvironment
    ) throws -> (removed: Int, entries: [OpenGLDenylistEntry]) {
        let clean = target.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !clean.isEmpty else {
            throw OpenGLRoutingError.invalidInput("Target to remove cannot be empty")
        }
        let targetScope = scope ?? defaultWriteScope(env: env)
        let resolvedApp = try? resolveDenylistEntry(forTarget: clean)
        var current = try loadDenylist(scope: targetScope, env: env)
        let before = current.count
        current.removeAll { item in
            if item.bundleId == clean || item.executablePath == clean || item.basename == clean || item.id == clean {
                return true
            }
            if let r = resolvedApp {
                if !r.bundleId.isEmpty && item.bundleId == r.bundleId { return true }
                if !r.executablePath.isEmpty && item.executablePath == r.executablePath { return true }
                if !r.basename.isEmpty && item.basename == r.basename && item.bundleId.isEmpty && item.executablePath.isEmpty {
                    return true
                }
            }
            return false
        }
        let removed = before - current.count
        if removed > 0 {
            try saveDenylist(current, scope: targetScope, env: env)
        }
        return (removed, current)
    }

    // MARK: - Win64 WGL Zink SHA-256 Manifest Verification

    /// Fail-closed verification of win64/MANIFEST.sha256, opengl32.dll, and libgallium_wgl.dll.
    /// Rejects symlinks, malformed manifest entries, missing DLLs, path traversal, and hash mismatches.
    public static func verifyWin64Manifest(
        inDirectory win64Dir: URL
    ) throws -> OpenGLWin64Verification {
        let fm = FileManager.default
        try assertNotSymlink(url: win64Dir)
        var isDir: ObjCBool = false
        guard fm.fileExists(atPath: win64Dir.path, isDirectory: &isDir), isDir.boolValue else {
            throw OpenGLRoutingError.notFound("Win64 WGL Zink directory missing at \(win64Dir.path)")
        }

        let manifestURL = win64Dir.appendingPathComponent("MANIFEST.sha256")
        try assertNotSymlink(url: manifestURL)
        guard fm.fileExists(atPath: manifestURL.path) else {
            throw OpenGLRoutingError.integrityFailure("Missing \(manifestURL.path)")
        }

        let manifestText = try String(contentsOf: manifestURL, encoding: .utf8)
        var expectedHashes: [String: String] = [:]
        for rawLine in manifestText.components(separatedBy: .newlines) {
            let trimmed = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            if trimmed.isEmpty || trimmed.hasPrefix("#") { continue }
            guard let sepIdx = trimmed.firstIndex(where: { $0 == " " || $0 == "\t" }) else {
                throw OpenGLRoutingError.integrityFailure("Malformed MANIFEST.sha256 line: \(trimmed)")
            }
            let digest = String(trimmed[..<sepIdx]).lowercased()
            guard digest.count == 64, digest.allSatisfy({ ($0 >= "0" && $0 <= "9") || ($0 >= "a" && $0 <= "f") }) else {
                throw OpenGLRoutingError.integrityFailure("Invalid SHA-256 digest in MANIFEST.sha256: \(digest)")
            }
            var relName = String(trimmed[sepIdx...]).trimmingCharacters(in: .whitespaces)
            if relName.hasPrefix("*") {
                relName = String(relName.dropFirst())
            }
            if relName.hasPrefix("./") {
                relName = String(relName.dropFirst(2))
            }
            guard !relName.isEmpty,
                  !relName.contains("/"),
                  !relName.contains("\\"),
                  relName != ".",
                  relName != ".." else {
                throw OpenGLRoutingError.integrityFailure("Invalid filename in MANIFEST.sha256: \(relName)")
            }
            if expectedHashes[relName] != nil {
                throw OpenGLRoutingError.integrityFailure("Duplicate entry in MANIFEST.sha256: \(relName)")
            }
            expectedHashes[relName] = digest
        }

        for requiredName in win64DLLNames {
            guard expectedHashes[requiredName] != nil else {
                throw OpenGLRoutingError.integrityFailure("MANIFEST.sha256 missing required entry \(requiredName)")
            }
        }

        var actualHashes: [String: String] = [:]
        for (name, expected) in expectedHashes {
            let fileURL = win64Dir.appendingPathComponent(name)
            try assertNotSymlink(url: fileURL)
            var fileIsDir: ObjCBool = false
            guard fm.fileExists(atPath: fileURL.path, isDirectory: &fileIsDir), !fileIsDir.boolValue else {
                throw OpenGLRoutingError.integrityFailure("Missing regular file listed in MANIFEST.sha256: \(fileURL.path)")
            }
            let actual = try PayloadVerifier.sha256Hex(fileURL: fileURL)
            guard actual == expected else {
                throw OpenGLRoutingError.integrityFailure(
                    "SHA-256 mismatch for \(name): expected \(expected), got \(actual)"
                )
            }
            actualHashes[name] = actual
        }

        let opengl32URL = win64Dir.appendingPathComponent("opengl32.dll")
        let galliumURL = win64Dir.appendingPathComponent("libgallium_wgl.dll")
        return OpenGLWin64Verification(
            manifestPath: manifestURL.path,
            opengl32Path: opengl32URL.path,
            galliumWglPath: galliumURL.path,
            opengl32Sha256: actualHashes["opengl32.dll"] ?? "",
            galliumWglSha256: actualHashes["libgallium_wgl.dll"] ?? ""
        )
    }

    public static func verifyWin64Manifest(env: HostEnvironment) throws -> OpenGLWin64Verification {
        let win64Dir = env.url(forSystemPath: GarnetPaths.openglWin64Dir)
        return try verifyWin64Manifest(inDirectory: win64Dir)
    }

    // MARK: - Self-Test Runner & Output Parser

    public static func parseSelfTestOutput(
        stdout: String,
        stderr: String,
        exitCode: Int32,
        onscreen: Bool
    ) -> OpenGLSelfTestResult {
        let combined = stdout + "\n" + stderr
        var glVersion: String? = nil
        var glRenderer: String? = nil
        var glVendor: String? = nil
        var computePassed = false
        var ssboPassed = false
        var sawExplicitFail = false

        for rawLine in combined.components(separatedBy: .newlines) {
            let line = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            if line.isEmpty { continue }
            let upper = line.uppercased()

            if let val = extractFieldValue(line: line, keys: ["GL_VERSION", "VERSION"]) {
                if glVersion == nil { glVersion = val }
            }
            if let val = extractFieldValue(line: line, keys: ["GL_RENDERER", "RENDERER"]) {
                if glRenderer == nil { glRenderer = val }
            }
            if let val = extractFieldValue(line: line, keys: ["GL_VENDOR", "VENDOR"]) {
                if glVendor == nil { glVendor = val }
            }

            if upper.contains("COMPUTE") {
                if upper.contains("PASS") || upper.contains("OK") {
                    computePassed = true
                } else if upper.contains("FAIL") || upper.contains("ERROR") {
                    sawExplicitFail = true
                }
            }
            if upper.contains("SSBO") {
                if upper.contains("PASS") || upper.contains("OK") {
                    ssboPassed = true
                } else if upper.contains("FAIL") || upper.contains("ERROR") {
                    sawExplicitFail = true
                }
            }
            if upper.hasPrefix("FAIL") || upper.contains("SELF_TEST=FAIL") || upper.contains("RESULT=FAIL") {
                sawExplicitFail = true
            }
        }

        let versionOK = glVersion.map(isOpenGLVersionAtLeast46) ?? (exitCode == 0)
        let passed = (exitCode == 0) && !sawExplicitFail && versionOK && computePassed && ssboPassed
        let modeLabel = onscreen ? "onscreen" : "offscreen"
        let summary: String
        if passed {
            summary = "OpenGL 4.6 self-test (\(modeLabel)) PASSED: \(glVersion ?? "4.6") on \(glRenderer ?? "Zink") (compute=PASS, ssbo=PASS)."
        } else {
            summary = "OpenGL 4.6 self-test (\(modeLabel)) FAILED (exit=\(exitCode), version=\(glVersion ?? "unknown"), compute=\(computePassed ? "PASS" : "FAIL"), ssbo=\(ssboPassed ? "PASS" : "FAIL"))."
        }

        return OpenGLSelfTestResult(
            passed: passed,
            onscreen: onscreen,
            exitCode: exitCode,
            glVersion: glVersion,
            glRenderer: glRenderer,
            glVendor: glVendor,
            computePassed: computePassed,
            ssboPassed: ssboPassed,
            stdout: stdout,
            stderr: stderr,
            summary: summary
        )
    }

    private static func extractFieldValue(line: String, keys: [String]) -> String? {
        for key in keys {
            for sep in ["=", ":"] {
                let prefix = key + sep
                if line.uppercased().hasPrefix(prefix) {
                    let idx = line.index(line.startIndex, offsetBy: prefix.count)
                    let val = line[idx...].trimmingCharacters(in: .whitespacesAndNewlines)
                    if !val.isEmpty { return val }
                }
            }
        }
        return nil
    }

    public static func isOpenGLVersionAtLeast46(_ versionString: String) -> Bool {
        let trimmed = versionString.trimmingCharacters(in: .whitespacesAndNewlines)
        guard let token = trimmed.split(whereSeparator: { $0 == " " || $0 == "\t" }).first else {
            return false
        }
        let parts = token.split(separator: ".")
        guard parts.count >= 2,
              let major = Int(parts[0]),
              let minor = Int(parts[1]) else {
            return false
        }
        return major > 4 || (major == 4 && minor >= 6)
    }

    public static func runSelfTest(
        onscreen: Bool = false,
        env: HostEnvironment
    ) -> OpenGLSelfTestResult {
        let testBinURL = env.url(forSystemPath: GarnetPaths.openglTestBinPath)
        guard FileManager.default.fileExists(atPath: testBinURL.path) else {
            return OpenGLSelfTestResult(
                passed: false,
                onscreen: onscreen,
                exitCode: 127,
                glVersion: nil,
                glRenderer: nil,
                glVendor: nil,
                computePassed: false,
                ssboPassed: false,
                stdout: "",
                stderr: "Self-test binary not installed at \(GarnetPaths.openglTestBinPath)",
                summary: "OpenGL 4.6 self-test binary missing at \(GarnetPaths.openglTestBinPath)."
            )
        }
        let flag = onscreen ? "--onscreen" : "--offscreen"
        let res = env.runner.run(testBinURL.path, [flag])
        return parseSelfTestOutput(stdout: res.stdout, stderr: res.stderr, exitCode: res.exitCode, onscreen: onscreen)
    }

    // MARK: - Unified Status Collection

    public static func collectStatus(env: HostEnvironment) -> OpenGLRoutingStatus {
        let fm = FileManager.default
        let cfg = loadConfig(env: env)
        let bundleInstalled = isZinkBundleInstalled(env: env)
        let bundleResDir = env.url(forSystemPath: GarnetPaths.zinkGLResourcesDir)
        let agentInstalled = fm.fileExists(atPath: env.url(forSystemPath: GarnetPaths.openglEnvAgentPath).path)
        let eglInstalled = fm.fileExists(atPath: env.url(forSystemPath: GarnetPaths.openglEGLDylibPath).path)
            || fm.fileExists(atPath: bundleResDir.appendingPathComponent("libEGL.1.dylib").path)
        let galliumInstalled = discoverGalliumDylib(inDirectory: env.url(forSystemPath: GarnetPaths.openglRootDir)) != nil
            || discoverGalliumDylib(inDirectory: bundleResDir) != nil
        let glesv2Installed = fm.fileExists(atPath: env.url(forSystemPath: GarnetPaths.openglGLESv2DylibPath).path)
            || fm.fileExists(atPath: bundleResDir.appendingPathComponent("libGLESv2.2.dylib").path)
        let glZinkShimInstalled = fm.fileExists(atPath: env.url(forSystemPath: GarnetPaths.openglZinkShimDylibPath).path)
            || bundleInstalled
        let glfwInstalled = fm.fileExists(atPath: env.url(forSystemPath: GarnetPaths.openglGLFWDylibPath).path)
            || fm.fileExists(atPath: bundleResDir.appendingPathComponent("libglfw.3.dylib").path)
        let selfTestInstalled = fm.fileExists(atPath: env.url(forSystemPath: GarnetPaths.openglTestBinPath).path)
        let win64Opengl = fm.fileExists(atPath: env.url(forSystemPath: GarnetPaths.openglWin64Opengl32Path).path)
        let win64Gallium = fm.fileExists(atPath: env.url(forSystemPath: GarnetPaths.openglWin64GalliumWglPath).path)
        let win64Installed = win64Opengl && win64Gallium
        let win64Valid = (try? verifyWin64Manifest(env: env)) != nil
        let sessionEnv = readSessionEnv(env: env)
        let denylist = (try? loadDenylist(scope: .merged, env: env)) ?? []
        let routingMode = effectiveRoutingMode(env: env)
        let whitelist = (try? loadWhitelist(scope: .merged, includeBuiltIn: true, env: env)) ?? builtInWhitelistEntries

        return OpenGLRoutingStatus(
            enabled: cfg.enabled,
            globalLWJGLEnabled: cfg.globalLWJGLEnabled,
            launchAgentInstalled: agentInstalled,
            eglInstalled: eglInstalled,
            galliumInstalled: galliumInstalled,
            glesv2Installed: glesv2Installed,
            glZinkShimInstalled: glZinkShimInstalled,
            glfwInstalled: glfwInstalled,
            selfTestBinaryInstalled: selfTestInstalled,
            win64WGLInstalled: win64Installed,
            win64ManifestValid: win64Valid,
            sessionEnv: sessionEnv,
            denylistEntries: denylist,
            zinkBundleInstalled: bundleInstalled,
            routingMode: routingMode,
            whitelistEntries: whitelist
        )
    }

    // MARK: - Uninstall Auto-Cleanup Hook

    /// Boots out com.garnet.opengl-env, strips ONLY Garnet's 4 -Dorg.lwjgl.* tokens from
    /// JAVA_TOOL_OPTIONS (preserving all user JVM flags), and unsets GARNET_GL_ZINK.
    public static func performUninstallCleanup(env: HostEnvironment, dryRun: Bool = false) -> [String] {
        var actions: [String] = []
        let isSandbox = env.sysRoot.path != "/"

        if !dryRun {
            if !isSandbox, let guiUID = activeConsoleUID(env: env) {
                _ = env.runner.run("/bin/launchctl", ["bootout", "gui/\(guiUID)/\(GarnetPaths.openglEnvAgentLabel)"])
            }
            let current = readSessionEnv(env: env)
            _ = writeStrippedJavaToolOptions(existing: current.javaToolOptions, env: env)
            runLaunchctlSessionEnv(["unsetenv", "GARNET_GL_ZINK"], env: env)
        }
        actions.append("bootout com.garnet.opengl-env, strip Garnet LWJGL tokens from JAVA_TOOL_OPTIONS, unset GARNET_GL_ZINK")
        return actions
    }
}
