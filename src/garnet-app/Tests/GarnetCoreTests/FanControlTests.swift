import Foundation
#if canImport(GarnetCore)
import GarnetCore
#endif

func runFanControlTests(tempRoot: URL, check: (String, Bool) -> Void) throws {
    // 1. Target parsing: PWM%, approximate RPM, and invalid inputs.
    let p0 = try GarnetFanControl.parseFanTarget("0%")
    check("Fan target 0% parses cleanly", p0.pwmPct == 0 && !p0.approximateFromRPM)

    let p65 = try GarnetFanControl.parseFanTarget("65%")
    check("Fan target 65% parses cleanly", p65.pwmPct == 65 && !p65.approximateFromRPM)

    let p100 = try GarnetFanControl.parseFanTarget("100%")
    check("Fan target 100% parses cleanly", p100.pwmPct == 100 && !p100.approximateFromRPM)

    let rpmApprox = try GarnetFanControl.parseFanTarget("1500rpm", observedMaxRPM: 3000)
    check("Fan target 1500rpm converts linearly to approx 50%",
          rpmApprox.pwmPct == 50 && rpmApprox.approximateFromRPM && rpmApprox.requestedRPM == 1500)

    let rpmZero = try GarnetFanControl.parseFanTarget("0RPM", observedMaxRPM: 3200)
    check("Fan target 0RPM converts to 0%", rpmZero.pwmPct == 0 && rpmZero.approximateFromRPM)

    var rejectedBare = false
    do { _ = try GarnetFanControl.parseFanTarget("50") } catch { rejectedBare = true }
    check("Fan target rejects bare integer without unit", rejectedBare)

    var rejectedOver = false
    do { _ = try GarnetFanControl.parseFanTarget("105%") } catch { rejectedOver = true }
    check("Fan target rejects >100%", rejectedOver)

    var rejectedNeg = false
    do { _ = try GarnetFanControl.parseFanTarget("-5%") } catch { rejectedNeg = true }
    check("Fan target rejects negative%", rejectedNeg)

    // 2. ABI v7 binary encoding & decoding (RDNA4FanRequest 16 B, RDNA4FanState 64 B).
    let reqBytes = GarnetFanControl.encodeFanRequest(mode: .manual, pct: 55, lease: true)
    check("RDNA4FanRequest encodes 16 bytes with ABI v7 and lease flag",
          reqBytes.count == 16
          && reqBytes[0] == 7
          && reqBytes[4] == 1
          && reqBytes[8] == 55
          && reqBytes[12] == 1)

    var stateBytes = [UInt8](repeating: 0, count: 64)
    func put32(_ off: Int, _ v: UInt32) {
        stateBytes[off] = UInt8(v & 0xFF)
        stateBytes[off + 1] = UInt8((v >> 8) & 0xFF)
        stateBytes[off + 2] = UInt8((v >> 16) & 0xFF)
        stateBytes[off + 3] = UInt8((v >> 24) & 0xFF)
    }
    put32(0, 7)      // version
    put32(4, 1)      // mode = manual
    put32(8, 3)      // source = smc
    put32(12, 60)    // user_pct
    put32(16, 60)    // applied_min_pct
    put32(20, 20)    // limit_min_pct
    put32(24, 100)   // limit_max_pct
    put32(28, 0)     // override
    put32(32, 1)     // allowed
    put32(36, 1800)  // fan_rpm
    put32(40, 60)    // fan_pwm_pct
    put32(44, 0)     // reason = ok

    let decoded = GarnetFanControl.decodeFanState(stateBytes)
    check("RDNA4FanState decodes all ABI v7 fields accurately",
          decoded != nil
          && decoded?.version == 7
          && decoded?.modeEnum == .manual
          && decoded?.sourceEnum == .smc
          && decoded?.userPct == 60
          && decoded?.limitMinPct == 20
          && decoded?.limitMaxPct == 100
          && decoded?.allowed == true
          && decoded?.overrideActive == false
          && decoded?.fanRPM == 1800
          && decoded?.fanPWMPct == 60
          && decoded?.reasonDescription == "ok")
    check("RDNA4FanState rejects truncated buffer", GarnetFanControl.decodeFanState([UInt8](repeating: 0, count: 32)) == nil)

    // 3. IORegistry unprivileged parser (Garnet,Fan + PerformanceStatistics).
    let drvIoreg = """
    +-o GarnetDriver  <class GarnetDriver>
      {
        "Garnet,Fan" = {"mode"="manual","source"="cli","pct"=55,"appliedMinPct"=55,"limitMinPct"=25,"limitMaxPct"=100,"override"=No,"allowed"=Yes,"reason"="ok","rpmEstMax"=3200}
        "Garnet,Thermal" = "58 C, fan 1760 RPM (55%)"
      }
    """
    let accelIoreg = """
    +-o GarnetAccelerator  <class GarnetAccelerator>
      {
        "PerformanceStatistics" = {"Fan Speed(RPM)"=1760,"Fan Speed(%)"=55}
      }
    """
    let snap = GarnetFanControl.parseIoregFanSnapshot(driverIoreg: drvIoreg, accelIoreg: accelIoreg)
    check("IORegistry parser extracts Garnet,Fan and PerformanceStatistics",
          snap.available
          && snap.mode == "manual"
          && snap.source == "cli"
          && snap.userPct == 55
          && snap.limitMinPct == 25
          && snap.limitMaxPct == 100
          && snap.allowed
          && !snap.overrideActive
          && snap.fanRPM == 1760
          && snap.fanPWMPct == 55
          && snap.observedMaxRPM == 3200
          && snap.sliderBounds == 25...100)

    check("CLI arg builders produce expected garnetctl fan commands",
          GarnetFanControl.buildCLIArgsForSet(pct: 45) == ["fan", "set", "45%"]
          && GarnetFanControl.buildCLIArgsForSet(pct: 45, lease: true) == ["fan", "set", "45%", "--lease"]
          && GarnetFanControl.buildCLIArgsForAuto() == ["fan", "auto"])

    // 4. OpenCoreValidator: BootKC GarnetHDAU.kext + optional SMCGarnetGPU.kext checks.
    let fm = FileManager.default
    let ocRoot = tempRoot.appendingPathComponent("oc-hdau-smc-tests")
    try fm.createDirectory(at: ocRoot, withIntermediateDirectories: true)

    func makeEntry(_ name: String, exec: String, enabled: Bool, minK: String = "24.0.0", maxK: String = "25.99.99") -> [String: Any] {
        [
            "Arch": "x86_64",
            "BundlePath": name,
            "Enabled": enabled,
            "ExecutablePath": exec,
            "MaxKernel": maxK,
            "MinKernel": minK,
            "PlistPath": "Contents/Info.plist"
        ]
    }
    func writeOCConfig(_ name: String, kernelAdd: [[String: Any]], csr: Data = Data([0x00, 0x00, 0x00, 0x00]), bootArgs: String = "-v") throws -> URL {
        let root: [String: Any] = [
            "Booter": ["Quirks": ["ResizeAppleGpuBars": -1]],
            "Kernel": [
                "Add": kernelAdd,
                "Quirks": ["IncreasePciBarSize": false]
            ],
            "NVRAM": [
                "Add": [
                    OpenCoreValidator.nvramBootGUID: [
                        "boot-args": bootArgs,
                        "csr-active-config": csr
                    ]
                ],
                "Delete": [
                    OpenCoreValidator.nvramBootGUID: ["boot-args", "csr-active-config"]
                ]
            ],
            "UEFI": [
                "Output": ["Resolution": "Max"],
                "Quirks": ["ResizeGpuBars": -1]
            ]
        ]
        let url = ocRoot.appendingPathComponent(name)
        let data = try PropertyListSerialization.data(fromPropertyList: root, format: .xml, options: 0)
        try data.write(to: url)
        return url
    }

    // 4a. BootKC valid with Garnet -> GarnetHDAU -> GarnetAccel and Lilu -> VirtualSMC -> SMCGarnetGPU.
    let validBootKC = try writeOCConfig("valid-bootkc-hdau-smc.plist", kernelAdd: [
        makeEntry("Lilu.kext", exec: "Contents/MacOS/Lilu", enabled: true, minK: "", maxK: ""),
        makeEntry("AMFIAnchor.kext", exec: "Contents/MacOS/AMFIAnchor", enabled: true, minK: "20.0.0", maxK: "25.99.99"),
        makeEntry("GarnetAnchorInjector.kext", exec: "", enabled: true),
        makeEntry("VirtualSMC.kext", exec: "Contents/MacOS/VirtualSMC", enabled: true, minK: "", maxK: ""),
        makeEntry("SMCGarnetGPU.kext", exec: "Contents/MacOS/SMCGarnetGPU", enabled: true, minK: "20.0.0", maxK: "25.99.99"),
        makeEntry("GarnetPCIBarCompat.kext", exec: "Contents/MacOS/GarnetPCIBarCompat", enabled: true),
        makeEntry("Garnet.kext", exec: "Contents/MacOS/Garnet", enabled: true),
        makeEntry("GarnetHDAU.kext", exec: "Contents/MacOS/GarnetHDAU", enabled: true),
        makeEntry("GarnetAccel.kext", exec: "Contents/MacOS/GarnetAccel", enabled: true)
    ])
    let validRep = try OpenCoreValidator.validate(configURL: validBootKC, mode: .full, amfiMode: .anchor, installMode: .bootkc)
    check("OpenCoreValidator accepts BootKC Garnet -> GarnetHDAU -> GarnetAccel and Lilu -> VirtualSMC -> SMCGarnetGPU", validRep.valid)

    // 4b. BootKC rejects missing GarnetHDAU.kext.
    let missingHdau = try writeOCConfig("missing-hdau-bootkc.plist", kernelAdd: [
        makeEntry("Lilu.kext", exec: "Contents/MacOS/Lilu", enabled: true, minK: "", maxK: ""),
        makeEntry("AMFIAnchor.kext", exec: "Contents/MacOS/AMFIAnchor", enabled: true, minK: "20.0.0", maxK: "25.99.99"),
        makeEntry("GarnetAnchorInjector.kext", exec: "", enabled: true),
        makeEntry("GarnetPCIBarCompat.kext", exec: "Contents/MacOS/GarnetPCIBarCompat", enabled: true),
        makeEntry("Garnet.kext", exec: "Contents/MacOS/Garnet", enabled: true),
        makeEntry("GarnetAccel.kext", exec: "Contents/MacOS/GarnetAccel", enabled: true)
    ])
    let missingHdauRep = try OpenCoreValidator.validate(configURL: missingHdau, mode: .full, amfiMode: .anchor, installMode: .bootkc)
    check("OpenCoreValidator BootKC rejects missing GarnetHDAU.kext",
          !missingHdauRep.valid && missingHdauRep.findings.contains(where: { $0.severity == .error && $0.keyPath == "Kernel.Add[GarnetHDAU.kext]" }))

    // 4c. BootKC rejects GarnetHDAU.kext ordered before Garnet.kext.
    let badHdauOrder = try writeOCConfig("bad-hdau-order.plist", kernelAdd: [
        makeEntry("Lilu.kext", exec: "Contents/MacOS/Lilu", enabled: true, minK: "", maxK: ""),
        makeEntry("AMFIAnchor.kext", exec: "Contents/MacOS/AMFIAnchor", enabled: true, minK: "20.0.0", maxK: "25.99.99"),
        makeEntry("GarnetAnchorInjector.kext", exec: "", enabled: true),
        makeEntry("GarnetPCIBarCompat.kext", exec: "Contents/MacOS/GarnetPCIBarCompat", enabled: true),
        makeEntry("GarnetHDAU.kext", exec: "Contents/MacOS/GarnetHDAU", enabled: true),
        makeEntry("Garnet.kext", exec: "Contents/MacOS/Garnet", enabled: true),
        makeEntry("GarnetAccel.kext", exec: "Contents/MacOS/GarnetAccel", enabled: true)
    ])
    let badHdauOrderRep = try OpenCoreValidator.validate(configURL: badHdauOrder, mode: .full, amfiMode: .anchor, installMode: .bootkc)
    check("OpenCoreValidator BootKC rejects GarnetHDAU.kext before Garnet.kext",
          !badHdauOrderRep.valid && badHdauOrderRep.findings.contains(where: { $0.severity == .error && $0.keyPath == "Kernel.Add[GarnetHDAU.kext]" }))

    // 4d. SMCGarnetGPU.kext enabled without VirtualSMC produces an error; disabled passes.
    let smcNoVsmc = try writeOCConfig("smc-no-vsmc.plist", kernelAdd: [
        makeEntry("Lilu.kext", exec: "Contents/MacOS/Lilu", enabled: true, minK: "", maxK: ""),
        makeEntry("SMCGarnetGPU.kext", exec: "Contents/MacOS/SMCGarnetGPU", enabled: true, minK: "20.0.0", maxK: "25.99.99"),
        makeEntry("GarnetPCIBarCompat.kext", exec: "Contents/MacOS/GarnetPCIBarCompat", enabled: true)
    ], csr: Data([0x03, 0x00, 0x00, 0x00]), bootArgs: "-v amfi=0x80")
    let smcNoVsmcRep = try OpenCoreValidator.validate(configURL: smcNoVsmc, mode: .full, amfiMode: .legacy, installMode: .auxkc)
    check("OpenCoreValidator rejects enabled SMCGarnetGPU.kext when VirtualSMC.kext is absent",
          !smcNoVsmcRep.valid && smcNoVsmcRep.findings.contains(where: { $0.severity == .error && $0.keyPath == "Kernel.Add[SMCGarnetGPU.kext]" }))

    let smcBadOrder = try writeOCConfig("smc-bad-order.plist", kernelAdd: [
        makeEntry("Lilu.kext", exec: "Contents/MacOS/Lilu", enabled: true, minK: "", maxK: ""),
        makeEntry("SMCGarnetGPU.kext", exec: "Contents/MacOS/SMCGarnetGPU", enabled: true, minK: "20.0.0", maxK: "25.99.99"),
        makeEntry("VirtualSMC.kext", exec: "Contents/MacOS/VirtualSMC", enabled: true, minK: "", maxK: ""),
        makeEntry("GarnetPCIBarCompat.kext", exec: "Contents/MacOS/GarnetPCIBarCompat", enabled: true)
    ], csr: Data([0x03, 0x00, 0x00, 0x00]), bootArgs: "-v amfi=0x80")
    let smcBadOrderRep = try OpenCoreValidator.validate(configURL: smcBadOrder, mode: .full, amfiMode: .legacy, installMode: .auxkc)
    check("OpenCoreValidator rejects SMCGarnetGPU.kext loaded before VirtualSMC.kext",
          !smcBadOrderRep.valid && smcBadOrderRep.findings.contains(where: { $0.severity == .error && $0.keyPath == "Kernel.Add[SMCGarnetGPU.kext]" }))

    let smcDisabled = try writeOCConfig("smc-disabled.plist", kernelAdd: [
        makeEntry("SMCGarnetGPU.kext", exec: "Contents/MacOS/SMCGarnetGPU", enabled: false, minK: "20.0.0", maxK: "25.99.99"),
        makeEntry("GarnetPCIBarCompat.kext", exec: "Contents/MacOS/GarnetPCIBarCompat", enabled: true)
    ], csr: Data([0x03, 0x00, 0x00, 0x00]), bootArgs: "-v amfi=0x80")
    let smcDisabledRep = try OpenCoreValidator.validate(configURL: smcDisabled, mode: .full, amfiMode: .legacy, installMode: .auxkc)
    check("OpenCoreValidator allows SMCGarnetGPU.kext with Enabled=false when Lilu/VirtualSMC are absent", smcDisabledRep.valid)
}
