import Foundation
#if canImport(GarnetCore)
import GarnetCore
#endif

extension GarnetCLI {
    static func cmdOpenGL(_ args: [String]) throws -> Int32 {
        guard let sub = args.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "opengl requires a subcommand: status | enable | disable | apply-session-env | global-lwjgl | mode | allow | deny | minecraft-args | test"
            ])
        }
        let rest = Array(args.dropFirst())
        switch sub {
        case "status":
            return try cmdOpenGLStatus(rest)
        case "enable":
            return try cmdOpenGLEnable(rest)
        case "disable":
            return try cmdOpenGLDisable(rest)
        case "apply-session-env":
            return try cmdOpenGLApplySessionEnv(rest)
        case "global-lwjgl":
            return try cmdOpenGLGlobalLWJGL(rest)
        case "mode":
            return try cmdOpenGLMode(rest)
        case "allow":
            return try cmdOpenGLAllow(rest)
        case "deny":
            return try cmdOpenGLDeny(rest)
        case "minecraft-args":
            return try cmdOpenGLMinecraftArgs(rest)
        case "test":
            return try cmdOpenGLTest(rest)
        default:
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Unknown opengl subcommand '\(sub)'"
            ])
        }
    }

    private static func parseOpenGLDenylistScope(_ raw: String?) throws -> OpenGLDenylistScope? {
        guard let raw, !raw.isEmpty else { return nil }
        guard let scope = OpenGLDenylistScope(rawValue: raw) else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Invalid --scope '\(raw)' (expected system, user, or merged)"
            ])
        }
        return scope
    }

    private static func cmdOpenGLStatus(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--sysroot"], boolFlags: ["--json"])
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let st = OpenGLRoutingManager.collectStatus(env: env)
        if parsed.flags.contains("--json") {
            try emitJSON(st)
        } else {
            print("OpenGL 4.6 Zink Runtime: \(st.enabled ? "enabled" : "disabled") (mode: \(st.routingMode.rawValue), LaunchAgent: \(st.launchAgentInstalled ? "installed" : "not installed"))")
            print("Global LWJGL 3 Auto-Routing (JAVA_TOOL_OPTIONS): \(st.globalLWJGLEnabled ? "on" : "off")")
            print("Zink GL Bundle (GarnetZinkGLDriver.bundle): \(st.zinkBundleInstalled ? "installed" : "missing")")
            print("Native Runtime Dylibs: EGL=\(st.eglInstalled ? "ok" : "missing"), GalliumZink=\(st.galliumInstalled ? "ok" : "missing"), GLESv2=\(st.glesv2Installed ? "ok" : "missing"), GLzink=\(st.glZinkShimInstalled ? "ok" : "missing"), GLFW=\(st.glfwInstalled ? "ok" : "missing")")
            print("Self-Test Binary: \(st.selfTestBinaryInstalled ? "installed" : "missing") | Win64 WGL Zink: \(st.win64WGLInstalled ? "installed" : "missing") (manifestValid=\(st.win64ManifestValid))")
            print("Session Env: GARNET_GL_ZINK=\(st.sessionEnv.garnetGLZink ?? "unset"), LWJGL_ACTIVE=\(st.sessionEnv.hasGarnetLWJGLTokens)")
            print("OpenGL Allowlist Entries: \(st.whitelistEntries.count) | OpenGL Denylist Entries: \(st.denylistEntries.count)")
        }
        return 0
    }

    private static func cmdOpenGLEnable(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--sysroot"], boolFlags: ["--json"])
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let res = try OpenGLRoutingManager.enable(env: env)
        if parsed.flags.contains("--json") {
            try emitJSON(res)
        } else {
            print(res.message)
            print("  LaunchAgent: \(res.launchAgentPath)")
        }
        return 0
    }

    private static func cmdOpenGLDisable(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--sysroot"], boolFlags: ["--json"])
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let res = try OpenGLRoutingManager.disable(env: env)
        if parsed.flags.contains("--json") {
            try emitJSON(res)
        } else {
            print(res.message)
        }
        return 0
    }

    private static func cmdOpenGLApplySessionEnv(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--sysroot"], boolFlags: ["--json"])
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let res = OpenGLRoutingManager.applySessionEnv(env: env)
        if parsed.flags.contains("--json") {
            try emitJSON(res)
        } else {
            print(res.message)
        }
        return 0
    }

    private static func cmdOpenGLGlobalLWJGL(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--sysroot"], boolFlags: ["--json"])
        guard let mode = parsed.positional.first?.lowercased(), mode == "on" || mode == "off" else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "opengl global-lwjgl requires <on|off>"
            ])
        }
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let res = try OpenGLRoutingManager.setGlobalLWJGL(enabled: mode == "on", env: env)
        if parsed.flags.contains("--json") {
            try emitJSON(res)
        } else {
            print(res.message)
        }
        return 0
    }

    private static func cmdOpenGLMode(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--scope", "--sysroot"], boolFlags: ["--json"])
        guard let raw = parsed.positional.first?.lowercased(),
              let mode = OpenGLRoutingMode(rawValue: raw) else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "opengl mode requires <whitelist|denylist>"
            ])
        }
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let scope = try parseOpenGLDenylistScope(parsed.options["--scope"])
        let cfg = try OpenGLRoutingManager.setRoutingMode(mode, scope: scope, env: env)
        if parsed.flags.contains("--json") {
            try emitJSON(cfg)
        } else {
            print("OpenGL 4.6 Zink routing mode set to \(cfg.mode.rawValue).")
        }
        return 0
    }

    private static func cmdOpenGLAllow(_ args: [String]) throws -> Int32 {
        guard let action = args.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "opengl allow requires subcommand: add | remove | list"
            ])
        }
        let parsed = try parse(Array(args.dropFirst()), valueFlags: ["--scope", "--sysroot"], boolFlags: ["--json"])
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let scope = try parseOpenGLDenylistScope(parsed.options["--scope"])

        switch action {
        case "list":
            let entries = try OpenGLRoutingManager.loadWhitelist(scope: scope ?? .merged, includeBuiltIn: true, env: env)
            if parsed.flags.contains("--json") {
                try emitJSON(entries)
            } else if entries.isEmpty {
                print("No apps in Garnet OpenGL 4.6 Zink allowlist.")
            } else {
                for item in entries {
                    let origin = (item.addedAt == "built-in") ? " [built-in]" : ""
                    print("\(item.displayLabel)\(origin) | bundleId=\(item.bundleId) | basename=\(item.basename) | executablePath=\(item.executablePath)")
                }
            }
            return 0
        case "add":
            guard let target = parsed.positional.first else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [
                    NSLocalizedDescriptionKey: "opengl allow add requires <bundle-id-or-app-path>"
                ])
            }
            let res = try OpenGLRoutingManager.addWhitelistTarget(target, scope: scope, env: env)
            if parsed.flags.contains("--json") {
                struct AddOut: Encodable {
                    let entry: OpenGLDenylistEntry
                    let entries: [OpenGLDenylistEntry]
                }
                try emitJSON(AddOut(entry: res.entry, entries: res.entries))
            } else {
                print("Added to OpenGL 4.6 Zink allowlist: \(res.entry.displayLabel)")
            }
            return 0
        case "remove":
            guard let target = parsed.positional.first else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [
                    NSLocalizedDescriptionKey: "opengl allow remove requires <bundle-id-or-app-path>"
                ])
            }
            let res = try OpenGLRoutingManager.removeWhitelistTarget(target, scope: scope, env: env)
            if parsed.flags.contains("--json") {
                struct RemoveOut: Encodable {
                    let removed: Int
                    let entries: [OpenGLDenylistEntry]
                }
                try emitJSON(RemoveOut(removed: res.removed, entries: res.entries))
            } else {
                print("Removed \(res.removed) matching OpenGL allowlist entry(ies) for \(target).")
            }
            return 0
        default:
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Unknown opengl allow subcommand '\(action)' (expected add, remove, or list)"
            ])
        }
    }

    private static func cmdOpenGLDeny(_ args: [String]) throws -> Int32 {
        guard let action = args.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "opengl deny requires subcommand: add | remove | list"
            ])
        }
        let parsed = try parse(Array(args.dropFirst()), valueFlags: ["--scope", "--sysroot"], boolFlags: ["--json"])
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let scope = try parseOpenGLDenylistScope(parsed.options["--scope"])

        switch action {
        case "list":
            let entries = try OpenGLRoutingManager.loadDenylist(scope: scope ?? .merged, env: env)
            if parsed.flags.contains("--json") {
                try emitJSON(entries)
            } else if entries.isEmpty {
                print("No apps in Garnet OpenGL fallback denylist.")
            } else {
                for item in entries {
                    print("\(item.displayLabel) | bundleId=\(item.bundleId) | basename=\(item.basename) | executablePath=\(item.executablePath)")
                }
            }
            return 0
        case "add":
            guard let target = parsed.positional.first else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [
                    NSLocalizedDescriptionKey: "opengl deny add requires <bundle-id-or-app-path>"
                ])
            }
            let res = try OpenGLRoutingManager.addDenylistTarget(target, scope: scope, env: env)
            if parsed.flags.contains("--json") {
                struct AddOut: Encodable {
                    let entry: OpenGLDenylistEntry
                    let entries: [OpenGLDenylistEntry]
                }
                try emitJSON(AddOut(entry: res.entry, entries: res.entries))
            } else {
                print("Added to OpenGL fallback denylist: \(res.entry.displayLabel) (falls back to Apple OpenGL 4.1)")
            }
            return 0
        case "remove":
            guard let target = parsed.positional.first else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [
                    NSLocalizedDescriptionKey: "opengl deny remove requires <bundle-id-or-app-path>"
                ])
            }
            let res = try OpenGLRoutingManager.removeDenylistTarget(target, scope: scope, env: env)
            if parsed.flags.contains("--json") {
                struct RemoveOut: Encodable {
                    let removed: Int
                    let entries: [OpenGLDenylistEntry]
                }
                try emitJSON(RemoveOut(removed: res.removed, entries: res.entries))
            } else {
                print("Removed \(res.removed) matching OpenGL denylist entry(ies) for \(target).")
            }
            return 0
        default:
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Unknown opengl deny subcommand '\(action)' (expected add, remove, or list)"
            ])
        }
    }

    private static func cmdOpenGLMinecraftArgs(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: [], boolFlags: ["--json"])
        if parsed.flags.contains("--json") {
            struct ArgsOut: Encodable {
                let args: [String]
                let combined: String
            }
            try emitJSON(ArgsOut(
                args: OpenGLRoutingManager.minecraftArgsList(),
                combined: OpenGLRoutingManager.minecraftArgs()
            ))
        } else {
            print(OpenGLRoutingManager.minecraftArgs())
        }
        return 0
    }

    private static func cmdOpenGLTest(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--sysroot"], boolFlags: ["--onscreen", "--json"])
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let res = OpenGLRoutingManager.runSelfTest(onscreen: parsed.flags.contains("--onscreen"), env: env)
        if parsed.flags.contains("--json") {
            try emitJSON(res)
        } else {
            print(res.summary)
            if let v = res.glVersion { print("  GL_VERSION: \(v)") }
            if let r = res.glRenderer { print("  GL_RENDERER: \(r)") }
            if let vn = res.glVendor { print("  GL_VENDOR: \(vn)") }
            print("  Compute Shader: \(res.computePassed ? "PASS" : "FAIL") | SSBO Readback: \(res.ssboPassed ? "PASS" : "FAIL")")
            if !res.passed && !res.stderr.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
                fputs(res.stderr, stderr)
            }
        }
        return res.passed ? 0 : 1
    }
}
