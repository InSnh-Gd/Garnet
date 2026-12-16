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
    public let amfiReady: Bool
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
    public let macOSUpdateWarning: String
    public let checks: [PreflightCheckItem]
}

public enum PreflightChecker {
    public static let macOSUpdateWarning =
        "Before installing any macOS Software Update (including minor/point updates), disable Garnet (garnet=0) or uninstall it first. If you use Full-BAR (ResizeAppleGpuBars=-1), garnet=0 does NOT disable GarnetPCIBarCompat.kext or revert ResizeAppleGpuBars=-1 — switch OpenCore to 256 MiB Small-BAR (--bar small, ResizeAppleGpuBars=0) BEFORE updating (or use GarnetRecover.efi [2] to restore the pre-Garnet baseline), because system updates rebuild the Kernel Collection and can invalidate GarnetAccel's 15-class layout fingerprint and IOPCIFamily UUID until verified."

    public static func run(env: HostEnvironment, payloadURL: URL, installMode: OpenCoreInstallMode = .auxkc) -> PreflightReport {
        let manifestKV = (try? PayloadVerifier.parseKVFile(at: payloadURL.appendingPathComponent("MANIFEST.txt"))) ?? [:]
        return run(env: env, payloadURL: payloadURL, targetSilicon: manifestKV["TARGET_SILICON"] ?? "", manifestKV: manifestKV, installMode: installMode)
    }

