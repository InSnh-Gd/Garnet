import Foundation
#if canImport(GarnetCore)
import GarnetCore
#endif

func runDisplayRotationTests(check: (String, Bool) -> Void) {
    // 1. Angle parsing (valid aliases, units, whitespace, case, and invalid inputs).
    check("DisplayRotationAngle parses 0/90/180/270 and standard/normal aliases",
          DisplayRotationAngle.parse("0") == .deg0
          && DisplayRotationAngle.parse("90") == .deg90
          && DisplayRotationAngle.parse("180") == .deg180
          && DisplayRotationAngle.parse("270") == .deg270
          && DisplayRotationAngle.parse("standard") == .deg0
          && DisplayRotationAngle.parse("NORMAL") == .deg0
          && DisplayRotationAngle.parse("  Standard \n") == .deg0)

    check("DisplayRotationAngle parses trailing deg and degree symbol suffixes",
          DisplayRotationAngle.parse("0deg") == .deg0
          && DisplayRotationAngle.parse("90deg") == .deg90
          && DisplayRotationAngle.parse("180 DEG") == .deg180
          && DisplayRotationAngle.parse("270deg") == .deg270
          && DisplayRotationAngle.parse("0°") == .deg0
          && DisplayRotationAngle.parse("90°") == .deg90
          && DisplayRotationAngle.parse("180 °") == .deg180
          && DisplayRotationAngle.parse("270°") == .deg270)

    check("DisplayRotationAngle rejects invalid angles and malformed suffixes",
          DisplayRotationAngle.parse("") == nil
          && DisplayRotationAngle.parse("   ") == nil
          && DisplayRotationAngle.parse("45") == nil
          && DisplayRotationAngle.parse("-90") == nil
          && DisplayRotationAngle.parse("+90") == nil
          && DisplayRotationAngle.parse("360") == nil
          && DisplayRotationAngle.parse("deg") == nil
          && DisplayRotationAngle.parse("°") == nil
          && DisplayRotationAngle.parse("90deg°") == nil
          && DisplayRotationAngle.parse("portrait") == nil)

    check("DisplayRotationAngle normalizes floating-point CGDisplayRotation degrees",
          DisplayRotationAngle.normalizeDegrees(0.0) == 0
          && DisplayRotationAngle.normalizeDegrees(90.0) == 90
          && DisplayRotationAngle.normalizeDegrees(180.0) == 180
          && DisplayRotationAngle.normalizeDegrees(270.0) == 270
          && DisplayRotationAngle.normalizeDegrees(360.0) == 0
          && DisplayRotationAngle.normalizeDegrees(-90.0) == 270
          && DisplayRotationAngle.normalizeDegrees(.nan) == 0)

    // 2. Transform flags and IOServiceRequestProbe bitmasks.
    check("DisplayRotationAngle maps 0/90/180/270 to IOGraphics transform flags",
          DisplayRotationAngle.allCases == [.deg0, .deg90, .deg180, .deg270]
          && DisplayRotationAngle.deg0.iofbTransformFlags == 0x00
          && DisplayRotationAngle.deg90.iofbTransformFlags == 0x30
          && DisplayRotationAngle.deg180.iofbTransformFlags == 0x60
          && DisplayRotationAngle.deg270.iofbTransformFlags == 0x50)

    check("DisplayRotationAngle builds kIOFBSetTransform probe option masks",
          DisplayRotationAngle.kIOFBSetTransformProbeOption == 0x00000400
          && DisplayRotationAngle.deg0.iofbProbeOptions == 0x00000400
          && DisplayRotationAngle.deg90.iofbProbeOptions == 0x00300400
          && DisplayRotationAngle.deg180.iofbProbeOptions == 0x00600400
          && DisplayRotationAngle.deg270.iofbProbeOptions == 0x00500400)

    // 3. IOFBProbeOptions bit-10 detection.
    check("DisplayRotationAngle.probeOptionsSupportRotation checks bit 10 cleanly",
          !DisplayRotationAngle.probeOptionsSupportRotation(nil)
          && !DisplayRotationAngle.probeOptionsSupportRotation(0)
          && !DisplayRotationAngle.probeOptionsSupportRotation(0x000003FF)
          && !DisplayRotationAngle.probeOptionsSupportRotation(0xFFFFFBFF)
          && DisplayRotationAngle.probeOptionsSupportRotation(0x00000400)
          && DisplayRotationAngle.probeOptionsSupportRotation(0x00300400)
          && DisplayRotationAngle.probeOptionsSupportRotation(0x00000401))

    // 4. OnlineDisplaySnapshot formatting and target resolution.
    let d0 = OnlineDisplaySnapshot(
        index: 0,
        displayID: 0x00001234,
        isMain: false,
        width: 2560,
        height: 1440,
        rotationDegrees: 0,
        canRotate: true,
        framebufferClass: "GarnetSecondaryFramebuffer"
    )
    let d1 = OnlineDisplaySnapshot(
        index: 1,
        displayID: 0x1B561234,
        isMain: true,
        width: 3840,
        height: 2160,
        rotationDegrees: 90,
        canRotate: true,
        framebufferClass: "GarnetPrimaryFramebuffer"
    )
    let displays = [d0, d1]

    check("OnlineDisplaySnapshot formats 8-digit lowercase hex displayIDs",
          d0.displayIDHex == "0x00001234" && d1.displayIDHex == "0x1b561234")

    check("DisplayTargetSelector resolves nil/main/primary to main display",
          (try? DisplayTargetSelector.resolveTarget(nil, in: displays)) == d1
          && (try? DisplayTargetSelector.resolveTarget("main", in: displays)) == d1
          && (try? DisplayTargetSelector.resolveTarget("PRIMARY", in: displays)) == d1)

    let noMainDisplays = [
        d0,
        OnlineDisplaySnapshot(
            index: 1,
            displayID: 0x1B561234,
            isMain: false,
            width: 3840,
            height: 2160,
            rotationDegrees: 0,
            canRotate: false,
            framebufferClass: nil
        )
    ]
    check("DisplayTargetSelector falls back to first display when none is marked main",
          (try? DisplayTargetSelector.resolveTarget(nil, in: noMainDisplays)) == d0
          && (try? DisplayTargetSelector.resolveTarget("main", in: noMainDisplays)) == d0)

    check("DisplayTargetSelector resolves decimal index (< count), hex ID, and decimal ID",
          (try? DisplayTargetSelector.resolveTarget("0", in: displays)) == d0
          && (try? DisplayTargetSelector.resolveTarget("1", in: displays)) == d1
          && (try? DisplayTargetSelector.resolveTarget("0x1234", in: displays)) == d0
          && (try? DisplayTargetSelector.resolveTarget("0X1B561234", in: displays)) == d1
          && (try? DisplayTargetSelector.resolveTarget(String(d1.displayID), in: displays)) == d1)

    // 5. Error cases: empty list, out-of-range/unknown ID, invalid selector strings.
    func expectTargetError(_ selector: String?, in list: [OnlineDisplaySnapshot], expected: DisplayTargetError) -> Bool {
        do {
            _ = try DisplayTargetSelector.resolveTarget(selector, in: list)
            return false
        } catch let err as DisplayTargetError {
            return err == expected
        } catch {
            return false
        }
    }

    check("DisplayTargetSelector rejects empty display list with noOnlineDisplays",
          expectTargetError(nil, in: [], expected: .noOnlineDisplays)
          && expectTargetError("0", in: [], expected: .noOnlineDisplays))

    check("DisplayTargetSelector rejects out-of-range index and unknown hex/decimal IDs",
          expectTargetError("2", in: displays, expected: .displayNotFound("2"))
          && expectTargetError("999999", in: displays, expected: .displayNotFound("999999"))
          && expectTargetError("0xDEADBEEF", in: displays, expected: .displayNotFound("0xDEADBEEF")))

    check("DisplayTargetSelector rejects malformed selector strings",
          expectTargetError("", in: displays, expected: .invalidSelector(""))
          && expectTargetError("   ", in: displays, expected: .invalidSelector("   "))
          && expectTargetError("-1", in: displays, expected: .invalidSelector("-1"))
          && expectTargetError("+0", in: displays, expected: .invalidSelector("+0"))
          && expectTargetError("abc", in: displays, expected: .invalidSelector("abc"))
          && expectTargetError("0x", in: displays, expected: .invalidSelector("0x"))
          && expectTargetError("0xGGGG", in: displays, expected: .invalidSelector("0xGGGG"))
          && expectTargetError("0x100000000", in: displays, expected: .invalidSelector("0x100000000")))
}
