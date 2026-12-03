import Foundation
#if canImport(GarnetCore)
import GarnetCore
#endif

extension GarnetCLI {
    static func cmdPlugin(_ args: [String]) throws -> Int32 {
        guard let sub = args.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "plugin requires a subcommand: list | install | probe | remove"
            ])
        }
        let rest = Array(args.dropFirst())
        switch sub {
        case "list":
            return try cmdPluginList(rest)
        case "probe":
            return try cmdPluginProbe(rest)
        case "install":
            return try cmdPluginInstall(rest)
        case "remove":
            return try cmdPluginRemove(rest)
        default:
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Unknown plugin subcommand '\(sub)' (expected list, install, probe, or remove)"
            ])
        }
    }

    static func cmdFX(_ args: [String]) throws -> Int32 {
        guard let sub = args.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "fx requires a subcommand: status | set"
            ])
        }
        let rest = Array(args.dropFirst())
        switch sub {
        case "status":
            return try cmdFXStatus(rest)
        case "set":
            return try cmdFXSet(rest)
        default:
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Unknown fx subcommand '\(sub)' (expected status or set)"
            ])
        }
    }

    private static func cmdPluginList(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--plugins-dir"], boolFlags: ["--json"])
        let dir = parsed.options["--plugins-dir"].map { URL(fileURLWithPath: $0, isDirectory: true) }
        let plugins = FXPluginManager.listInstalledPlugins(pluginsDir: dir)
        if parsed.flags.contains("--json") {
            try emitJSON(plugins)
        } else if plugins.isEmpty {
            print("No FX plugins installed in \((dir ?? FXPluginManager.pluginsDirURL()).path)")
        } else {
            for p in plugins {
                let caps = p.manifest.capabilities.isEmpty ? "none" : p.manifest.capabilities.joined(separator: ",")
                print("\(p.manifest.pluginId) | \(p.manifest.displayName) v\(p.manifest.version) | caps=\(caps) | compat=\(p.signature.compatibilityBadge.rawValue) | sha256=\(p.manifest.sha256.prefix(12))")
            }
        }
        return 0
    }

    private static func cmdPluginProbe(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: [], boolFlags: ["--json"])
        guard let path = parsed.positional.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "plugin probe requires <path-to-bundle-or-dylib>"
            ])
        }
        let result = FXPluginManager.probeInProcess(at: URL(fileURLWithPath: path))
        if parsed.flags.contains("--json") {
            try emitJSON(result)
        } else if result.ok {
            let caps = result.capabilities.isEmpty ? "none" : result.capabilities.joined(separator: ",")
            print("Plugin OK: \(result.pluginId) (\(result.displayName) v\(result.version) by \(result.vendor))")
            print("  Interfaces: \(result.interfaces.joined(separator: ", "))")
            print("  Capabilities: \(caps)")
            print("  Required host features: 0x\(String(result.requiredHostFeatures, radix: 16))")
            print("  Compatibility: \(result.compatibilityBadge.rawValue)")
            print("  SHA-256: \(result.sha256)")
        } else {
            print("Plugin probe FAILED: \(result.error ?? "unknown error")")
        }
        return result.ok ? 0 : 1
    }

    private static func cmdPluginInstall(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--plugins-dir"], boolFlags: ["--trust-quarantine", "--json"])
        guard let path = parsed.positional.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "plugin install requires <path-to-bundle-or-dylib>"
            ])
        }
        let sourceURL = URL(fileURLWithPath: path)
        let dir = parsed.options["--plugins-dir"].map { URL(fileURLWithPath: $0, isDirectory: true) }
        let trustQ = parsed.flags.contains("--trust-quarantine")

        let selfCLI = URL(fileURLWithPath: CommandLine.arguments[0]).standardizedFileURL
        let probe: FXPluginProbeResult?
        if FileManager.default.isExecutableFile(atPath: selfCLI.path) && !FXPluginManager.hasQuarantineAttribute(at: sourceURL) {
            probe = FXPluginManager.probeSubprocess(at: sourceURL, cliExecutable: selfCLI)
        } else {
            probe = nil
        }

        let installed = try FXPluginManager.installPlugin(
            from: sourceURL,
            pluginsDir: dir,
            trustQuarantine: trustQ,
            probeResult: probe
        )
        if parsed.flags.contains("--json") {
            try emitJSON(installed)
        } else {
            print("Installed plugin: \(installed.manifest.pluginId) -> \(installed.bundlePath)")
            print("  Compatibility: \(installed.signature.compatibilityBadge.rawValue)")
            print("  SHA-256: \(installed.manifest.sha256)")
        }
        return 0
    }

    private static func cmdPluginRemove(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--plugins-dir"], boolFlags: ["--json"])
        guard let id = parsed.positional.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "plugin remove requires <plugin-id>"
            ])
        }
        let dir = parsed.options["--plugins-dir"].map { URL(fileURLWithPath: $0, isDirectory: true) }
        try FXPluginManager.removePlugin(id: id, pluginsDir: dir)
        if parsed.flags.contains("--json") {
            struct RemoveOut: Encodable {
                let ok: Bool
                let removed: String
            }
            try emitJSON(RemoveOut(ok: true, removed: id))
        } else {
            print("Removed plugin: \(id)")
        }
        return 0
    }

    private static func cmdFXStatus(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--app", "--config", "--plugins-dir"], boolFlags: ["--json"])
        let cfgURL = parsed.options["--config"].map { URL(fileURLWithPath: $0) }
        let pluginsDir = parsed.options["--plugins-dir"].map { URL(fileURLWithPath: $0, isDirectory: true) }
        let cfg = try FXPluginManager.loadFXConfig(configURL: cfgURL)
        let resolved = FXPluginManager.resolveConfig(cfg, forApp: parsed.options["--app"])
        let plugins = FXPluginManager.listInstalledPlugins(pluginsDir: pluginsDir)

        if parsed.flags.contains("--json") {
            struct FXStatusOut: Encodable {
                let configPath: String
                let config: FXConfig
                let resolved: FXResolvedConfig
                let installedPlugins: [FXInstalledPlugin]
            }
            try emitJSON(FXStatusOut(
                configPath: (cfgURL ?? FXPluginManager.fxConfigURL()).path,
                config: cfg,
                resolved: resolved,
                installedPlugins: plugins
            ))
        } else {
            print("MetalFX Config: \((cfgURL ?? FXPluginManager.fxConfigURL()).path)")
            if let app = parsed.options["--app"] {
                print("Resolved for app '\(app)' (override=\(resolved.matchedAppOverride)):")
            } else {
                print("Global defaults:")
            }
            print("  Upscaler: \(resolved.upscaler.displayName) (\(resolved.upscaler.rawValue))")
            print("  Frame Generation: \(resolved.framegen.displayName) (\(resolved.framegen.rawValue))")
            print("  Selected Plugin: \(resolved.pluginId ?? "none")")
            print("  Per-App Overrides: \(cfg.appOverrides.count) | Installed Plugins: \(plugins.count)")
        }
        return 0
    }

    private static func cmdFXSet(_ args: [String]) throws -> Int32 {
        let parsed = try parse(
            args,
            valueFlags: ["--upscaler", "--framegen", "--plugin", "--app", "--clear-app", "--config"],
            boolFlags: ["--json"]
        )
        let cfgURL = parsed.options["--config"].map { URL(fileURLWithPath: $0) }
        var cfg = try FXPluginManager.loadFXConfig(configURL: cfgURL)

        if let clearApp = parsed.options["--clear-app"], !clearApp.isEmpty {
            cfg.appOverrides.removeValue(forKey: clearApp)
        } else {
            let upscaler: FXUpscalerBackend?
            if let rawU = parsed.options["--upscaler"] {
                guard let u = FXUpscalerBackend(rawValue: rawU.lowercased()) else {
                    throw NSError(domain: "garnetctl", code: 2, userInfo: [
                        NSLocalizedDescriptionKey: "Invalid --upscaler '\(rawU)' (expected auto, fsr3, apple, or off)"
                    ])
                }
                upscaler = u
            } else {
                upscaler = nil
            }

            let framegen: FXFrameGenBackend?
            if let rawF = parsed.options["--framegen"] {
                guard let f = FXFrameGenBackend(rawValue: rawF.lowercased()) else {
                    throw NSError(domain: "garnetctl", code: 2, userInfo: [
                        NSLocalizedDescriptionKey: "Invalid --framegen '\(rawF)' (expected auto, fsr3, mlfg, plugin, or off)"
                    ])
                }
                framegen = f
            } else {
                framegen = nil
            }

            let pluginId = parsed.options["--plugin"]
            if let pid = pluginId, !pid.isEmpty, !FXPluginManager.isValidPluginID(pid) {
                throw FXPluginError.invalidPluginId(pid)
            }

            if let app = parsed.options["--app"], !app.isEmpty {
                var ov = cfg.appOverrides[app] ?? FXAppOverride()
                if let u = upscaler { ov.upscaler = u }
                if let f = framegen { ov.framegen = f }
                if let pid = pluginId { ov.pluginId = pid.isEmpty ? nil : pid }
                cfg.appOverrides[app] = ov
            } else {
                if let u = upscaler { cfg.upscaler = u }
                if let f = framegen { cfg.framegen = f }
                if let pid = pluginId { cfg.pluginId = pid.isEmpty ? nil : pid }
            }
        }

        try FXPluginManager.saveFXConfig(cfg, configURL: cfgURL)
        if parsed.flags.contains("--json") {
            try emitJSON(cfg)
        } else {
            print("Saved MetalFX config: upscaler=\(cfg.upscaler.rawValue), framegen=\(cfg.framegen.rawValue), plugin=\(cfg.pluginId ?? "none"), appOverrides=\(cfg.appOverrides.count)")
        }
        return 0
    }
}
