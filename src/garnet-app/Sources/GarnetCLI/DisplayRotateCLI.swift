import Foundation
#if canImport(GarnetCore)
import GarnetCore
#endif

#if canImport(CoreGraphics) && canImport(IOKit)
import CoreGraphics
import IOKit
import Darwin

private struct DisplayRotateStatusJSON: Encodable {
    let displays: [OnlineDisplaySnapshot]
}

private struct DisplayRotateSetJSON: Encodable {
    let ok: Bool
    let displayIndex: Int
    let displayID: UInt32
    let displayIDHex: String
    let isMain: Bool
    let framebufferClass: String?
    let canRotate: Bool
    let probeOptionsHex: String
    let kernReturn: Int32
    let kernReturnHex: String
    let requestedDegrees: Int
    let previousDegrees: Int
    let observedDegrees: Int
    let width: Int
    let height: Int
    let converged: Bool
    let error: String?
}

enum DisplayRotateCLI {
    private typealias CGDisplayIOServicePortFn = @convention(c) (CGDirectDisplayID) -> io_service_t

    // Resolve CGDisplayIOServicePort dynamically to avoid Swift SDK unavailability errors on macOS 14+.
    private static let cgDisplayIOServicePortFn: CGDisplayIOServicePortFn? = {
        guard let handle = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", RTLD_LAZY) else {
            return nil
        }
        guard let sym = dlsym(handle, "CGDisplayIOServicePort") else {
            return nil
        }
        return unsafeBitCast(sym, to: CGDisplayIOServicePortFn.self)
    }()

    static func run(args: [String]) -> Int32 {
        guard let sub = args.first else {
            printUsage()
            return 2
        }
        if sub == "-h" || sub == "--help" || sub == "help" {
            printUsage()
            return 0
        }
        let rest = Array(args.dropFirst())
        switch sub {
        case "status", "list":
            return runStatus(rest)
        case "set":
            return runSet(rest)
        default:
            fputs("garnetctl display-rotate: unknown subcommand '\(sub)'\n", stderr)
            printUsage()
            return 2
        }
    }

    private static func printUsage() {
        print("Usage:")
        print("  garnetctl display-rotate status [--json]")
        print("  garnetctl display-rotate list [--json]")
        print("  garnetctl display-rotate set <0|90|180|270> [--display <index|0xHEX|main>] [--json]")
    }

    private static func readUInt32Property(service: io_service_t, key: String) -> UInt32? {
        guard let raw = IORegistryEntryCreateCFProperty(
            service,
            key as CFString,
            kCFAllocatorDefault,
            0
        )?.takeRetainedValue() else {
            return nil
        }
        if let num = raw as? NSNumber {
            return num.uint32Value
        }
        if let data = raw as? Data, data.count >= 4 {
            return UInt32(data[data.startIndex])
                | (UInt32(data[data.startIndex + 1]) << 8)
                | (UInt32(data[data.startIndex + 2]) << 16)
                | (UInt32(data[data.startIndex + 3]) << 24)
        }
        return nil
    }

    private static func readStringProperty(service: io_service_t, key: String) -> String? {
        guard let raw = IORegistryEntryCreateCFProperty(
            service,
            key as CFString,
            kCFAllocatorDefault,
            0
        )?.takeRetainedValue() else {
            return nil
        }
        return raw as? String
    }

    private static func collectOnlineDisplays() throws -> [OnlineDisplaySnapshot] {
        var count: UInt32 = 0
        let countErr = CGGetOnlineDisplayList(0, nil, &count)
        guard countErr == .success else {
            throw NSError(
                domain: "garnetctl",
                code: 1,
                userInfo: [NSLocalizedDescriptionKey: "CGGetOnlineDisplayList failed (CGError \(countErr.rawValue))"]
            )
        }
        if count == 0 {
            return []
        }
        var ids = [CGDirectDisplayID](repeating: 0, count: Int(count))
        var actualCount: UInt32 = 0
        let listErr = CGGetOnlineDisplayList(count, &ids, &actualCount)
        guard listErr == .success else {
            throw NSError(
                domain: "garnetctl",
                code: 1,
                userInfo: [NSLocalizedDescriptionKey: "CGGetOnlineDisplayList failed (CGError \(listErr.rawValue))"]
            )
        }
        let activeCount = min(Int(actualCount), ids.count)
        var snapshots: [OnlineDisplaySnapshot] = []
        snapshots.reserveCapacity(activeCount)

        for idx in 0..<activeCount {
            let displayID = ids[idx]
            let isMain = CGDisplayIsMain(displayID) != 0
            let width = CGDisplayPixelsWide(displayID)
            let height = CGDisplayPixelsHigh(displayID)
            let rotationDegrees = DisplayRotationAngle.normalizeDegrees(CGDisplayRotation(displayID))

            var canRotate = false
            var fbClass: String? = nil
            if let servicePortFn = cgDisplayIOServicePortFn {
                // CGDisplayIOServicePort returns a borrowed port owned by CoreGraphics; do not call IOObjectRelease on it.
                let service = servicePortFn(displayID)
                if service != IO_OBJECT_NULL {
                    let probeOpts = readUInt32Property(service: service, key: "IOFBProbeOptions")
                    canRotate = DisplayRotationAngle.probeOptionsSupportRotation(probeOpts)
                    fbClass = readStringProperty(service: service, key: "IOClass")
                }
            }

            snapshots.append(OnlineDisplaySnapshot(
                index: idx,
                displayID: displayID,
                isMain: isMain,
                width: width,
                height: height,
                rotationDegrees: rotationDegrees,
                canRotate: canRotate,
                framebufferClass: fbClass
            ))
        }
        return snapshots
    }

    private static func emitJSON<T: Encodable>(_ value: T) {
        let enc = JSONEncoder()
        enc.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        if let data = try? enc.encode(value), let str = String(data: data, encoding: .utf8) {
            print(str)
        }
    }

    private static func runStatus(_ args: [String]) -> Int32 {
        var jsonOut = false
        for a in args {
            if a == "--json" {
                jsonOut = true
            } else if a == "-h" || a == "--help" {
                printUsage()
                return 0
            } else {
                fputs("garnetctl display-rotate status: unknown argument '\(a)'\n", stderr)
                return 2
            }
        }

        let displays: [OnlineDisplaySnapshot]
        do {
            displays = try collectOnlineDisplays()
        } catch {
            fputs("garnetctl display-rotate status: \(error.localizedDescription)\n", stderr)
            return 1
        }

        if jsonOut {
            emitJSON(DisplayRotateStatusJSON(displays: displays))
            return 0
        }

        if displays.isEmpty {
            print("No online displays found.")
            return 0
        }
        for d in displays {
            let mainTag = d.isMain ? " (main)" : ""
            let fbLabel = d.framebufferClass ?? "unknown"
            print("[\(d.index)] \(d.displayIDHex)\(mainTag) \(d.width)x\(d.height) rotation=\(d.rotationDegrees)deg canRotate=\(d.canRotate ? "yes" : "no") class=\(fbLabel)")
        }
        return 0
    }

    private static func runSet(_ args: [String]) -> Int32 {
        var angleRaw: String? = nil
        var displaySelector: String? = nil
        var jsonOut = false
        var i = 0
        while i < args.count {
            let a = args[i]
            if a == "-h" || a == "--help" {
                printUsage()
                return 0
            } else if a == "--json" {
                jsonOut = true
                i += 1
            } else if a == "--display" {
                guard i + 1 < args.count else {
                    fputs("garnetctl display-rotate set: missing value for --display\n", stderr)
                    return 2
                }
                displaySelector = args[i + 1]
                i += 2
            } else if a.hasPrefix("--") {
                fputs("garnetctl display-rotate set: unknown flag '\(a)'\n", stderr)
                return 2
            } else if angleRaw == nil {
                angleRaw = a
                i += 1
            } else {
                fputs("garnetctl display-rotate set: unexpected argument '\(a)'\n", stderr)
                return 2
            }
        }

        guard let rawAngle = angleRaw else {
            fputs("garnetctl display-rotate set: missing rotation angle (expected 0, 90, 180, or 270)\n", stderr)
            return 2
        }
        guard let angle = DisplayRotationAngle.parse(rawAngle) else {
            fputs("garnetctl display-rotate set: invalid rotation angle '\(rawAngle)' (expected 0, 90, 180, or 270)\n", stderr)
            return 2
        }

        let displays: [OnlineDisplaySnapshot]
        do {
            displays = try collectOnlineDisplays()
        } catch {
            fputs("garnetctl display-rotate set: \(error.localizedDescription)\n", stderr)
            return 1
        }

        let target: OnlineDisplaySnapshot
        do {
            target = try DisplayTargetSelector.resolveTarget(displaySelector, in: displays)
        } catch let targetErr as DisplayTargetError {
            fputs("garnetctl display-rotate set: \(targetErr.localizedDescription)\n", stderr)
            if case .invalidSelector = targetErr {
                return 2
            }
            return 1
        } catch {
            fputs("garnetctl display-rotate set: \(error.localizedDescription)\n", stderr)
            return 1
        }

        let probeOptions = angle.iofbProbeOptions
        let probeOptionsHex = OnlineDisplaySnapshot.formatDisplayIDHex(probeOptions)

        guard let servicePortFn = cgDisplayIOServicePortFn else {
            let msg = "CoreGraphics symbol CGDisplayIOServicePort could not be resolved"
            let errCode = Int32(KERN_FAILURE)
            if jsonOut {
                emitJSON(DisplayRotateSetJSON(
                    ok: false,
                    displayIndex: target.index,
                    displayID: target.displayID,
                    displayIDHex: target.displayIDHex,
                    isMain: target.isMain,
                    framebufferClass: target.framebufferClass,
                    canRotate: target.canRotate,
                    probeOptionsHex: probeOptionsHex,
                    kernReturn: errCode,
                    kernReturnHex: OnlineDisplaySnapshot.formatDisplayIDHex(UInt32(bitPattern: errCode)),
                    requestedDegrees: angle.rawValue,
                    previousDegrees: target.rotationDegrees,
                    observedDegrees: target.rotationDegrees,
                    width: target.width,
                    height: target.height,
                    converged: false,
                    error: msg
                ))
            } else {
                fputs("garnetctl display-rotate set: \(msg)\n", stderr)
            }
            return 1
        }

        // CGDisplayIOServicePort returns a borrowed port owned by CoreGraphics; do not call IOObjectRelease on it.
        let service = servicePortFn(target.displayID)
        if service == IO_OBJECT_NULL {
            let msg = "No IOKit framebuffer service for display \(target.index) (\(target.displayIDHex))"
            let errCode = Int32(KERN_FAILURE)
            if jsonOut {
                emitJSON(DisplayRotateSetJSON(
                    ok: false,
                    displayIndex: target.index,
                    displayID: target.displayID,
                    displayIDHex: target.displayIDHex,
                    isMain: target.isMain,
                    framebufferClass: target.framebufferClass,
                    canRotate: target.canRotate,
                    probeOptionsHex: probeOptionsHex,
                    kernReturn: errCode,
                    kernReturnHex: OnlineDisplaySnapshot.formatDisplayIDHex(UInt32(bitPattern: errCode)),
                    requestedDegrees: angle.rawValue,
                    previousDegrees: target.rotationDegrees,
                    observedDegrees: target.rotationDegrees,
                    width: target.width,
                    height: target.height,
                    converged: false,
                    error: msg
                ))
            } else {
                fputs("garnetctl display-rotate set: \(msg)\n", stderr)
            }
            return 1
        }

        let rc = IOServiceRequestProbe(service, probeOptions)
        let rcHex = OnlineDisplaySnapshot.formatDisplayIDHex(UInt32(bitPattern: rc))
        if rc != KERN_SUCCESS {
            let observed = DisplayRotationAngle.normalizeDegrees(CGDisplayRotation(target.displayID))
            let width = CGDisplayPixelsWide(target.displayID)
            let height = CGDisplayPixelsHigh(target.displayID)
            let msg = "IOServiceRequestProbe(\(probeOptionsHex)) failed with \(rcHex) on display \(target.index) (\(target.displayIDHex))"
            if jsonOut {
                emitJSON(DisplayRotateSetJSON(
                    ok: false,
                    displayIndex: target.index,
                    displayID: target.displayID,
                    displayIDHex: target.displayIDHex,
                    isMain: target.isMain,
                    framebufferClass: target.framebufferClass,
                    canRotate: target.canRotate,
                    probeOptionsHex: probeOptionsHex,
                    kernReturn: rc,
                    kernReturnHex: rcHex,
                    requestedDegrees: angle.rawValue,
                    previousDegrees: target.rotationDegrees,
                    observedDegrees: observed,
                    width: width,
                    height: height,
                    converged: false,
                    error: msg
                ))
            } else {
                fputs("garnetctl display-rotate set: \(msg)\n", stderr)
            }
            return 1
        }

        // Poll CGDisplayRotation up to 2.0 s (20 x 100 ms) until observed angle matches.
        var observed = DisplayRotationAngle.normalizeDegrees(CGDisplayRotation(target.displayID))
        var pollSteps = 0
        while observed != angle.rawValue && pollSteps < 20 {
            usleep(100_000)
            pollSteps += 1
            observed = DisplayRotationAngle.normalizeDegrees(CGDisplayRotation(target.displayID))
        }

        let width = CGDisplayPixelsWide(target.displayID)
        let height = CGDisplayPixelsHigh(target.displayID)
        let converged = (observed == angle.rawValue)
        let errMsg: String? = converged
            ? nil
            : "Display rotation did not converge to \(angle.rawValue) deg within 2.0s (observed \(observed) deg)"

        if jsonOut {
            emitJSON(DisplayRotateSetJSON(
                ok: converged,
                displayIndex: target.index,
                displayID: target.displayID,
                displayIDHex: target.displayIDHex,
                isMain: target.isMain,
                framebufferClass: target.framebufferClass,
                canRotate: target.canRotate,
                probeOptionsHex: probeOptionsHex,
                kernReturn: rc,
                kernReturnHex: rcHex,
                requestedDegrees: angle.rawValue,
                previousDegrees: target.rotationDegrees,
                observedDegrees: observed,
                width: width,
                height: height,
                converged: converged,
                error: errMsg
            ))
        } else if converged {
            print("Display \(target.index) (\(target.displayIDHex)): rotation \(target.rotationDegrees) -> \(observed) deg (\(width)x\(height), converged=true)")
        } else {
            fputs("garnetctl display-rotate set: requested \(angle.rawValue) deg on display \(target.index) (\(target.displayIDHex)), observed \(observed) deg after 2.0s (converged=false)\n", stderr)
        }
        return converged ? 0 : 1
    }
}
#else
enum DisplayRotateCLI {
    static func run(args: [String]) -> Int32 {
        fputs("garnetctl display-rotate: CoreGraphics/IOKit unavailable on this platform\n", stderr)
        return 1
    }
}
#endif
