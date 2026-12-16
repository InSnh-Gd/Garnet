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

    // 2. ABI v8 binary encoding & decoding (RDNA4FanRequest 16 B, RDNA4FanState 64 B).
    let reqBytes = GarnetFanControl.encodeFanRequest(mode: .manual, pct: 55, lease: true)
    check("RDNA4FanRequest encodes 16 bytes with ABI v8 and lease flag",
          reqBytes.count == 16
          && reqBytes[0] == 8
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

    // 3b. 5-point fan curve, Zero-RPM hysteresis, PPT limits, OD ABI 48B/128B, and Garnet,OverDrive IORegistry.
    let parsedCurve = try GarnetFanControl.parseFanCurveSpec("40:25,55:35,70:55,80:75,90:100")
    check("5-point fan curve parses 5 points cleanly",
          parsedCurve.points.count == 5
          && parsedCurve.points[0] == GarnetFanCurvePoint(tempC: 40, pwmPct: 25)
          && parsedCurve.points[4] == GarnetFanCurvePoint(tempC: 90, pwmPct: 100)
          && parsedCurve.formatSpec() == "40:25,55:35,70:55,80:75,90:100")
    try GarnetFanControl.validateFanCurve(parsedCurve, tempMin: 30, tempMax: 100, pwmMin: 20, pwmMax: 100)

    var rejectedWrongCount = false
    do { _ = try GarnetFanControl.parseFanCurveSpec("40:25,60:50,80:80") } catch { rejectedWrongCount = true }
    check("Fan curve parser rejects != 5 points", rejectedWrongCount)

    var rejectedNonMonoTemp = false
    do {
        let bad = try GarnetFanControl.parseFanCurveSpec("40:25,55:35,55:55,80:75,90:100")
        try GarnetFanControl.validateFanCurve(bad, tempMin: 30, tempMax: 100, pwmMin: 20, pwmMax: 100)
    } catch { rejectedNonMonoTemp = true }
    check("Fan curve validation rejects non-strictly-monotonic temps", rejectedNonMonoTemp)

    var rejectedNonMonoPwm = false
    do {
        let bad = try GarnetFanControl.parseFanCurveSpec("40:30,55:50,70:45,80:75,90:100")
        try GarnetFanControl.validateFanCurve(bad, tempMin: 30, tempMax: 100, pwmMin: 20, pwmMax: 100)
    } catch { rejectedNonMonoPwm = true }
    check("Fan curve validation rejects decreasing PWM", rejectedNonMonoPwm)

    try GarnetFanControl.validateZeroRpm(enable: true, stopTempC: 45, hysteresisC: 5, tempMin: 30, tempMax: 100, curveStartTempC: 50)
    var rejectedStopAboveStart = false
    do {
        try GarnetFanControl.validateZeroRpm(enable: true, stopTempC: 48, hysteresisC: 5, tempMin: 30, tempMax: 100, curveStartTempC: 50)
    } catch { rejectedStopAboveStart = true }
    check("Zero-RPM validation rejects stopTemp + hysteresis > curveStart", rejectedStopAboveStart)

    let pptNeg = try GarnetFanControl.parsePptOffsetPct("-15%")
    let pptPos = try GarnetFanControl.parsePptOffsetPct("+10%")
    check("PPT parser handles signed percentages", pptNeg == -15 && pptPos == 10)
    try GarnetFanControl.validatePptOffsetPct(-15, minPct: -30, maxPct: 10)
    var rejectedPptOob = false
    do { try GarnetFanControl.validatePptOffsetPct(15, minPct: -30, maxPct: 10) } catch { rejectedPptOob = true }
    check("PPT validation rejects offset outside live hardware bounds", rejectedPptOob)

    let odReqBytes = GarnetFanControl.encodeOdRequest(
        op: GarnetFanControl.odOpSetAll,
        flags: GarnetFanControl.odFlagHasFanCurve | GarnetFanControl.odFlagHasZeroRpm | GarnetFanControl.odFlagHasPpt,
        curve: parsedCurve,
        zeroRpmEnable: true,
        zeroRpmStopTempC: 35,
        zeroRpmHysteresisC: 5,
        pptOffsetPct: -15
    )
    check("RDNA4OdRequest encodes 48 bytes with curve, Zero-RPM, and signed negative PPT",
          odReqBytes.count == 48
          && odReqBytes[0] == 1
          && odReqBytes[4] == GarnetFanControl.odOpSetAll
          && odReqBytes[12] == 5
          && odReqBytes[16] == 40
          && odReqBytes[24] == 25
          && odReqBytes[32] == 1
          && odReqBytes[33] == 35
          && odReqBytes[34] == 5
          && Int16(bitPattern: UInt16(odReqBytes[36]) | (UInt16(odReqBytes[37]) << 8)) == -15)

    var odStateBytes = [UInt8](repeating: 0, count: 128)
    func putOd32(_ off: Int, _ v: UInt32) {
        odStateBytes[off] = UInt8(v & 0xFF)
        odStateBytes[off + 1] = UInt8((v >> 8) & 0xFF)
        odStateBytes[off + 2] = UInt8((v >> 16) & 0xFF)
        odStateBytes[off + 3] = UInt8((v >> 24) & 0xFF)
    }
    func putOdS16(_ off: Int, _ v: Int16) {
        let u = UInt16(bitPattern: v)
        odStateBytes[off] = UInt8(u & 0xFF)
        odStateBytes[off + 1] = UInt8((u >> 8) & 0xFF)
    }
    putOd32(0, 1) // version
    putOd32(4, GarnetFanControl.odCapFanCurve | GarnetFanControl.odCapZeroRpm | GarnetFanControl.odCapPpt)
    putOd32(8, 1) // manual
    putOd32(12, 1) // custom curve
    putOd32(16, 1) // cli
    putOd32(20, 1) // allowed
    putOd32(44, 210) // socket power W
    putOd32(48, 225) // board power W
    putOd32(52, 2) // s3 reapply count
    for (idx, pt) in parsedCurve.points.enumerated() {
        odStateBytes[56 + idx] = UInt8(pt.tempC)
        odStateBytes[64 + idx] = UInt8(pt.pwmPct)
    }
    odStateBytes[72] = 20 // pwm min
    odStateBytes[73] = 100 // pwm max
    odStateBytes[74] = 30 // temp min
    odStateBytes[75] = 110 // temp max
    odStateBytes[76] = 1 // zero rpm enable
    odStateBytes[77] = 35 // stop temp
    odStateBytes[78] = 5 // hysteresis
    odStateBytes[79] = 50 // baseline stop temp
    putOdS16(80, -15) // active ppt
    putOdS16(82, -30) // min ppt
    putOdS16(84, 10) // max ppt
    putOdS16(86, 0) // baseline ppt
    putOd32(88, 1) // ppt active
    putOd32(92, 1) // ppt allowed
    putOd32(96, 0x35) // driver if version
    putOd32(100, 2) // SMU 14.0.3 (Navi 48)
    let odDecoded = GarnetFanControl.decodeOdState(odStateBytes)
    check("RDNA4OdState 128B decodes Navi 48 curve, Zero-RPM, and signed PPT fields",
          odDecoded != nil
          && odDecoded?.fanCustomCurve == true
          && odDecoded?.curvePoints == parsedCurve.points
          && odDecoded?.zeroRpmEnable == true
          && odDecoded?.zeroRpmStopTempC == 35
          && odDecoded?.zeroRpmHysteresisC == 5
          && odDecoded?.pptOffsetPct == -15
          && odDecoded?.pptMinPct == -30
          && odDecoded?.pptMaxPct == 10
          && odDecoded?.pptAllowed == true
          && odDecoded?.s3ReapplyCount == 2
          && odDecoded?.smuVersionId == 2)

    let odIoreg = """
    +-o GarnetDriver  <class GarnetDriver>
      {
        "Garnet,Fan" = {"mode"="manual","source"="cli","pct"=25,"appliedMinPct"=25,"limitMinPct"=20,"limitMaxPct"=100,"override"=No,"allowed"=Yes,"reason"="ok"}
        "Garnet,OverDrive" = {"allowed"=Yes,"pptAllowed"=Yes,"fanCurveSupported"=Yes,"zeroRpmSupported"=Yes,"pptSupported"=Yes,"fanMode"="manual","customCurve"=Yes,"curveTempC"="40,55,70,80,90","curvePwmPct"="25,35,55,75,100","pwmMinPct"=20,"pwmMaxPct"=100,"tempMinC"=30,"tempMaxC"=110,"zeroRpmEnable"=Yes,"zeroRpmStopTempC"=35,"zeroRpmHysteresisC"=5,"baselineZeroRpmStopTempC"=50,"pptActive"=Yes,"pptOffsetPct"=4294967281,"pptMinPct"=4294967266,"pptMaxPct"=10,"pptBaselinePct"=0,"s3ReapplyCount"=1,"reason"="ok"}
      }
    """
    let parsedWithOd = GarnetFanControl.parseIoregFanSnapshot(driverIoreg: odIoreg, accelIoreg: "")
    check("IORegistry parser decodes Garnet,OverDrive including unsigned-printed negative OSNumber PPT bounds",
          parsedWithOd.od != nil
          && parsedWithOd.od?.customCurve == true
          && parsedWithOd.od?.curvePoints == parsedCurve.points
          && parsedWithOd.od?.pptOffsetPct == -15
          && parsedWithOd.od?.pptMinPct == -30
          && parsedWithOd.od?.pptMaxPct == 10
          && parsedWithOd.od?.zeroRpmStopTempC == 35
          && parsedWithOd.od?.zeroRpmHysteresisC == 5
          && parsedWithOd.od?.s3ReapplyCount == 1)

    let odIoreg64 = """
    +-o GarnetDriver  <class GarnetDriver>
      {
        "Garnet,OverDrive" = {"allowed"=Yes,"pptAllowed"=Yes,"fanCurveSupported"=Yes,"zeroRpmSupported"=Yes,"pptSupported"=Yes,"fanMode"="auto","customCurve"=No,"curveTempC"="0,0,0,0,0","curvePwmPct"="0,0,0,0,0","pwmMinPct"=30,"pwmMaxPct"=100,"tempMinC"=25,"tempMaxC"=100,"zeroRpmEnable"=Yes,"zeroRpmStopTempC"=50,"zeroRpmHysteresisC"=0,"baselineZeroRpmStopTempC"=50,"pptActive"=Yes,"pptOffsetPct"=18446744073709551601,"pptMinPct"=18446744073709551586,"pptMaxPct"=10,"pptBaselinePct"=0,"s3ReapplyCount"=0,"reason"="ok"}
      }
    """
    let parsedWithOd64 = GarnetFanControl.parseIoregFanSnapshot(driverIoreg: odIoreg64, accelIoreg: "")
    check("IORegistry parser decodes 64-bit sign-extended unsigned OSNumber PPT bounds (e.g. -30, -15)",
          parsedWithOd64.od != nil
          && parsedWithOd64.od?.pptOffsetPct == -15
          && parsedWithOd64.od?.pptMinPct == -30
          && parsedWithOd64.od?.pptMaxPct == 10)

    check("OD CLI arg builders produce expected garnetctl fan curve/zero-rpm/ppt/reset commands",
          GarnetFanControl.buildCLIArgsForCurve(parsedCurve, zeroRpm: true, stopTempC: 35, hysteresisC: 5)
            == ["fan", "curve", "40:25,55:35,70:55,80:75,90:100", "--zero-rpm", "on", "--stop-temp", "35", "--hysteresis", "5"]
          && GarnetFanControl.buildCLIArgsForZeroRpm(enable: true, stopTempC: 45, hysteresisC: 5)
            == ["fan", "zero-rpm", "on", "--stop-temp", "45", "--hysteresis", "5"]
          && GarnetFanControl.buildCLIArgsForPpt(offsetPct: -15) == ["fan", "ppt", "-15%"]
          && GarnetFanControl.buildCLIArgsForPpt(offsetPct: 10) == ["fan", "ppt", "+10%"]
          && GarnetFanControl.buildCLIArgsForPptReset() == ["fan", "ppt", "reset"]
          && GarnetFanControl.buildCLIArgsForResetStock() == ["fan", "reset"])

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
