import Foundation

public enum PreflightStatus: String, Codable, Equatable, Sendable {
    case ready
    case sipSetupRequired = "sip-setup-required"
    case blocked
}

public enum BARRecommendation: String, Codable, Equatable, Sendable {
    case fullBar = "full-bar"
    case small256M = "256m-small-bar"
}

public struct PreflightCheckItem: Codable, Equatable, Sendable {
    public let name: String
    public let passed: Bool
    public let level: String   // "PASS", "WARN", "ERROR"
    public let detail: String
}

public struct PreflightReport: Codable, Equatable, Sendable {
    public let overallStatus: PreflightStatus
    public let canInstall: Bool
    public let requiresExperimentalNavi48Ack: Bool
    public let macOSProductVersion: String
    public let macOSBuildVersion: String
    public let arch: String
    public let isVM: Bool
    public let detectedGPUs: [PCIGPUInfo]
    public let sip: SIPStatusInfo
    public let amfi: AMFIAnchorStatusInfo
    public let layoutMatch: LayoutMatchResult?
    public let pciBarCompat: PCIBarCompatResult?
    public let barRecommendation: BARRecommendation
    public let barReason: String
    public let biosReminder: String
    public let checks: [PreflightCheckItem]
}

public enum PreflightChecker {
    public static func run(env: HostEnvironment, payloadURL: URL) -> PreflightReport {
        let manifestKV = (try? PayloadVerifier.parseKVFile(at: payloadURL.appendingPathComponent("MANIFEST.txt"))) ?? [:]
        return run(env: env, payloadURL: payloadURL, targetSilicon: manifestKV["TARGET_SILICON"] ?? "", manifestKV: manifestKV)
    }

