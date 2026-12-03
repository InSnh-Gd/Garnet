import Foundation
#if canImport(GarnetCore)
import GarnetCore
#endif

private final class OpenGLMockRunner: CommandRunning, @unchecked Sendable {
    var launchctlEnv: [String: String] = [:]
    var allowDyldEntitlement: Bool = true
    var selfTestExitCode: Int32 = 0
    var selfTestStdout: String = ""
    var selfTestStderr: String = ""
    var calls: [(exe: String, args: [String])] = []

    func run(_ executable: String, arguments: [String], environment: [String: String]? = nil) -> CommandResult {
        calls.append((executable, arguments))
        if executable == "/bin/launchctl" {
            guard let sub = arguments.first else {
                return CommandResult(exitCode: 0, stdout: "", stderr: "")
            }
            switch sub {
            case "setenv" where arguments.count >= 3:
                launchctlEnv[arguments[1]] = arguments[2]
                return CommandResult(exitCode: 0, stdout: "", stderr: "")
            case "unsetenv" where arguments.count >= 2:
                launchctlEnv.removeValue(forKey: arguments[1])
                return CommandResult(exitCode: 0, stdout: "", stderr: "")
            case "getenv" where arguments.count >= 2:
                let val = launchctlEnv[arguments[1]] ?? ""
                return CommandResult(exitCode: 0, stdout: val.isEmpty ? "" : val + "\n", stderr: "")
            default:
                return CommandResult(exitCode: 0, stdout: "", stderr: "")
            }
        }
        if executable == "/usr/bin/codesign" {
            if arguments.contains("--entitlements") {
                if allowDyldEntitlement {
                    let xml = """
                    <?xml version="1.0" encoding="UTF-8"?>
                    <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
                    <plist version="1.0"><dict>
                    <key>com.apple.security.cs.allow-dyld-environment-variables</key><true/>
                    </dict></plist>
                    """
                    return CommandResult(exitCode: 0, stdout: xml, stderr: "")
                }
                return CommandResult(exitCode: 0, stdout: "", stderr: "")
            }
            return CommandResult(exitCode: 0, stdout: "", stderr: "")
        }
        if executable.hasSuffix("/garnet-gl-test") {
            return CommandResult(exitCode: selfTestExitCode, stdout: selfTestStdout, stderr: selfTestStderr)
        }
        return CommandResult(exitCode: 0, stdout: "", stderr: "")
    }
}

private func writeSyntheticOpenGLApp(at appURL: URL, bundleId: String, execName: String) throws {
    let fm = FileManager.default
    try fm.createDirectory(at: appURL.appendingPathComponent("Contents/MacOS"), withIntermediateDirectories: true)
    let plist = """
    <?xml version="1.0" encoding="UTF-8"?>
    <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
    <plist version="1.0"><dict>
    <key>CFBundleIdentifier</key><string>\(bundleId)</string>
    <key>CFBundleExecutable</key><string>\(execName)</string>
    <key>CFBundleDisplayName</key><string>\(appURL.deletingPathExtension().lastPathComponent)</string>
    </dict></plist>
    """
    try plist.write(to: appURL.appendingPathComponent("Contents/Info.plist"), atomically: true, encoding: .utf8)
    try Data("#!/bin/sh\nexit 0\n".utf8).write(to: appURL.appendingPathComponent("Contents/MacOS/\(execName)"))
}

private func seedWin64Payload(at win64Dir: URL, opengl32Bytes: Data, galliumBytes: Data) throws {
    let fm = FileManager.default
    if fm.fileExists(atPath: win64Dir.path) {
        try fm.removeItem(at: win64Dir)
    }
    try fm.createDirectory(at: win64Dir, withIntermediateDirectories: true)
    let gl32URL = win64Dir.appendingPathComponent("opengl32.dll")
    let wglURL = win64Dir.appendingPathComponent("libgallium_wgl.dll")
    try opengl32Bytes.write(to: gl32URL)
    try galliumBytes.write(to: wglURL)
    let gl32Sha = try PayloadVerifier.sha256Hex(fileURL: gl32URL)
    let wglSha = try PayloadVerifier.sha256Hex(fileURL: wglURL)
    let manifest = "\(gl32Sha)  opengl32.dll\n\(wglSha)  libgallium_wgl.dll\n"
    try manifest.write(to: win64Dir.appendingPathComponent("MANIFEST.sha256"), atomically: true, encoding: .utf8)
}

