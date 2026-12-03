import Foundation
#if canImport(GarnetCore)
import GarnetCore
#endif

extension GarnetCLI {
    static func cmdVulkan(_ args: [String]) throws -> Int32 {
        guard let sub = args.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "vulkan requires a subcommand: status | enable | disable | apply-session-env | wsi-mode | deny | scan | steam | bottle"
            ])
        }
        let rest = Array(args.dropFirst())
        switch sub {
        case "status":
            return try cmdVulkanStatus(rest)
        case "enable":
            return try cmdVulkanEnable(rest)
        case "disable":
            return try cmdVulkanDisable(rest)
        case "apply-session-env":
            return try cmdVulkanApplySessionEnv(rest)
        case "wsi-mode":
            return try cmdVulkanWSIMode(rest)
        case "deny":
            return try cmdVulkanDeny(rest)
        case "scan":
            return try cmdVulkanScan(rest)
        case "steam":
            return try cmdVulkanSteam(rest)
        case "bottle":
            return try cmdVulkanBottle(rest)
        default:
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Unknown vulkan subcommand '\(sub)'"
            ])
        }
    }

    private static func parseWSIMode(_ raw: String) throws -> VulkanWSIPresentMode {
        guard let mode = VulkanWSIPresentMode(rawValue: raw) else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Invalid WSI mode '\(raw)' (expected auto, metal, iosurface, or vram-shadow)"
            ])
        }
        return mode
    }

    private static func parseDenylistScope(_ raw: String?) throws -> VulkanDenylistScope? {
        guard let raw, !raw.isEmpty else { return nil }
        guard let scope = VulkanDenylistScope(rawValue: raw) else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Invalid --scope '\(raw)' (expected system, user, or merged)"
            ])
        }
        return scope
    }

    private static func cmdVulkanStatus(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--sysroot"], boolFlags: ["--json"])
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let st = VulkanRoutingManager.collectStatus(env: env)
        if parsed.flags.contains("--json") {
            try emitJSON(st)
        } else {
            print("Global Native Vulkan Routing: \(st.globalRoutingEnabled ? "enabled" : "disabled") (LaunchAgent: \(st.launchAgentInstalled ? "installed" : "not installed"))")
            let wsiLabel = st.wsiPresentMode.isExperimental ? "\(st.wsiPresentMode.rawValue) [EXPERIMENTAL]" : st.wsiPresentMode.rawValue
            print("WSI Present Mode: \(wsiLabel)")
            print("ICD Manifest: \(st.icdManifestInstalled ? "installed" : "missing") (valid=\(st.icdManifestValid), api=\(st.icdManifestAPIVersion ?? "unknown"))")
            print("Khronos Loader: \(st.loaderInstalled ? "installed" : "missing") | MoltenVK Bridge: \(st.mvkBridgeInstalled ? "installed" : "missing")")
            print("/usr/local Garnet Symlinks: icd=\(st.usrLocalICDSymlinkOwned ? "owned" : "none/foreign"), libvulkan=\(st.usrLocalLoaderSymlinkOwned ? "owned" : "none/foreign")")
            print("Session Env: VK_DRIVER_FILES=\(st.sessionEnv.vkDriverFiles ?? "unset"), VK_ICD_FILENAMES=\(st.sessionEnv.vkIcdFilenames ?? "unset"), LIBVULKAN_PATH=\(st.sessionEnv.libVulkanPath ?? "unset"), GARNET_WSI_PRESENT_MODE=\(st.sessionEnv.wsiPresentMode ?? "unset")")
            print("Vulkan Denylist Entries: \(st.denylistEntries.count) | Wine/CrossOver Bottles: \(st.bottles.count)")
            if let advisory = st.steamRestartAdvisory {
                print("Advisory: \(advisory)")
            }
        }
        return 0
    }

    private static func cmdVulkanEnable(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--wsi-mode", "--sysroot"], boolFlags: ["--json"])
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let mode = try parsed.options["--wsi-mode"].map(parseWSIMode)
        let res = try VulkanRoutingManager.enableGlobalRouting(env: env, wsiMode: mode)
        if parsed.flags.contains("--json") {
            try emitJSON(res)
        } else {
            print(res.message)
            print("  LaunchAgent: \(res.launchAgentPath)")
            if let advisory = res.steamRestartAdvisory {
                print("  Advisory: \(advisory)")
            }
        }
        return 0
    }

    private static func cmdVulkanDisable(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--sysroot"], boolFlags: ["--json"])
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let res = try VulkanRoutingManager.disableGlobalRouting(env: env)
        if parsed.flags.contains("--json") {
            try emitJSON(res)
        } else {
            print(res.message)
            if let advisory = res.steamRestartAdvisory {
                print("  Advisory: \(advisory)")
            }
        }
        return 0
    }

    private static func cmdVulkanApplySessionEnv(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--sysroot"], boolFlags: ["--json"])
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let res = VulkanRoutingManager.applySessionEnv(env: env)
        if parsed.flags.contains("--json") {
            try emitJSON(res)
        } else {
            print(res.message)
        }
        return 0
    }

    private static func cmdVulkanWSIMode(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--sysroot"], boolFlags: ["--json"])
        guard let rawMode = parsed.positional.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "vulkan wsi-mode requires <auto|metal|iosurface|vram-shadow>"
            ])
        }
        let mode = try parseWSIMode(rawMode)
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let res = try VulkanRoutingManager.setWSIPresentMode(mode, env: env)
        if parsed.flags.contains("--json") {
            try emitJSON(res)
        } else {
            print(res.message)
            if let advisory = res.steamRestartAdvisory {
                print("  Advisory: \(advisory)")
            }
        }
        return 0
    }

    private static func cmdVulkanDeny(_ args: [String]) throws -> Int32 {
        guard let action = args.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "vulkan deny requires subcommand: add | remove | list"
            ])
        }
        let parsed = try parse(Array(args.dropFirst()), valueFlags: ["--scope", "--sysroot"], boolFlags: ["--json"])
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let scope = try parseDenylistScope(parsed.options["--scope"])

        switch action {
        case "list":
            let entries = try VulkanRoutingManager.loadDenylist(scope: scope ?? .merged, env: env)
            if parsed.flags.contains("--json") {
                try emitJSON(entries)
            } else if entries.isEmpty {
                print("No apps in Garnet Vulkan denylist.")
            } else {
                for item in entries {
                    print("\(item.displayLabel) | bundleId=\(item.bundleId) | basename=\(item.basename) | executablePath=\(item.executablePath)")
                }
            }
            return 0
        case "add":
            guard let target = parsed.positional.first else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [
                    NSLocalizedDescriptionKey: "vulkan deny add requires <bundle-id-or-app-path>"
                ])
            }
            let res = try VulkanRoutingManager.addDenylistTarget(target, scope: scope, env: env)
            if parsed.flags.contains("--json") {
                struct AddOut: Encodable {
                    let entry: VulkanDenylistEntry
                    let entries: [VulkanDenylistEntry]
                }
                try emitJSON(AddOut(entry: res.entry, entries: res.entries))
            } else {
                print("Added to Vulkan denylist: \(res.entry.displayLabel) (opt-out to bundled MoltenVK)")
            }
            return 0
        case "remove":
            guard let target = parsed.positional.first else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [
                    NSLocalizedDescriptionKey: "vulkan deny remove requires <bundle-id-or-app-path>"
                ])
            }
            let res = try VulkanRoutingManager.removeDenylistTarget(target, scope: scope, env: env)
            if parsed.flags.contains("--json") {
                struct RemoveOut: Encodable {
                    let removed: Int
                    let entries: [VulkanDenylistEntry]
                }
                try emitJSON(RemoveOut(removed: res.removed, entries: res.entries))
            } else {
                print("Removed \(res.removed) matching Vulkan denylist entry(ies) for \(target).")
            }
            return 0
        default:
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Unknown vulkan deny subcommand '\(action)' (expected add, remove, or list)"
            ])
        }
    }

    private static func cmdVulkanScan(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--sysroot"], boolFlags: ["--json"])
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let report = VulkanRoutingManager.scanInstalledApps(env: env)
        if parsed.flags.contains("--json") {
            try emitJSON(report)
        } else {
            print("Read-only Vulkan app scan: \(report.apps.count) app(s), \(report.bottles.count) bottle(s), \(report.steamLibraryPaths.count) Steam library(ies)")
            for app in report.apps {
                let denyTag = app.isDenylisted ? " [OPTED OUT]" : ""
                print("  [\(app.category.displayName)]\(denyTag) \(app.name) (\(app.source))")
                print("    Path: \(app.appPath)")
                print("    Routing: \(app.routingSummary)")
            }
            for bottle in report.bottles {
                let state = bottle.enabled ? "enabled (\(bottle.activeStrategy?.rawValue ?? "?"))" : "default (recommended \(bottle.recommendedStrategy.rawValue))"
                print("  [Cat 3 Bottle] \(bottle.name) (\(bottle.engine.rawValue)) — \(state)")
            }
        }
        return 0
    }

    private static func cmdVulkanSteam(_ args: [String]) throws -> Int32 {
        guard let action = args.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "vulkan steam requires subcommand: override | clear"
            ])
        }
        let parsed = try parse(Array(args.dropFirst()), valueFlags: ["--vdf", "--wsi-mode", "--sysroot"], boolFlags: ["--json"])
        guard let appId = parsed.positional.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "vulkan steam \(action) requires <appid>"
            ])
        }
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let vdfURL: URL
        if let explicitVDF = parsed.options["--vdf"], !explicitVDF.isEmpty {
            vdfURL = URL(fileURLWithPath: explicitVDF).standardizedFileURL
        } else if let discovered = VulkanRoutingManager.discoverSteamLocalConfigFiles(env: env).first {
            vdfURL = discovered
        } else {
            throw VulkanRoutingError.notFound("No Steam localconfig.vdf found; pass --vdf <path>")
        }

        let isOverride: Bool
        switch action {
        case "override": isOverride = true
        case "clear": isOverride = false
        default:
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Unknown vulkan steam subcommand '\(action)' (expected override or clear)"
            ])
        }

        let mode = try parsed.options["--wsi-mode"].map(parseWSIMode)
        let res = try VulkanRoutingManager.updateSteamLocalConfig(
            vdfURL: vdfURL,
            appId: appId,
            overrideEnabled: isOverride,
            wsiMode: mode,
            env: env
        )
        if parsed.flags.contains("--json") {
            try emitJSON(res)
        } else {
            print("Steam AppID \(res.appId) (\(res.action)): \(res.changed ? "updated" : "unchanged")")
            print("  VDF: \(res.vdfPath)")
            if let bak = res.backupPath {
                print("  Backup: \(bak)")
            }
            print("  LaunchOptions: \(res.updatedLaunchOptions.isEmpty ? "(empty)" : res.updatedLaunchOptions)")
        }
        return 0
    }

    private static func cmdVulkanBottle(_ args: [String]) throws -> Int32 {
        guard let action = args.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "vulkan bottle requires subcommand: list | enable | undo | run"
            ])
        }
        let tail = Array(args.dropFirst())
        // Split optional `-- <cmd args...>` for `bottle run`
        var cliPart = tail
        var passthroughArgs: [String] = []
        if let sepIdx = tail.firstIndex(of: "--") {
            cliPart = Array(tail[..<sepIdx])
            passthroughArgs = Array(tail[(sepIdx + 1)...])
        }

        let parsed = try parse(cliPart, valueFlags: ["--crossover-app", "--sysroot"], boolFlags: ["--json", "--dry-run", "--opengl46"])
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let cxApp = parsed.options["--crossover-app"]

        switch action {
        case "list":
            let bottles = VulkanRoutingManager.discoverBottles(env: env, crossOverAppPath: cxApp)
            if parsed.flags.contains("--json") {
                try emitJSON(bottles)
            } else if bottles.isEmpty {
                print("No CrossOver, Sikarugir, Kegworks, or Whisky bottles found.")
            } else {
                for b in bottles {
                    let glTag = b.opengl46Enabled ? " [OpenGL 4.6]" : ""
                    let state = b.enabled ? "enabled (\(b.activeStrategy?.rawValue ?? "?"))\(glTag)" : "not enabled (recommended \(b.recommendedStrategy.rawValue))"
                    print("\(b.name) [\(b.engine.rawValue)] — \(state)")
                    print("  Path: \(b.bottlePath)")
                    print("  Detail: \(b.detail)")
                }
            }
            return 0

        case "enable":
            guard let name = parsed.positional.first else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [
                    NSLocalizedDescriptionKey: "vulkan bottle enable requires <bottle-name-or-path>"
                ])
            }
            let res = try VulkanRoutingManager.enableBottle(
                nameOrPath: name,
                crossOverAppPath: cxApp,
                enableOpenGL46: parsed.flags.contains("--opengl46"),
                env: env
            )
            if parsed.flags.contains("--json") {
                try emitJSON(res)
            } else {
                print(res.message)
                if let bak = res.backupPath { print("  Backup: \(bak)") }
                if let mirror = res.cxRootMirrorPath { print("  CX_ROOT Mirror: \(mirror)") }
                if res.opengl46Enabled { print("  OpenGL 4.6 (WGL Zink): enabled (opengl32=n,b)") }
            }
            return 0

        case "undo":
            guard let name = parsed.positional.first else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [
                    NSLocalizedDescriptionKey: "vulkan bottle undo requires <bottle-name-or-path>"
                ])
            }
            let res = try VulkanRoutingManager.undoBottle(nameOrPath: name, env: env)
            if parsed.flags.contains("--json") {
                try emitJSON(res)
            } else {
                print(res.message)
            }
            return 0

        case "run":
            guard let name = parsed.positional.first else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [
                    NSLocalizedDescriptionKey: "vulkan bottle run requires <bottle-name-or-path> [-- <args...>]"
                ])
            }
            var extra = Array(parsed.positional.dropFirst())
            extra.append(contentsOf: passthroughArgs)
            let plan = try VulkanRoutingManager.prepareBottleRun(
                nameOrPath: name,
                commandArgs: extra,
                crossOverAppPath: cxApp,
                env: env
            )
            if parsed.flags.contains("--dry-run") {
                if parsed.flags.contains("--json") {
                    try emitJSON(plan)
                } else {
                    let envLine = plan.environment.keys.sorted().map { "\($0)=\(plan.environment[$0] ?? "")" }.joined(separator: " ")
                    print("Dry-run bottle (\(plan.strategy.rawValue)): \(plan.executablePath) \(plan.arguments.joined(separator: " "))")
                    print("  Environment: \(envLine)")
                }
                return 0
            }
            let res = env.runner.run(plan.executablePath, arguments: plan.arguments, environment: plan.environment)
            if !res.stdout.isEmpty { print(res.stdout, terminator: "") }
            if !res.stderr.isEmpty { fputs(res.stderr, stderr) }
            return res.exitCode

        default:
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Unknown vulkan bottle subcommand '\(action)' (expected list, enable, undo, or run)"
            ])
        }
    }
}