    static func run(env: HostEnvironment, payloadURL: URL, targetSilicon: String, manifestKV: [String: String]? = nil) -> PreflightReport {
        let manifestKV = manifestKV ?? ((try? PayloadVerifier.parseKVFile(at: payloadURL.appendingPathComponent("MANIFEST.txt"))) ?? [:])
        var checks: [PreflightCheckItem] = []
        var hardFailed = false

        let ver = env.readProductVersion()
        let build = env.readBuildVersion()
        let osOk = HostEnvironment.isMacOS26Version(ver)
        if !osOk { hardFailed = true }
        checks.append(PreflightCheckItem(
            name: "macOS Version",
            passed: osOk,
            level: osOk ? "PASS" : "ERROR",
            detail: osOk ? "macOS \(ver) (\(build))" : "Requires macOS 26.x, found '\(ver)' (\(build))"
        ))

        let arch = env.readArch()
        let archOk = (arch == "x86_64")
        if !archOk { hardFailed = true }
        checks.append(PreflightCheckItem(
            name: "Architecture",
            passed: archOk,
            level: archOk ? "PASS" : "ERROR",
            detail: archOk ? "x86_64" : "Requires x86_64, found '\(arch)'"
        ))

        let isVM = env.readIsVM()
        let vmOk = !isVM
        if !vmOk { hardFailed = true }
        checks.append(PreflightCheckItem(
            name: "Bare Metal",
            passed: vmOk,
            level: vmOk ? "PASS" : "ERROR",
            detail: vmOk ? "Physical x86_64 host (no VMM hypervisor bit)" : "Virtual machine detected (VMM flag set); bare-metal RDNA 4 GPU required"
        ))

        let gpus = env.readPCIGPUs()
        let hasNavi44 = gpus.contains(where: { $0.isNavi44 })
        let hasNavi48RX9070 = gpus.contains(where: { $0.isNavi48RX9070 })
        let hasNavi48R9700 = gpus.contains(where: { $0.isNavi48R9700 })
        let detectedStr = gpus.isEmpty ? "none" : gpus.map { "\($0.model) [\($0.pciIDString)]" }.joined(separator: ", ")

        let gpuOk: Bool
        let gpuLevel: String
        let gpuDetail: String
        var requiresExperimentalNavi48Ack = targetSilicon == "navi48"
        switch targetSilicon {
        case "rdna4":
            if hasNavi48R9700 {
                gpuOk = false
                gpuLevel = "ERROR"
                gpuDetail = "Radeon AI PRO R9700 (1002:7551) is unsupported (\(detectedStr))"
            } else if hasNavi44 && hasNavi48RX9070 {
                gpuOk = false
                gpuLevel = "ERROR"
                gpuDetail = "Mixed Navi 44 and Navi 48 GPUs are unsupported (\(detectedStr))"
            } else if hasNavi48RX9070 {
                gpuOk = true
                gpuLevel = "WARN"
                gpuDetail = "Experimental Navi 48 (\(detectedStr)). Physical testing is pending."
                requiresExperimentalNavi48Ack = true
            } else if hasNavi44 {
                gpuOk = true
                gpuLevel = "PASS"
                gpuDetail = "Navi 44 (\(detectedStr))"
            } else {
                gpuOk = false
                gpuLevel = "ERROR"
                gpuDetail = "No supported GPU found. Requires PCI 1002:7590 or 1002:7550."
            }
        case "navi44":
            if hasNavi44 && !hasNavi48RX9070 && !hasNavi48R9700 {
                gpuOk = true
                gpuLevel = "PASS"
                gpuDetail = "Verified Navi 44 (1002:7590) present (\(detectedStr))"
            } else if hasNavi48RX9070 || hasNavi48R9700 {
                gpuOk = false
                gpuLevel = "ERROR"
                gpuDetail = "Payload target is Navi 44 (1002:7590), but host has Navi 48 GPU (\(detectedStr)); use the Navi 48 package for 1002:7550"
            } else {
                gpuOk = false
                gpuLevel = "ERROR"
                gpuDetail = "No AMD Radeon RX 9060 XT (1002:7590) found (detected: \(detectedStr))"
            }
        case "navi48":
            if hasNavi48R9700 {
                gpuOk = false
                gpuLevel = "ERROR"
                gpuDetail = "Unsupported Radeon AI PRO R9700 (1002:7551) detected (\(detectedStr)); Navi 48 experimental target supports 1002:7550 (RX 9070 XT / RX 9070 / RX 9070 GRE) only"
            } else if hasNavi48RX9070 && !hasNavi44 {
                gpuOk = true
                gpuLevel = "WARN"
                gpuDetail = "EXPERIMENTAL Navi 48 GPU detected (\(detectedStr)); 1002:7550 physical hardware validation is pending — explicit confirmation required before install"
            } else if hasNavi44 {
                gpuOk = false
                gpuLevel = "ERROR"
                gpuDetail = "Payload target is Navi 48 (1002:7550), but host has Navi 44 (1002:7590) GPU (\(detectedStr)); use Garnet Navi 44 package instead"
            } else {
                gpuOk = false
                gpuLevel = "ERROR"
                gpuDetail = "No AMD Radeon RX 9070 XT / RX 9070 / RX 9070 GRE (1002:7550) found (detected: \(detectedStr))"
            }
        default:
            gpuOk = false
            gpuLevel = "ERROR"
            gpuDetail = "Unsupported or missing payload TARGET_SILICON '\(targetSilicon)'"
        }
        if !gpuOk { hardFailed = true }
        checks.append(PreflightCheckItem(
            name: "GPU Hardware",
            passed: gpuOk,
            level: gpuLevel,
            detail: gpuDetail
        ))

        // KC layout verification (always runs even if SIP isn't open yet so user knows before rebooting)
        var layoutResult: LayoutMatchResult?
        let sysKCOk: Bool
        do {
            let res = try MachOKCVerifier.matchVariant(
                variantsDirPayload: payloadURL,
                bootKCPath: env.url(forSystemPath: env.bootKCPath).path,
                systemKCPath: env.url(forSystemPath: env.systemKCPath).path
            )
            layoutResult = res
            sysKCOk = res.matched
            if !res.matched { hardFailed = true }
            checks.append(PreflightCheckItem(
                name: "KernelCollection Layout",
                passed: res.matched,
                level: res.matched ? "PASS" : "ERROR",
                detail: res.summary
            ))
        } catch {
            sysKCOk = false
            hardFailed = true
            checks.append(PreflightCheckItem(
                name: "KernelCollection Layout",
                passed: false,
                level: "ERROR",
                detail: "KC layout inspection failed: \(error)"
            ))
        }

        // IOPCIFamily compatibility + PFM64 check -> Full-BAR (8/16 GiB) vs 256 MiB Small-BAR recommendation
        let bootKCFile = env.url(forSystemPath: env.bootKCPath).path
        let compat = PCIBarCompatCheck.checkBootKC(path: bootKCFile)
        checks.append(PreflightCheckItem(
            name: "IOPCIFamily Full-BAR Compatibility",
            passed: true,
            level: compat.compatible ? "PASS" : "WARN",
            detail: compat.compatible
                ? "Compatible via \(compat.mode.rawValue) (UUID \(compat.iopciFamilyUUID ?? "?"), entry \(compat.entryHdrOffsetHex ?? "?"))"
                : "Not compatible for Full-BAR hook (\(compat.status), UUID \(compat.iopciFamilyUUID ?? "?")); recommend 256 MiB Small-BAR fallback"
        ))

        // Check if current running session has GarnetDriver/PFM64 hints or small-BAR fallback indicator
        let drvIoreg = env.runner.run("/usr/sbin/ioreg", ["-rc", "GarnetDriver", "-d", "2"]).stdout
        let compatIoreg = env.runner.run("/usr/sbin/ioreg", ["-rc", "GarnetPCIBarCompat", "-d", "1"]).stdout
        let pfm64Insufficient = compatIoreg.contains("PFM64Insufficient") || drvIoreg.contains("PFM64Insufficient")

        let barRec: BARRecommendation
        let barReason: String
        if compat.compatible && !pfm64Insufficient {
            barRec = .fullBar
            barReason = "Recommended default: Full-BAR (8/16 GiB; IOPCIFamily verified via \(compat.mode.rawValue)); confirm BIOS Above 4G Decoding & Re-Size BAR are Enabled."
        } else {
            barRec = .small256M
            if pfm64Insufficient {
                barReason = "Fallback to 256 MiB Small-BAR recommended: host bridge 64-bit PFM64 window insufficient for Full-BAR aperture."
            } else {
                barReason = "Fallback to 256 MiB Small-BAR recommended: IOPCIFamily (\(compat.status)) did not match structural/exact-uuid gates."
            }
        }

        // SIP gate (can be resolved by user via OpenCore reboot)
        let sip = env.readSIPStatus()
        checks.append(PreflightCheckItem(
            name: "SIP / AuxKC Policy",
            passed: sip.readyForAuxKC,
            level: sip.readyForAuxKC ? "PASS" : "WARN",
            detail: sip.detail
        ))

        // AMFI / Trust-Anchor readiness (advisory; resolved via OpenCore config + reboot)
        let payloadHasTrustAnchor = manifestKV["TRUST_ANCHOR_ENABLED"] == "1"
        let amfi = env.readAMFIAnchorStatus(bootArgs: sip.bootArgs)
        let amfiReady = payloadHasTrustAnchor ? (amfi.garnetAnchorLoaded || amfi.amfiDisabledByBootArg) : amfi.amfiDisabledByBootArg
        let amfiDetail: String
        if payloadHasTrustAnchor {
            if amfi.garnetAnchorLoaded {
                amfiDetail = "AMFIAnchor active with org.garnet.code-signing loaded (AMFI enabled; amfi=0x80 not required)"
            } else if amfi.amfiDisabledByBootArg {
                amfiDetail = "Fallback amfi=0x80 active; use OpenCore Assistant (AMFIAnchor mode) to re-enable AMFI"
            } else {
                amfiDetail = "Payload supports AMFIAnchor (org.garnet.code-signing), but neither AMFIAnchor nor amfi=0x80 is active; configure OpenCore and reboot"
            }
        } else if amfi.amfiDisabledByBootArg {
            amfiDetail = "Ad-hoc payload with legacy amfi=0x80 active"
        } else {
            amfiDetail = "Ad-hoc payload requires amfi=0x80 in OpenCore boot-args (or rebuild with GARNET_SIGN_CA_DIR for AMFIAnchor)"
        }
        checks.append(PreflightCheckItem(
            name: "AMFI / Trust Anchor",
            passed: amfiReady,
            level: amfiReady ? "PASS" : "WARN",
            detail: amfiDetail
        ))

        let currentBootTokens = Set((sip.bootArgs ?? "").split(whereSeparator: { $0.isWhitespace }).map(String.init))
        let activeKillSwitches = OpenCoreValidator.productionKillSwitches.filter { currentBootTokens.contains($0.token) }
        let bootArgsReady = activeKillSwitches.isEmpty && amfiReady
        let bootArgsDetail: String
        if !activeKillSwitches.isEmpty {
            let names = activeKillSwitches.map(\.token).joined(separator: ", ")
            bootArgsDetail = "Production kill-switch active in current boot-args: \(names)"
        } else if amfiReady {
            bootArgsDetail = "No production kill-switches active; AMFI mode ready (no Garnet boot-args required)"
        } else {
            bootArgsDetail = "No production kill-switches active, but AMFI mode is not configured yet"
        }
        checks.append(PreflightCheckItem(
            name: "Boot-Arg Readiness",
            passed: bootArgsReady,
            level: bootArgsReady ? "PASS" : "WARN",
            detail: bootArgsDetail
        ))

        let overall: PreflightStatus
        if hardFailed || !sysKCOk {
            overall = .blocked
        } else if !sip.readyForAuxKC {
            overall = .sipSetupRequired
        } else {
            overall = .ready
        }

        return PreflightReport(
            overallStatus: overall,
            canInstall: overall == .ready,
            requiresExperimentalNavi48Ack: requiresExperimentalNavi48Ack,
            macOSProductVersion: ver,
            macOSBuildVersion: build,
            arch: arch,
            isVM: isVM,
            detectedGPUs: gpus,
            sip: sip,
            amfi: amfi,
            layoutMatch: layoutResult,
            pciBarCompat: compat,
            barRecommendation: barRec,
            barReason: barReason,
            biosReminder: "Enable 'Above 4G Decoding' and 'Re-Size BAR Support' in motherboard BIOS, and disable CSM.",
            checks: checks
        )
    }
}