func runOpenGLRoutingTests(tempRoot: URL, check: (String, Bool) -> Void) throws {
    let fm = FileManager.default
    let root = tempRoot.appendingPathComponent("opengl-routing-sandbox")
    let fakeHome = root.appendingPathComponent("Users/tester")
    try fm.createDirectory(at: fakeHome, withIntermediateDirectories: true)

    let runner = OpenGLMockRunner()
    let env = HostEnvironment(
        sysRoot: root,
        runner: runner,
        effectiveUID: 501,
        userHomeDirectories: ["/Users/tester"]
    )

    // 1. Safe JAVA_TOOL_OPTIONS merge, idempotency, and precision strip
    let userFlags = "-Xmx8G -Dfile.encoding=UTF-8 -Duser.greeting=\"hello world\" -Dorg.lwjgl.opengl.libname=/custom/libGL.dylib"
    let mergedOnce = OpenGLRoutingManager.mergeJavaToolOptions(existing: userFlags)
    let mergedTwice = OpenGLRoutingManager.mergeJavaToolOptions(existing: mergedOnce)
    check("JAVA_TOOL_OPTIONS merge preserves all user flags and appends Garnet's 4 LWJGL tokens",
          mergedOnce.hasPrefix(userFlags + " ")
          && mergedOnce.contains(OpenGLRoutingManager.lwjglContextAPIToken)
          && mergedOnce.contains(OpenGLRoutingManager.lwjglEGLLibToken)
          && mergedOnce.contains(OpenGLRoutingManager.lwjglOpenGLLibToken)
          && mergedOnce.contains(OpenGLRoutingManager.lwjglGLFWLibToken))
    check("JAVA_TOOL_OPTIONS merge is strictly idempotent (zero duplicate tokens)",
          mergedOnce == mergedTwice)

    let strippedUser = OpenGLRoutingManager.stripJavaToolOptions(existing: mergedOnce)
    check("JAVA_TOOL_OPTIONS precision strip removes ONLY Garnet's 4 tokens and keeps custom user flags intact",
          strippedUser == userFlags)

    let onlyGarnet = OpenGLRoutingManager.mergeJavaToolOptions(existing: nil)
    check("JAVA_TOOL_OPTIONS strip returns nil when only Garnet tokens were present",
          onlyGarnet == OpenGLRoutingManager.minecraftArgs()
          && OpenGLRoutingManager.stripJavaToolOptions(existing: onlyGarnet) == nil)

    // 2. LaunchAgent enable (globalLWJGLEnabled default OFF) / global-lwjgl opt-in & off / disable lifecycle preserving user JAVA_TOOL_OPTIONS
    runner.launchctlEnv["JAVA_TOOL_OPTIONS"] = "-Xmx4G -XX:+UseG1GC"
    let enableRes = try OpenGLRoutingManager.enable(env: env)
    let agentURL = env.url(forSystemPath: GarnetPaths.openglEnvAgentPath)
    let agentPlist = try PropertyListSerialization.propertyList(
        from: Data(contentsOf: agentURL),
        options: [],
        format: nil
    ) as? [String: Any]
    check("OpenGL enable writes com.garnet.opengl-env.plist calling garnetctl opengl apply-session-env with globalLWJGLEnabled default OFF",
          enableRes.enabled
          && !enableRes.globalLWJGLEnabled
          && (agentPlist?["Label"] as? String) == GarnetPaths.openglEnvAgentLabel
          && (agentPlist?["ProgramArguments"] as? [String]) == [GarnetPaths.selfContainedCLIPath, "opengl", "apply-session-env"])
    check("OpenGL enable sets GARNET_GL_ZINK=1 without polluting JAVA_TOOL_OPTIONS until global-lwjgl is opted in",
          runner.launchctlEnv["GARNET_GL_ZINK"] == "1"
          && runner.launchctlEnv["JAVA_TOOL_OPTIONS"] == "-Xmx4G -XX:+UseG1GC"
          && !OpenGLRoutingManager.readSessionEnv(env: env).hasGarnetLWJGLTokens)

    // Explicit opt-in merges LWJGL tokens into existing JAVA_TOOL_OPTIONS
    let lwjglOn = try OpenGLRoutingManager.setGlobalLWJGL(enabled: true, env: env)
    check("OpenGL global-lwjgl on merges LWJGL tokens into existing JAVA_TOOL_OPTIONS while preserving user flags",
          lwjglOn.globalLWJGLEnabled
          && (runner.launchctlEnv["JAVA_TOOL_OPTIONS"]?.hasPrefix("-Xmx4G -XX:+UseG1GC ") == true)
          && OpenGLRoutingManager.readSessionEnv(env: env).hasGarnetLWJGLTokens)

    // Re-running applySessionEnv is idempotent
    let beforeApply = runner.launchctlEnv["JAVA_TOOL_OPTIONS"]
    _ = OpenGLRoutingManager.applySessionEnv(env: env)
    check("OpenGL applySessionEnv is idempotent on JAVA_TOOL_OPTIONS",
          runner.launchctlEnv["JAVA_TOOL_OPTIONS"] == beforeApply)

    // global-lwjgl off preserves user JVM flags and GARNET_GL_ZINK=1
    let lwjglOff = try OpenGLRoutingManager.setGlobalLWJGL(enabled: false, env: env)
    check("OpenGL global-lwjgl off strips ONLY Garnet LWJGL tokens and preserves user flags + GARNET_GL_ZINK=1",
          !lwjglOff.globalLWJGLEnabled
          && runner.launchctlEnv["JAVA_TOOL_OPTIONS"] == "-Xmx4G -XX:+UseG1GC"
          && runner.launchctlEnv["GARNET_GL_ZINK"] == "1")

    let lwjglOnAgain = try OpenGLRoutingManager.setGlobalLWJGL(enabled: true, env: env)
    check("OpenGL global-lwjgl on re-applies Garnet LWJGL tokens while preserving user flags",
          lwjglOnAgain.globalLWJGLEnabled
          && (runner.launchctlEnv["JAVA_TOOL_OPTIONS"]?.hasPrefix("-Xmx4G -XX:+UseG1GC ") == true)
          && OpenGLRoutingManager.readSessionEnv(env: env).hasGarnetLWJGLTokens)

    let disableRes = try OpenGLRoutingManager.disable(env: env)
    check("OpenGL disable removes LaunchAgent, unsets GARNET_GL_ZINK, and preserves user JAVA_TOOL_OPTIONS",
          !disableRes.enabled
          && !fm.fileExists(atPath: agentURL.path)
          && runner.launchctlEnv["GARNET_GL_ZINK"] == nil
          && runner.launchctlEnv["JAVA_TOOL_OPTIONS"] == "-Xmx4G -XX:+UseG1GC")

    // When no user flags exist, opt-in enable sets exact 4 tokens and disable unsets JAVA_TOOL_OPTIONS completely
    runner.launchctlEnv.removeAll()
    _ = try OpenGLRoutingManager.enable(env: env, globalLWJGL: true)
    check("OpenGL enable(globalLWJGL: true) from empty JAVA_TOOL_OPTIONS sets exact 4 LWJGL tokens",
          runner.launchctlEnv["JAVA_TOOL_OPTIONS"] == OpenGLRoutingManager.minecraftArgs())
    _ = try OpenGLRoutingManager.disable(env: env)
    check("OpenGL disable unsets JAVA_TOOL_OPTIONS completely when no user tokens remain",
          runner.launchctlEnv["JAVA_TOOL_OPTIONS"] == nil
          && runner.launchctlEnv["GARNET_GL_ZINK"] == nil)

    // 3. Per-app opengl-denylist.json exact C-parser schema & zero .app mutation
    let sampleApp = root.appendingPathComponent("Applications/LegacyGLApp.app")
    try writeSyntheticOpenGLApp(at: sampleApp, bundleId: "com.example.LegacyGL", execName: "LegacyGLBin")
    let origPlistBytes = try Data(contentsOf: sampleApp.appendingPathComponent("Contents/Info.plist"))
    let addRes = try OpenGLRoutingManager.addDenylistTarget(
        sampleApp.path,
        scope: .system,
        env: env,
        timestamp: "2026-12-03T01:02:03Z"
    )
    let rawDenylist = try Data(contentsOf: env.url(forSystemPath: GarnetPaths.openglDenylistPath))
    let rawObj = try JSONSerialization.jsonObject(with: rawDenylist) as? [String: Any]
    let deniedList = rawObj?["denied"] as? [[String: Any]]
    let firstItem = deniedList?.first
    check("opengl-denylist.json matches exact garnet_gl_denylist.c schema (version=1, bundleId/executablePath/basename/addedAt)",
          (rawObj?["version"] as? Int) == 1
          && deniedList?.count == 1
          && (firstItem?["bundleId"] as? String) == "com.example.LegacyGL"
          && (firstItem?["executablePath"] as? String) == sampleApp.appendingPathComponent("Contents/MacOS/LegacyGLBin").path
          && (firstItem?["basename"] as? String) == "LegacyGLBin"
          && (firstItem?["addedAt"] as? String) == "2026-12-03T01:02:03Z"
          && addRes.entry.bundleId == "com.example.LegacyGL")
    check("Adding .app to opengl-denylist.json never modifies the .app bundle",
          origPlistBytes == (try Data(contentsOf: sampleApp.appendingPathComponent("Contents/Info.plist"))))

    var rejectedWS = false
    do {
        _ = try OpenGLRoutingManager.addDenylistTarget("com.apple.WindowServer", scope: .system, env: env)
    } catch {
        rejectedWS = true
    }
    check("OpenGL denylist rejects protected WindowServer target", rejectedWS)

    _ = try OpenGLRoutingManager.addDenylistTarget("com.user.OldGLTool", scope: .user, env: env)
    let mergedGLDeny = try OpenGLRoutingManager.loadDenylist(scope: .merged, env: env)
    check("OpenGL denylist merges system and user scopes",
          mergedGLDeny.count == 2
          && mergedGLDeny.contains(where: { $0.bundleId == "com.example.LegacyGL" })
          && mergedGLDeny.contains(where: { $0.bundleId == "com.user.OldGLTool" }))
    let remGL = try OpenGLRoutingManager.removeDenylistTarget("com.user.OldGLTool", scope: .user, env: env)
    check("OpenGL denylist remove deletes matching entry cleanly",
          remGL.removed == 1 && remGL.entries.isEmpty)

    // 4. Self-test binary invocation & parser
    let missingSelfTest = OpenGLRoutingManager.runSelfTest(onscreen: false, env: env)
    check("OpenGL self-test fails closed when garnet-gl-test binary is missing",
          !missingSelfTest.passed && missingSelfTest.exitCode == 127)

    let glDir = env.url(forSystemPath: GarnetPaths.openglRootDir)
    try fm.createDirectory(at: glDir, withIntermediateDirectories: true)
    try Data("gallium-fixture\n".utf8).write(to: glDir.appendingPathComponent("libgallium-27.1.0-devel.dylib"))
    let dynStatus = OpenGLRoutingManager.collectStatus(env: env)
    let discoveredName = try OpenGLRoutingManager.discoverSingleGalliumDylibName(inDirectory: glDir)
    check("OpenGL runtime discovers arbitrary libgallium-*.dylib version dynamically",
          dynStatus.galliumInstalled && discoveredName == "libgallium-27.1.0-devel.dylib")
    let testBin = env.url(forSystemPath: GarnetPaths.openglTestBinPath)
    try Data("#!/bin/sh\nexit 0\n".utf8).write(to: testBin)
    runner.selfTestExitCode = 0
    runner.selfTestStdout = """
    GL_VENDOR=Mesa
    GL_VERSION=4.6 (Core Profile) Mesa 27.0.0-devel
    GL_RENDERER=zink Vulkan 1.4 (AMD Radeon RDNA4 (RADV GFX1200))
    COMPUTE=PASS
    SSBO=PASS
    """
    let passSelfTest = OpenGLRoutingManager.runSelfTest(onscreen: false, env: env)
    check("OpenGL self-test parses GL 4.6 version, Zink renderer, compute=PASS, and ssbo=PASS",
          passSelfTest.passed
          && passSelfTest.glVersion == "4.6 (Core Profile) Mesa 27.0.0-devel"
          && (passSelfTest.glRenderer?.contains("zink Vulkan 1.4") == true)
          && passSelfTest.computePassed
          && passSelfTest.ssboPassed)

    runner.selfTestStdout = "GL_VERSION=4.1 Metal - 90\nCOMPUTE=FAIL\nSSBO=FAIL\n"
    let failSelfTest = OpenGLRoutingManager.runSelfTest(onscreen: false, env: env)
    check("OpenGL self-test rejects OpenGL 4.1 fallback or compute/SSBO failure",
          !failSelfTest.passed && !failSelfTest.computePassed && !failSelfTest.ssboPassed)

    // 5. Wine / CrossOver --opengl46 bottle integration: SHA-256 verification, tamper refusal, backup, WINEDLLOVERRIDES, undo
    let win64Dir = env.url(forSystemPath: GarnetPaths.openglWin64Dir)
    let zinkGl32Bytes = Data("MESA-WGL-ZINK-OPENGL32-DLL\n".utf8)
    let zinkWglBytes = Data("MESA-WGL-ZINK-LIBGALLIUM-DLL\n".utf8)
    try seedWin64Payload(at: win64Dir, opengl32Bytes: zinkGl32Bytes, galliumBytes: zinkWglBytes)

    // Create synthetic CrossOver.app + CrossOver bottle with pre-existing opengl32.dll and WINEDLLOVERRIDES
    let fakeCX = root.appendingPathComponent("Applications/CrossOver.app")
    let cxShared = fakeCX.appendingPathComponent("Contents/SharedSupport/CrossOver")
    try fm.createDirectory(at: cxShared.appendingPathComponent("bin"), withIntermediateDirectories: true)
    try fm.createDirectory(at: cxShared.appendingPathComponent("lib64"), withIntermediateDirectories: true)
    try Data("loader\n".utf8).write(to: cxShared.appendingPathComponent("bin/wineloader"))
    try Data("mvk\n".utf8).write(to: cxShared.appendingPathComponent("lib64/libMoltenVK.dylib"))

    let cxBottle = fakeHome.appendingPathComponent("Library/Application Support/CrossOver/Bottles/GL46Game")
    let cxSys32 = cxBottle.appendingPathComponent("drive_c/windows/system32")
    try fm.createDirectory(at: cxSys32, withIntermediateDirectories: true)
    let origGl32Bytes = Data("WINE-BUILTIN-OPENGL32-ORIGINAL\n".utf8)
    try origGl32Bytes.write(to: cxSys32.appendingPathComponent("opengl32.dll"))
    let origConf = """
    [Bottle]
    "Template" = "win10_64"

    [EnvironmentVariables]
    "CX_GRAPHICS_BACKEND" = "wine"
    "WINEDLLOVERRIDES" = "d3d11=n,b;dxgi=n"
    """
    try origConf.write(to: cxBottle.appendingPathComponent("cxbottle.conf"), atomically: true, encoding: .utf8)

    // 5a. Tampered opengl32.dll in /Library/Vulkan/gl/win64 MUST fail closed without mutating bottle
    try Data("TAMPERED-BYTES\n".utf8).write(to: win64Dir.appendingPathComponent("opengl32.dll"))
    var tamperRejected = false
    do {
        _ = try VulkanRoutingManager.enableBottle(nameOrPath: "GL46Game", enableOpenGL46: true, env: env)
    } catch {
        tamperRejected = true
    }
    check("Wine --opengl46 fails closed on win64 MANIFEST.sha256 tamper without touching bottle",
          tamperRejected
          && (try? Data(contentsOf: cxSys32.appendingPathComponent("opengl32.dll"))) == origGl32Bytes
          && !fm.fileExists(atPath: cxSys32.appendingPathComponent("libgallium_wgl.dll").path))

    // 5b. Symlinked opengl32.dll in win64 MUST fail closed
    try fm.removeItem(at: win64Dir.appendingPathComponent("opengl32.dll"))
    try fm.createSymbolicLink(
        atPath: win64Dir.appendingPathComponent("opengl32.dll").path,
        withDestinationPath: "/etc/hosts"
    )
    var symlinkRejected = false
    do {
        _ = try OpenGLRoutingManager.verifyWin64Manifest(env: env)
    } catch {
        symlinkRejected = true
    }
    check("win64 MANIFEST.sha256 verifier refuses symlinked DLLs", symlinkRejected)

    // Restore valid win64 payload
    try seedWin64Payload(at: win64Dir, opengl32Bytes: zinkGl32Bytes, galliumBytes: zinkWglBytes)

    // 5c. Valid enableBottle(--opengl46) backs up opengl32.dll, stages both DLLs, and merges WINEDLLOVERRIDES
    let glEnableRes = try VulkanRoutingManager.enableBottle(nameOrPath: "GL46Game", enableOpenGL46: true, env: env)
    let updatedConf = try String(contentsOf: cxBottle.appendingPathComponent("cxbottle.conf"), encoding: .utf8)
    let mergedOverrides = VulkanRoutingManager.readCxBottleEnvValue(updatedConf, key: "WINEDLLOVERRIDES")
    check("Wine --opengl46 backs up original opengl32.dll, stages WGL Zink DLLs, and merges opengl32=n,b preserving existing WINEDLLOVERRIDES",
          glEnableRes.opengl46Enabled
          && (try? Data(contentsOf: cxSys32.appendingPathComponent("opengl32.dll"))) == zinkGl32Bytes
          && (try? Data(contentsOf: cxSys32.appendingPathComponent("libgallium_wgl.dll"))) == zinkWglBytes
          && (try? Data(contentsOf: cxSys32.appendingPathComponent("opengl32.dll.garnet-orig"))) == origGl32Bytes
          && mergedOverrides == "d3d11=n,b;dxgi=n;opengl32=n,b")

    let runPlan = try VulkanRoutingManager.prepareBottleRun(nameOrPath: "GL46Game", commandArgs: ["glmark.exe"], env: env)
    check("prepareBottleRun includes WINEDLLOVERRIDES=opengl32=n,b when bottle OpenGL 4.6 is enabled",
          runPlan.environment["WINEDLLOVERRIDES"] == "opengl32=n,b")

    // 5d. Toggle OpenGL 4.6 OFF while keeping Vulkan bottle active
    let glOffRes = try VulkanRoutingManager.setBottleOpenGL46(nameOrPath: "GL46Game", enabled: false, env: env)
    let confAfterOff = try String(contentsOf: cxBottle.appendingPathComponent("cxbottle.conf"), encoding: .utf8)
    let overridesAfterOff = VulkanRoutingManager.readCxBottleEnvValue(confAfterOff, key: "WINEDLLOVERRIDES")
    check("setBottleOpenGL46(false) restores original opengl32.dll, removes libgallium_wgl.dll, and strips only opengl32=n,b",
          !glOffRes.opengl46Enabled
          && (try? Data(contentsOf: cxSys32.appendingPathComponent("opengl32.dll"))) == origGl32Bytes
          && !fm.fileExists(atPath: cxSys32.appendingPathComponent("opengl32.dll.garnet-orig").path)
          && !fm.fileExists(atPath: cxSys32.appendingPathComponent("libgallium_wgl.dll").path)
          && overridesAfterOff == "d3d11=n,b;dxgi=n")

    // 5e. Re-enable --opengl46, then full undoBottle restores cxbottle.conf and DLLs 100%
    _ = try VulkanRoutingManager.enableBottle(nameOrPath: "GL46Game", enableOpenGL46: true, env: env)
    _ = try VulkanRoutingManager.undoBottle(nameOrPath: "GL46Game", env: env)
    let restoredConf = try String(contentsOf: cxBottle.appendingPathComponent("cxbottle.conf"), encoding: .utf8)
    check("undoBottle restores original opengl32.dll, removes libgallium_wgl.dll, and restores original cxbottle.conf",
          restoredConf == origConf
          && (try? Data(contentsOf: cxSys32.appendingPathComponent("opengl32.dll"))) == origGl32Bytes
          && !fm.fileExists(atPath: cxSys32.appendingPathComponent("opengl32.dll.garnet-orig").path)
          && !fm.fileExists(atPath: cxSys32.appendingPathComponent("libgallium_wgl.dll").path))

    // 5f. Whisky bottle with NO pre-existing opengl32.dll + uninstall auto-cleanup
    let whiskyBottle = fakeHome.appendingPathComponent("Library/Containers/com.isaacmarovitz.Whisky/Bottles/WhiskyGL")
    try fm.createDirectory(at: whiskyBottle.appendingPathComponent("drive_c/windows/system32"), withIntermediateDirectories: true)
    _ = try VulkanRoutingManager.enableBottle(nameOrPath: "WhiskyGL", enableOpenGL46: true, env: env)
    let wSys32 = whiskyBottle.appendingPathComponent("drive_c/windows/system32")
    check("Whisky --opengl46 stages both DLLs without needing a pre-existing opengl32.dll",
          fm.fileExists(atPath: wSys32.appendingPathComponent("opengl32.dll").path)
          && fm.fileExists(atPath: wSys32.appendingPathComponent("libgallium_wgl.dll").path)
          && !fm.fileExists(atPath: wSys32.appendingPathComponent("opengl32.dll.garnet-orig").path))

    // 6. Uninstall cleanup strips Garnet LWJGL tokens preserving user flags + undoes managed bottles
    runner.launchctlEnv["JAVA_TOOL_OPTIONS"] = "-Xmx6G " + OpenGLRoutingManager.minecraftArgs()
    runner.launchctlEnv["GARNET_GL_ZINK"] = "1"
    _ = VulkanRoutingManager.performUninstallCleanup(env: env, dryRun: false)
    _ = OpenGLRoutingManager.performUninstallCleanup(env: env, dryRun: false)
    check("Uninstall cleanup restores Whisky bottle DLLs and preserves user JAVA_TOOL_OPTIONS while unsetting GARNET_GL_ZINK",
          !fm.fileExists(atPath: wSys32.appendingPathComponent("opengl32.dll").path)
          && !fm.fileExists(atPath: wSys32.appendingPathComponent("libgallium_wgl.dll").path)
          && runner.launchctlEnv["JAVA_TOOL_OPTIONS"] == "-Xmx6G"
          && runner.launchctlEnv["GARNET_GL_ZINK"] == nil)
}