    static func run(env: HostEnvironment, payloadURL: URL, targetSilicon: String, manifestKV: [String: String]? = nil, installMode: OpenCoreInstallMode = .auxkc) -> PreflightReport {
        let isBootKC = (installMode == .bootkc)
        let manifestKV = manifestKV ?? ((try? PayloadVerifier.parseKVFile(at: payloadURL.appendingPathComponent("MANIFEST.txt"))) ?? [:])
        var checks: [PreflightCheckItem] = []
        var hardFailed = false

        let ver = env.readProductVersion()
        let build = env.readBuildVersion()
        let osOk = HostEnvironment.isSupportedMacOSVersion(ver)
        if !osOk { hardFailed = true }
        checks.append(PreflightCheckItem(
            name: "macOS Version",
            passed: osOk,
            level: osOk ? "PASS" : "ERROR",
            detail: osOk ? "macOS \(ver) (\(build))" : "Requires macOS 15.x or 26.x, found '\(ver)' (\(build))"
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

        let baselineOpt = (manifestKV["GARNET_OPT_BASELINE"] == "1")
            || (ProcessInfo.processInfo.environment["GARNET_OPT_BASELINE"] == "1")
        if archOk {
            let cpuV3 = env.readX86_64V3Support()
            let cpuOk = cpuV3.supported || baselineOpt
            if !cpuOk { hardFailed = true }
            checks.append(PreflightCheckItem(
                name: "CPU Instruction Set (x86_64_v3)",
                passed: cpuOk,
                level: cpuV3.supported ? "PASS" : (baselineOpt ? "WARN" : "ERROR"),
                detail: cpuV3.supported
                    ? cpuV3.detail
                    : (baselineOpt ? "Baseline mode enabled; bypassing x86_64_v3 gate (\(cpuV3.detail))" : cpuV3.detail)
            ))
        }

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
        let rdna4GPUs = gpus.filter { $0.isRDNA4 }
        let hasNavi44 = gpus.contains(where: { $0.isNavi44 })
        let hasNavi48 = gpus.contains(where: { $0.isNavi48 })
        let hasNavi48Kicker = gpus.contains(where: { $0.isNavi48Kicker })
        let verifiedNavi48GPU = gpus.first(where: { $0.isVerifiedNavi48 })
        let hasExperimentalNavi48 = gpus.contains(where: { $0.isExperimentalNavi48 })
        let detectedStr = gpus.isEmpty ? "none" : gpus.map { "\($0.model) [\($0.pciIDString)]" }.joined(separator: ", ")

        let gpuOk: Bool
        let gpuLevel: String
        let gpuDetail: String
        var requiresExperimentalNavi48Ack = false
        switch targetSilicon {
        case "rdna4":
            if hasNavi48Kicker {
                gpuOk = false
                gpuLevel = "ERROR"
                gpuDetail = "Radeon AI PRO R9600D kicker GPU (1002:7551 rev 0xC8) is unsupported (\(detectedStr))"
            } else if rdna4GPUs.count > 1 {
                gpuOk = false
                gpuLevel = "ERROR"
                gpuDetail = "Multiple RDNA 4 GPUs detected (\(rdna4GPUs.count): \(detectedStr)); Garnet supports only a single RDNA 4 GPU per host — remove or disable the extra RDNA 4 GPU before installing"
            } else if let gpu = verifiedNavi48GPU {
                gpuOk = true
                gpuLevel = "PASS"
                let skuLabel = gpu.verifiedNavi48DisplayName ?? "1002:7550"
                gpuDetail = "Verified Navi 48 \(skuLabel) (\(detectedStr))"
            } else if hasExperimentalNavi48 {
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
                gpuDetail = "No supported GPU found. Requires PCI 1002:7590, 1002:7550, or non-kicker 1002:7551."
            }
        case "navi44":
            if hasNavi48 && !hasNavi44 {
                gpuOk = false
                gpuLevel = "ERROR"
                gpuDetail = "Payload target is Navi 44 (1002:7590), but host has Navi 48 GPU (\(detectedStr)); use the Navi 48 or unified RDNA 4 package"
            } else if rdna4GPUs.count > 1 {
                gpuOk = false
                gpuLevel = "ERROR"
                gpuDetail = "Multiple RDNA 4 GPUs detected (\(rdna4GPUs.count): \(detectedStr)); Garnet supports only a single RDNA 4 GPU per host — remove or disable the extra RDNA 4 GPU before installing"
            } else if hasNavi44 {
                gpuOk = true
                gpuLevel = "PASS"
                gpuDetail = "Verified Navi 44 (1002:7590) present (\(detectedStr))"
            } else {
                gpuOk = false
                gpuLevel = "ERROR"
                gpuDetail = "No Navi 44 GPU (1002:7590) found (detected: \(detectedStr))"
            }
        case "navi48":
            if hasNavi48Kicker {
                gpuOk = false
                gpuLevel = "ERROR"
                gpuDetail = "Unsupported Radeon AI PRO R9600D kicker GPU (1002:7551 rev 0xC8) detected (\(detectedStr)); kicker firmware is not supported"
            } else if rdna4GPUs.count > 1 {
                gpuOk = false
                gpuLevel = "ERROR"
                gpuDetail = "Multiple RDNA 4 GPUs detected (\(rdna4GPUs.count): \(detectedStr)); Garnet supports only a single RDNA 4 GPU per host — remove or disable the extra RDNA 4 GPU before installing"
            } else if let gpu = verifiedNavi48GPU, !hasNavi44 {
                gpuOk = true
                gpuLevel = "PASS"
                let skuLabel = gpu.verifiedNavi48DisplayName ?? "1002:7550"
                gpuDetail = "Verified Navi 48 \(skuLabel) present (\(detectedStr))"
            } else if hasExperimentalNavi48 && !hasNavi44 {
                gpuOk = true
                gpuLevel = "WARN"
                gpuDetail = "EXPERIMENTAL Navi 48 GPU detected (\(detectedStr)); physical hardware validation is pending — explicit confirmation required before install"
                requiresExperimentalNavi48Ack = true
            } else if hasNavi44 {
                gpuOk = false
                gpuLevel = "ERROR"
                gpuDetail = "Payload target is Navi 48 (1002:7550, 1002:7551), but host has Navi 44 (1002:7590) GPU (\(detectedStr)); use Garnet Navi 44 package instead"
            } else {
                gpuOk = false
                gpuLevel = "ERROR"
                gpuDetail = "No AMD Radeon RX 9070 / AI PRO R9700 (1002:7550, non-kicker 1002:7551) found (detected: \(detectedStr))"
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

        // KC layout verification (required for AuxKC; informational/non-blocking for Full SIP BootKC late-bind mode)
        var layoutResult: LayoutMatchResult?
        let sysKCOk: Bool
        do {
            let res = try MachOKCVerifier.matchVariant(
                variantsDirPayload: payloadURL,
                bootKCPath: env.url(forSystemPath: env.bootKCPath).path,
                systemKCPath: env.url(forSystemPath: env.systemKCPath).path
            )
            layoutResult = res
            if isBootKC {
                sysKCOk = true
                checks.append(PreflightCheckItem(
                    name: "KernelCollection Layout",
                    passed: true,
                    level: res.matched ? "PASS" : "INFO",
                    detail: res.matched
                        ? res.summary
                        : "AuxKC variant layout match not required for Full SIP BootKC mode (\(res.summary))"
                ))
            } else {
                sysKCOk = res.matched
                if !res.matched { hardFailed = true }
                checks.append(PreflightCheckItem(
                    name: "KernelCollection Layout",
                    passed: res.matched,
                    level: res.matched ? "PASS" : "ERROR",
                    detail: res.summary
                ))
            }
        } catch {
            if isBootKC {
                sysKCOk = true
                checks.append(PreflightCheckItem(
                    name: "KernelCollection Layout",
                    passed: true,
                    level: "WARN",
                    detail: "AuxKC layout inspection skipped for Full SIP BootKC mode: \(error)"
                ))
            } else {
                sysKCOk = false
                hardFailed = true
                checks.append(PreflightCheckItem(
                    name: "KernelCollection Layout",
                    passed: false,
                    level: "ERROR",
                    detail: "KC layout inspection failed: \(error)"
                ))
            }
        }

        // IOPCIFamily compatibility + PFM64 check -> Full-BAR (8/16/32 GiB) vs 256 MiB Small-BAR recommendation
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

        // Check if current running session recorded GarnetPCIBarCompat bridge PFM64 refusals
        let compatIoreg = env.runner.run("/usr/sbin/ioreg", ["-rc", "GarnetPCIBarCompat", "-d", "1"]).stdout
        let refusedBridges = parseRefusedBridgeCount(from: compatIoreg)
        let pfm64Insufficient = refusedBridges > 0

        let barRec: BARRecommendation
        let barReason: String
        if compat.compatible && !pfm64Insufficient {
            barRec = .fullBar
            barReason = "Recommended default: Full-BAR (8/16/32 GiB; IOPCIFamily verified via \(compat.mode.rawValue)); confirm BIOS Above 4G Decoding & Re-Size BAR are Enabled."
        } else {
            barRec = .small256M
            if pfm64Insufficient {
                barReason = "Fallback to 256 MiB Small-BAR recommended: host bridge 64-bit PFM64 window insufficient for Full-BAR aperture (GarnetPCIBarCompat,RefusedBridgeCount = \(refusedBridges))."
            } else {
                barReason = "Fallback to 256 MiB Small-BAR recommended: IOPCIFamily (\(compat.status)) did not match structural/exact-uuid gates."
            }
        }

        // SIP gate: AuxKC requires both Kext Signing & Filesystem Protections disabled (0x0003);
        // BootKC skips AuxKC but still writes /Library/GPUBundles (SF_RESTRICTED), which requires
        // Filesystem Protections disabled (0x0002 or 0x0003) during install/upgrade/uninstall.
        let sip = env.readSIPStatus()
        let sipPassed = isBootKC ? sip.filesystemProtectionsDisabled : sip.readyForAuxKC
        let sipDetail: String
        if isBootKC {
            sipDetail = sip.filesystemProtectionsDisabled
                ? "Filesystem Protections disabled (\(sip.detail)); /Library/GPUBundles is writable for BootKC install/upgrade, and you may re-lock SIP to 0x00000000 after configuring EFI/OC."
                : "Full SIP protects /Library/GPUBundles (SF_RESTRICTED). Temporarily disable Filesystem Protections (csr-active-config 0x0002 or 0x0003) before installing, upgrading, or uninstalling GarnetMetal.bundle, then re-lock SIP to 0x00000000 for daily BootKC use (\(sip.detail))."
        } else {
            sipDetail = sip.detail
        }
        checks.append(PreflightCheckItem(
            name: "SIP / AuxKC Policy",
            passed: sipPassed,
            level: sipPassed ? "PASS" : "WARN",
            detail: sipDetail
        ))

        // AMFI / Trust-Anchor readiness (advisory; resolved via OpenCore config + reboot)
        let payloadHasTrustAnchor = manifestKV["TRUST_ANCHOR_ENABLED"] == "1"
        let amfi = env.readAMFIAnchorStatus(bootArgs: sip.bootArgs)
        let amfiReady = payloadHasTrustAnchor ? (amfi.garnetAnchorLoaded || amfi.amfiDisabledByBootArg) : amfi.amfiDisabledByBootArg
        let amfiDetail: String
        if payloadHasTrustAnchor {
            if amfi.garnetAnchorLoaded && amfi.amfiDisabledByBootArg {
                amfiDetail = "AMFIAnchor is ready with org.garnet.code-signing loaded, but amfi=0x80 is still disabling AMFI in boot-args — remove amfi=0x80 to re-enable AMFI"
            } else if amfi.garnetAnchorLoaded {
                amfiDetail = "AMFIAnchor active with org.garnet.code-signing loaded (AMFI enabled; amfi=0x80 not required)"
            } else if amfi.amfiDisabledByBootArg {
                amfiDetail = "Fallback amfi=0x80 active; use OpenCore Assistant (AMFIAnchor mode) to re-enable AMFI"
            } else {
                amfiDetail = "Payload supports AMFIAnchor (org.garnet.code-signing), but neither AMFIAnchor nor amfi=0x80 is active (AMFIPass.kext alone does not replace AMFIAnchor or amfi=0x80 for loading GarnetMetal.bundle); configure OpenCore Assistant before rebooting or macOS will boot to a grey screen with cursor only"
            }
        } else if amfi.amfiDisabledByBootArg {
            amfiDetail = "Ad-hoc payload with legacy amfi=0x80 active"
        } else {
            amfiDetail = "Ad-hoc payload requires amfi=0x80 in OpenCore boot-args before rebooting or macOS will boot to a grey screen with cursor only (AMFIPass.kext alone does not replace AMFIAnchor or amfi=0x80 for loading GarnetMetal.bundle; or rebuild with GARNET_SIGN_CA_DIR for AMFIAnchor)"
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

        // Boot watchdog state (advisory: warns loudly when NVRAM counter is parked >= 2)
        let wdKey = DiagnosticsManager.bootWatchdogNVRAMKey
        let wdRes = env.runner.run("/usr/sbin/nvram", [wdKey])
        let wdRaw = (wdRes.exitCode == 0) ? DiagnosticsManager.nvramValue(from: wdRes.stdout, key: wdKey) : nil
        let wdCount = BootWatchdogStatus.parseFailCount(wdRaw)
        let wdBypassed = currentBootTokens.contains("garnet-watchdog=0")
        let wdPassed: Bool
        let wdLevel: String
        let wdDetail: String
        if wdBypassed {
            wdPassed = true
            wdLevel = "PASS"
            wdDetail = "Bypassed by garnet-watchdog=0 (NVRAM GarnetBootWatchdog=\(wdCount))"
        } else if wdCount >= 2 {
            wdPassed = false
            wdLevel = "WARN"
            wdDetail = "Boot watchdog is parked in NVRAM (GarnetBootWatchdog=\(wdCount)); Garnet will remain paused until cleared. Click Reset Watchdog & Re-enable, run sudo garnetctl watchdog reset, or reinstall Garnet before rebooting."
        } else if wdCount == 1 {
            wdPassed = true
            wdLevel = "PASS"
            wdDetail = "Armed for next boot (GarnetBootWatchdog=1)"
        } else {
            wdPassed = true
            wdLevel = "PASS"
            wdDetail = "Standby (zero-wear NVRAM mode; no parked failure count)"
        }
        checks.append(PreflightCheckItem(
            name: "Boot Watchdog",
            passed: wdPassed,
            level: wdLevel,
            detail: wdDetail
        ))

        // Cross-mode guard: block AuxKC installation while live kernel is booted in BootKC mode
        // so users never end up with duplicate org.garnet.* bundle IDs loaded from BOTH BootKC and AuxKC.
        if !isBootKC && env.readBootKCLateBindArmed() {
            hardFailed = true
            checks.append(PreflightCheckItem(
                name: "Install Mode",
                passed: false,
                level: "ERROR",
                detail: "Host is currently booted in Full SIP BootKC mode (Garnet,BootKCLateBind=armed). Installing AuxKC kexts while BootKC is active risks loading duplicate org.garnet.* kexts from both BootKC and AuxKC. Switch Install Mode to Full SIP BootKC (--mode bootkc), or run 'garnetctl configure-oc --mode auxkc' and reboot out of BootKC first."
            ))
        }

        // Legacy AuxKC residue guard: warn in BootKC mode if old /Library/Extensions/Garnet*.kext remain.
        if isBootKC {
            let fm = FileManager.default
            let leGarnet = fm.fileExists(atPath: env.url(forSystemPath: "\(GarnetPaths.extensionsDir)/Garnet.kext").path)
            let leHdau = fm.fileExists(atPath: env.url(forSystemPath: "\(GarnetPaths.extensionsDir)/GarnetHDAU.kext").path)
            let leAccel = fm.fileExists(atPath: env.url(forSystemPath: "\(GarnetPaths.extensionsDir)/GarnetAccel.kext").path)
            if leGarnet || leHdau || leAccel {
                checks.append(PreflightCheckItem(
                    name: "Legacy AuxKC Kexts",
                    passed: false,
                    level: "WARN",
                    detail: "Legacy /Library/Extensions/Garnet*.kext detected while in Full SIP BootKC mode. Installing in BootKC mode automatically removes these legacy kexts and strips Garnet entries from AuxKC (preserving third-party kexts)."
                ))
            }
        }

        // Loaded kext UUID check: surface stale EFI/AuxKC kexts (Garnet, GarnetHDAU, GarnetAccel) sharing the same version.
        let kmLoaded = env.runner.run("/usr/bin/kmutil", ["showloaded", "--list-only"]).stdout
        let mismatchedKexts = DiagnosticsManager.checkLoadedKextUUIDs(
            kmutilOutput: kmLoaded,
            payloadURL: payloadURL,
            installMode: installMode,
            matchedVariantRelPath: layoutResult?.matchedVariantRelPath
        ).filter { !$0.matches }
        if !mismatchedKexts.isEmpty {
            let guidance = isBootKC
                ? "Update EFI/OC/Kexts/ with OpenCore Assistant (Full SIP BootKC mode) and reboot."
                : "Run Install / Upgrade Driver and reboot to load the updated kext(s)."
            let summary = mismatchedKexts.map {
                "\($0.bundleFilename) UUID (\($0.loadedUUID)) does not match this release payload (\($0.expectedUUID))"
            }.joined(separator: "; ")
            checks.append(PreflightCheckItem(
                name: "Loaded Kernel Driver",
                passed: false,
                level: "WARN",
                detail: "Loaded \(summary). \(guidance)"
            ))
        }

        // AppleVTD / IOMMU status check (informational; native IOMapper support is default-ON).
        let drvIoreg = env.runner.run("/usr/sbin/ioreg", ["-rc", "GarnetDriver", "-d", "2"], timeoutSeconds: 10).stdout
        if !drvIoreg.isEmpty {
            var iommuActive: Bool?
            var iommuMapperName: String?
            var iommuStatus: String?
            for rawLine in drvIoreg.components(separatedBy: .newlines) {
                let line = rawLine.trimmingCharacters(in: .whitespaces)
                if line.contains("\"Garnet,IommuActive\"") {
                    if line.hasSuffix("= Yes") { iommuActive = true }
                    else if line.hasSuffix("= No") { iommuActive = false }
                } else if line.contains("\"Garnet,IommuMapperName\""),
                          let eq = line.range(of: "=") {
                    iommuMapperName = line[eq.upperBound...].trimmingCharacters(in: CharacterSet(charactersIn: " \""))
                } else if line.contains("\"Garnet,IommuStatus\""),
                          let eq = line.range(of: "=") {
                    iommuStatus = line[eq.upperBound...].trimmingCharacters(in: CharacterSet(charactersIn: " \""))
                }
            }
            if iommuActive != nil || iommuMapperName != nil || iommuStatus != nil {
                let refused = (iommuStatus == "refused-killswitch")
                let mapperLabel = (iommuMapperName?.isEmpty == false) ? iommuMapperName! : "none"
                let detail: String
                if refused {
                    detail = "garnet-iommu=0 refused while AppleVTD is active (remove garnet-iommu=0 to allow native IOMapper DMA)"
                } else if iommuActive == true {
                    detail = "AppleVTD active (mapper=\(mapperLabel), status=\(iommuStatus ?? "active"))"
                } else {
                    detail = "AppleVTD inactive (mapper=\(mapperLabel); EFI DRAM ramtop physical guard active)"
                }
                checks.append(PreflightCheckItem(
                    name: "AppleVTD / IOMMU",
                    passed: !refused,
                    level: refused ? "WARN" : "PASS",
                    detail: detail
                ))
            }
        }

        let overall: PreflightStatus
        if hardFailed || (!isBootKC && !sysKCOk) {
            overall = .blocked
        } else if isBootKC ? !sip.filesystemProtectionsDisabled : !sip.readyForAuxKC {
            overall = .sipSetupRequired
        } else {
            overall = .ready
        }

        return PreflightReport(
            overallStatus: overall,
            canInstall: overall == .ready,
            amfiReady: amfiReady,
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
            macOSUpdateWarning: Self.macOSUpdateWarning,
            checks: checks
        )
    }

    static func parseRefusedBridgeCount(from ioregOutput: String) -> UInt64 {
        for rawLine in ioregOutput.components(separatedBy: .newlines) {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            guard line.contains("\"GarnetPCIBarCompat,RefusedBridgeCount\""),
                  let eq = line.range(of: "=") else { continue }
            let rhs = line[eq.upperBound...].trimmingCharacters(in: .whitespacesAndNewlines)
            if let value = UInt64(rhs) {
                return value
            }
        }
        return 0
    }
}
