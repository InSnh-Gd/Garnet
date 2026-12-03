// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import Foundation
#if canImport(GarnetCore)
import GarnetCore
#endif

extension GarnetCLI {
    static func cmdCache(_ args: [String]) throws -> Int32 {
        guard let sub = args.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "cache requires a subcommand: status | prune | clear | janitor"
            ])
        }
        if sub == "-h" || sub == "--help" || sub == "help" {
            printCacheUsage()
            return 0
        }
        let rest = Array(args.dropFirst())
        switch sub {
        case "status":
            return try cmdCacheStatus(rest)
        case "prune":
            return try cmdCachePrune(rest)
        case "clear":
            return try cmdCacheClear(rest)
        case "janitor":
            return try cmdCacheJanitor(rest)
        default:
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Unknown cache subcommand '\(sub)' (expected status, prune, clear, or janitor)"
            ])
        }
    }

    private static func printCacheUsage() {
        print("""
        Usage: garnetctl cache <subcommand> [options]
          cache status [--root <dir>] [--budget-mib <N>] [--ttl-days <N>] [--json]
          cache prune [--dry-run] [--background] [--budget-mib <N>] [--ttl-days <N>] [--root <dir>] [--json]
          cache clear --yes [--root <dir>] [--json]
          cache janitor <status|install|uninstall> [--cli-path <path>] [--json]
        """)
    }

    private static func parsePositiveBudgetBytes(_ raw: String?) throws -> UInt64 {
        guard let raw, !raw.isEmpty else {
            return CacheJanitor.defaultBudgetBytes
        }
        guard let mib = UInt64(raw), mib > 0 else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Invalid --budget-mib '\(raw)' (expected positive integer)"
            ])
        }
        let (bytes, overflow) = mib.multipliedReportingOverflow(by: 1024 * 1024)
        guard !overflow else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "--budget-mib value overflows 64-bit byte count"
            ])
        }
        return bytes
    }

    private static func parseTTLDays(_ raw: String?) throws -> Int {
        guard let raw, !raw.isEmpty else {
            return CacheJanitor.defaultTTLDays
        }
        guard let days = Int(raw), days >= 0 else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Invalid --ttl-days '\(raw)' (expected non-negative integer)"
            ])
        }
        return days
    }

    private static func cmdCacheStatus(_ args: [String]) throws -> Int32 {
        let parsed = try parse(
            args,
            valueFlags: ["--root", "--budget-mib", "--ttl-days", "--sysroot"],
            boolFlags: ["--json"]
        )
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let opts = CacheJanitorOptions(
            customRoot: parsed.options["--root"],
            budgetBytes: try parsePositiveBudgetBytes(parsed.options["--budget-mib"]),
            ttlDays: try parseTTLDays(parsed.options["--ttl-days"])
        )
        let report = try CacheJanitor.collectStatus(options: opts, env: env)
        if parsed.flags.contains("--json") {
            try emitJSON(report)
        } else {
            let totalStr = CacheJanitor.formatByteCount(report.totalBytes)
            let budgetStr = CacheJanitor.formatByteCount(report.effectiveBudgetBytes)
            let reclaimStr = CacheJanitor.formatByteCount(report.reclaimableBytes)
            print("Persistent Shader & Pipeline Cache: \(totalStr) / \(budgetStr) budget (reclaimable: \(reclaimStr), TTL: \(report.ttlDays)d)")
            if let free = report.freeDiskBytes {
                let pressure = report.lowDiskPressure ? " [LOW DISK PRESSURE: N-1 grace disabled]" : ""
                print("Free Disk Space: \(CacheJanitor.formatByteCount(free))\(pressure)")
            }
            for tier in report.tiers {
                let state: String
                if tier.isSymlink {
                    state = "symlink-refused"
                } else if !tier.exists {
                    state = "absent"
                } else {
                    state = "\(CacheJanitor.formatByteCount(tier.totalBytes)) (\(tier.fileCount) files, reclaimable: \(CacheJanitor.formatByteCount(tier.reclaimableBytes)))"
                }
                print("  [\(tier.kind.rawValue)] \(tier.path): \(state)")
            }
            let j = report.janitor
            let jState = j.installed ? (j.loaded ? "installed & loaded" : "installed (not loaded)") : "not installed"
            let intervalStr = j.startIntervalSeconds.map { "\($0)s" } ?? "n/a"
            print("24h Background Janitor (\(j.label)): \(jState) (interval=\(intervalStr), plist=\(j.plistPath))")
        }
        return 0
    }

    private static func cmdCachePrune(_ args: [String]) throws -> Int32 {
        let parsed = try parse(
            args,
            valueFlags: ["--root", "--budget-mib", "--ttl-days", "--sysroot"],
            boolFlags: ["--dry-run", "--background", "--json"]
        )
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let opts = CacheJanitorOptions(
            customRoot: parsed.options["--root"],
            budgetBytes: try parsePositiveBudgetBytes(parsed.options["--budget-mib"]),
            ttlDays: try parseTTLDays(parsed.options["--ttl-days"]),
            dryRun: parsed.flags.contains("--dry-run"),
            background: parsed.flags.contains("--background")
        )
        let report = try CacheJanitor.prune(options: opts, env: env)
        if parsed.flags.contains("--json") {
            try emitJSON(report)
        } else if !opts.background {
            print(report.message)
            for tier in report.tiers where tier.exists {
                if tier.lockBusy {
                    print("  [\(tier.kind.rawValue)] \(tier.path): skipped (lock busy)")
                    continue
                }
                print("  [\(tier.kind.rawValue)] \(tier.path): \(CacheJanitor.formatByteCount(tier.bytesBefore)) -> \(CacheJanitor.formatByteCount(tier.bytesAfter)) (reclaimed \(CacheJanitor.formatByteCount(tier.bytesReclaimed)), xlateDirs=\(tier.prunedXlateDirs), radvDirs=\(tier.prunedRadvDirs), ttl=\(tier.ttlEvictedFiles), lru=\(tier.lruEvictedFiles), activeSkipped=\(tier.skippedActiveFiles))")
            }
        }
        return 0
    }

    private static func cmdCacheClear(_ args: [String]) throws -> Int32 {
        let parsed = try parse(
            args,
            valueFlags: ["--root", "--sysroot"],
            boolFlags: ["--yes", "--json"]
        )
        guard parsed.flags.contains("--yes") else {
            fputs("error: cache clear removes active shader and pipeline caches; pass --yes to confirm\n", stderr)
            return 2
        }
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let opts = CacheJanitorOptions(customRoot: parsed.options["--root"])
        let report = try CacheJanitor.clear(options: opts, env: env)
        if parsed.flags.contains("--json") {
            try emitJSON(report)
        } else {
            print(report.message)
            for tier in report.tiers where tier.existed {
                let status = tier.cleared ? "cleared (\(CacheJanitor.formatByteCount(tier.bytesFreed)) freed)" : "unchanged"
                print("  [\(tier.kind.rawValue)] \(tier.path): \(status)")
            }
        }
        return 0
    }

    private static func cmdCacheJanitor(_ args: [String]) throws -> Int32 {
        guard let sub = args.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "cache janitor requires a subcommand: status | install | uninstall"
            ])
        }
        let rest = Array(args.dropFirst())
        let parsed = try parse(
            rest,
            valueFlags: ["--cli-path", "--sysroot"],
            boolFlags: ["--json"]
        )
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let jsonOut = parsed.flags.contains("--json")

        switch sub {
        case "status":
            let st = CacheJanitor.janitorStatus(env: env)
            if jsonOut {
                try emitJSON(st)
            } else {
                let state = st.installed ? (st.loaded ? "installed & loaded" : "installed (not loaded)") : "not installed"
                print("Cache Janitor LaunchAgent (\(st.label)): \(state)")
                print("  Plist: \(st.plistPath)")
                if let interval = st.startIntervalSeconds {
                    print("  Schedule: every \(interval)s (ProcessType=\(st.processType ?? "unknown"), LowPriorityIO=\(st.lowPriorityIO == true), RunAtLoad=\(st.runAtLoad == true))")
                }
                if !st.programArguments.isEmpty {
                    print("  Command: \(st.programArguments.joined(separator: " "))")
                }
            }
            return 0
        case "install":
            let res = try CacheJanitor.installLaunchAgent(cliPath: parsed.options["--cli-path"], env: env)
            if jsonOut {
                try emitJSON(res)
            } else {
                print(res.message)
                print("  Loaded: \(res.status.loaded ? "yes" : "no")")
            }
            return 0
        case "uninstall":
            let res = try CacheJanitor.uninstallLaunchAgent(env: env)
            if jsonOut {
                try emitJSON(res)
            } else {
                print(res.message)
            }
            return 0
        default:
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Unknown cache janitor subcommand '\(sub)' (expected status, install, or uninstall)"
            ])
        }
    }
}
