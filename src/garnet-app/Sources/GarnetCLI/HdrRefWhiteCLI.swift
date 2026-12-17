import Foundation
import IOKit
#if canImport(GarnetCore)
import GarnetCore
#endif

enum HdrRefWhiteCLI {
    private static func openDriverClient(silent: Bool) -> io_connect_t? {
        let svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("GarnetDriver"))
        if svc == IO_OBJECT_NULL {
            if !silent {
                fputs("garnetctl display-options: GarnetDriver service not found\n", stderr)
            }
            return nil
        }
        defer { IOObjectRelease(svc) }

        var conn: io_connect_t = 0
        let openRc = IOServiceOpen(svc, mach_task_self_, 0, &conn)
        if openRc != KERN_SUCCESS {
            if !silent {
                fputs("garnetctl display-options: failed to open GarnetDriver user client (requires root/admin)\n", stderr)
            }
            return nil
        }
        return conn
    }

    static func queryLiveState(silent: Bool = true) -> RDNA4HdrRefWhiteStateSnapshot? {
        guard let conn = openDriverClient(silent: silent) else { return nil }
        defer { IOServiceClose(conn) }

        var outBuf = [UInt8](repeating: 0, count: GarnetHdrRefWhiteControl.stateStructSize)
        var outSize = outBuf.count
        let rc = outBuf.withUnsafeMutableBytes { raw -> kern_return_t in
            IOConnectCallStructMethod(
                conn,
                GarnetHdrRefWhiteControl.selHdrRefWhiteGet,
                nil,
                0,
                raw.baseAddress,
                &outSize
            )
        }
        guard rc == KERN_SUCCESS, outSize >= GarnetHdrRefWhiteControl.stateStructSize else {
            return nil
        }
        return GarnetHdrRefWhiteControl.decodeState(outBuf)
    }

    static func applyLive(displayIndex: UInt32, refWhiteNits: Int) throws -> RDNA4HdrRefWhiteStateSnapshot {
        guard let conn = openDriverClient(silent: false) else {
            throw NSError(domain: "garnetctl", code: 1, userInfo: [
                NSLocalizedDescriptionKey: "Failed to connect to GarnetDriver (live HDR reference white requires root/admin and a loaded Garnet.kext)"
            ])
        }
        defer { IOServiceClose(conn) }

        let reqBuf = GarnetHdrRefWhiteControl.encodeRequest(
            displayIndex: displayIndex,
            refWhiteNits: refWhiteNits
        )
        var outBuf = [UInt8](repeating: 0, count: GarnetHdrRefWhiteControl.stateStructSize)
        var outSize = outBuf.count
        let rc = reqBuf.withUnsafeBytes { inRaw -> kern_return_t in
            outBuf.withUnsafeMutableBytes { outRaw -> kern_return_t in
                IOConnectCallStructMethod(
                    conn,
                    GarnetHdrRefWhiteControl.selHdrRefWhiteSet,
                    inRaw.baseAddress,
                    reqBuf.count,
                    outRaw.baseAddress,
                    &outSize
                )
            }
        }
        guard rc == KERN_SUCCESS else {
            throw NSError(domain: "garnetctl", code: 1, userInfo: [
                NSLocalizedDescriptionKey: "kGarnetUcHdrRefWhiteSet failed (0x\(String(UInt32(bitPattern: rc), radix: 16)))"
            ])
        }
        guard outSize >= GarnetHdrRefWhiteControl.stateStructSize,
              let state = GarnetHdrRefWhiteControl.decodeState(outBuf) else {
            throw NSError(domain: "garnetctl", code: 1, userInfo: [
                NSLocalizedDescriptionKey: "Unexpected RDNA4HdrRefWhiteState response size (\(outSize) bytes)"
            ])
        }
        return state
    }
}
