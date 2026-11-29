import Foundation
#if canImport(Darwin)
import Darwin
#else
import Glibc
#endif

public struct VideoToolboxLaunch {
    public let arguments: [String]
    public let insertLibraries: String?
    public let optIn: Bool

    public static func prepare(_ args: [String], environment: [String: String],
                               bridgePath: String = GarnetPaths.videoToolboxBridgePath) throws -> Self {
        guard args.count >= 2, args.first == "--", !args[1].isEmpty else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Usage: garnetctl vt-run -- <command> [args...]"
            ])
        }
        let optIn = environment["GARNET_NO_VT"] != "1"
        var libraries = (environment["DYLD_INSERT_LIBRARIES"] ?? "").split(separator: ":")
            .map(String.init).filter { $0 != bridgePath }
        if optIn {
            let files = FileManager.default
            let type = (try? files.attributesOfItem(atPath: bridgePath))?[.type] as? FileAttributeType
            guard type == .typeRegular, files.isReadableFile(atPath: bridgePath) else {
                throw NSError(domain: "garnetctl", code: 1, userInfo: [
                    NSLocalizedDescriptionKey: "VideoToolbox bridge unavailable at \(bridgePath)"
                ])
            }
            libraries.insert(bridgePath, at: 0)
        }
        return Self(arguments: Array(args.dropFirst()),
                    insertLibraries: libraries.isEmpty ? nil : libraries.joined(separator: ":"), optIn: optIn)
    }

    public func execute() throws -> Never {
        var argv: [UnsafeMutablePointer<CChar>?] = []
        defer { for arg in argv { free(arg) } }
        for argument in arguments {
            guard let arg = strdup(argument) else { throw NSError(domain: NSPOSIXErrorDomain, code: Int(ENOMEM)) }
            argv.append(arg)
        }
        argv.append(nil)

        let result = insertLibraries.map { setenv("DYLD_INSERT_LIBRARIES", $0, 1) } ?? unsetenv("DYLD_INSERT_LIBRARIES")
        if result != 0 { throw NSError(domain: NSPOSIXErrorDomain, code: Int(errno)) }
        if (optIn ? setenv("GARNET_VT", "1", 1) : unsetenv("GARNET_VT")) != 0 {
            throw NSError(domain: NSPOSIXErrorDomain, code: Int(errno))
        }
        let launchError = argv.withUnsafeMutableBufferPointer { buffer in
            _ = execvp(buffer[0]!, buffer.baseAddress!)
            return errno
        }
        throw NSError(domain: NSPOSIXErrorDomain, code: Int(launchError), userInfo: [
            NSLocalizedDescriptionKey: "Cannot execute \(arguments[0]): \(String(cString: strerror(launchError)))"
        ])
    }
}
