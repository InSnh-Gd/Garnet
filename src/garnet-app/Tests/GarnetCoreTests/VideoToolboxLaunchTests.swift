import Foundation
#if canImport(GarnetCore)
import GarnetCore
#endif

func runVideoToolboxLaunchChildIfRequested() throws {
    guard CommandLine.arguments.dropFirst().first == "--test-vt-exec" else { return }
    try VideoToolboxLaunch.prepare(
        ["--", "/bin/sh", "-c", "test -z \"${GARNET_VT-}\" && test -z \"${DYLD_INSERT_LIBRARIES-}\" && exit 37"],
        environment: ProcessInfo.processInfo.environment
    ).execute()
}

func runVideoToolboxLaunchTests(tempRoot: URL, check: (String, Bool) -> Void) throws {
    let bridge = tempRoot.appendingPathComponent("libgarnetvt.dylib")
    let command = ["--", "ffmpeg", "-i", "input with spaces.mov"]
    let inherited = ["DYLD_INSERT_LIBRARIES": "/custom/other.dylib:\(bridge.path)"]

    let missing = try? VideoToolboxLaunch.prepare(command, environment: inherited, bridgePath: bridge.path)
    check("vt-run refuses to launch when the bridge is absent", missing == nil)
    try Data().write(to: bridge)

    let enabled = try VideoToolboxLaunch.prepare(command, environment: inherited, bridgePath: bridge.path)
    check("vt-run preserves argument boundaries and prepends the bridge once",
          enabled.arguments == Array(command.dropFirst()) && enabled.optIn &&
          enabled.insertLibraries == "\(bridge.path):/custom/other.dylib")

    try FileManager.default.removeItem(at: bridge)
    var disabledEnv = inherited
    disabledEnv["GARNET_NO_VT"] = "1"
    let disabled = try VideoToolboxLaunch.prepare(command, environment: disabledEnv, bridgePath: bridge.path)
    check("vt-run honors the kill switch even when the bridge is absent",
          !disabled.optIn && disabled.insertLibraries == "/custom/other.dylib")

    let child = Process()
    child.executableURL = URL(fileURLWithPath: CommandLine.arguments[0]).standardizedFileURL
    child.arguments = ["--test-vt-exec"]
    var environment = ProcessInfo.processInfo.environment
    environment["GARNET_NO_VT"] = "1"
    environment["GARNET_VT"] = "1"
    environment.removeValue(forKey: "DYLD_INSERT_LIBRARIES")
    child.environment = environment
    try child.run()
    child.waitUntilExit()
    check("vt-run passes through the target exit status", child.terminationReason == .exit && child.terminationStatus == 37)
}
