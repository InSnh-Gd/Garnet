import SwiftUI
import AppKit
import UniformTypeIdentifiers
#if canImport(GarnetCore)
import GarnetCore
#endif

struct VulkanRoutingView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var manualDenyTarget: String = ""
    @State private var manualOpenGLDenyTarget: String = ""

    var body: some View {
        VStack(spacing: 0) {
            HStack {
                VStack(alignment: .leading, spacing: 4) {
                    Text("Native Vulkan & OpenGL 4.6 Routing")
                        .font(.title2).bold()
                    Text("Zero-modification RADV Vulkan 1.4 and Mesa 27 Zink OpenGL 4.6 routing for macOS apps, Minecraft/LWJGL 3, and Wine/CrossOver")
                        .font(.subheadline)
                        .foregroundColor(.secondary)
                }
                Spacer()
                Button("Refresh") { model.refreshAll() }
                    .disabled(model.isBusy)
            }
            .padding(.horizontal, 20)
            .padding(.vertical, 14)
            Divider()

            Form {
                if let advisory = model.vulkanStatus?.steamRestartAdvisory {
                    Section {
                        HStack(alignment: .top, spacing: 8) {
                            Image(systemName: "exclamationmark.triangle.fill")
                                .foregroundColor(.orange)
                            VStack(alignment: .leading, spacing: 2) {
                                Text("Steam Restart Required")
                                    .font(.caption).bold()
                                    .foregroundColor(.orange)
                                Text(advisory)
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }
                        }
                    }
                }

                Section("Global Native Vulkan Routing") {
                    let isEnabled = model.vulkanStatus?.globalRoutingEnabled ?? false
                    Toggle(
                        "Enable Global Native Vulkan Routing (Zero .app Mutation)",
                        isOn: Binding(
                            get: { isEnabled },
                            set: { model.setVulkanGlobalRoutingEnabled($0) }
                        )
                    )
                    .disabled(model.isBusy)

                    Text("Sets session VK_DRIVER_FILES, VK_ICD_FILENAMES, and LIBVULKAN_PATH via /Library/LaunchAgents/com.garnet.vulkan-env.plist. Third-party .app bundles and code signatures are never modified.")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    if let st = model.vulkanStatus {
                        HStack(spacing: 12) {
                            statusPill("ICD Manifest", ok: st.icdManifestInstalled && st.icdManifestValid)
                            statusPill("libvulkan.1.dylib", ok: st.loaderInstalled)
                            statusPill("MoltenVK Bridge", ok: st.mvkBridgeInstalled)
                            statusPill("Session Env", ok: st.sessionEnv.isRoutingActive)
                        }
                        if let api = st.icdManifestAPIVersion {
                            Text("Active ICD API version: \(api) | LaunchAgent: \(st.launchAgentInstalled ? "installed" : "not installed")")
                                .font(.caption2)
                                .foregroundColor(.secondary)
                        }
                    }

                    if !model.vulkanActionMessage.isEmpty {
                        Text(model.vulkanActionMessage)
                            .font(.caption)
                            .foregroundColor(model.vulkanActionFailed ? .red : .green)
                            .textSelection(.enabled)
                    }
                }

                Section("WSI Present Mode") {
                    Picker("Present Mode", selection: $model.selectedVulkanWSIMode) {
                        ForEach(VulkanWSIPresentMode.allCases, id: \.self) { mode in
                            Text(mode.displayName).tag(mode)
                        }
                    }
                    .disabled(model.isBusy)

                    HStack(alignment: .center, spacing: 8) {
                        if model.selectedVulkanWSIMode.isExperimental {
                            Text("Experimental")
                                .font(.caption2.weight(.semibold))
                                .padding(.horizontal, 6)
                                .padding(.vertical, 2)
                                .background(Color.orange.opacity(0.18))
                                .foregroundColor(.orange)
                                .cornerRadius(4)
                        }
                        Text(model.selectedVulkanWSIMode.shortDescription)
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }

                    if model.selectedVulkanWSIMode.isExperimental {
                        Text("Warning: vram-shadow is an experimental opt-in path (default OFF) requiring Full-BAR and at least 512 MiB free VRAM. Switch back to auto or metal if you observe screen-capture issues or frame drops.")
                            .font(.caption2)
                            .foregroundColor(.orange)
                    }

                    HStack {
                        Button("Apply WSI Present Mode") {
                            model.applyVulkanWSIMode(model.selectedVulkanWSIMode)
                        }
                        .disabled(model.isBusy || model.selectedVulkanWSIMode == model.vulkanStatus?.wsiPresentMode)
                        Spacer()
                    }
                }

                Section("Per-App MoltenVK Opt-Out (Vulkan Denylist)") {
                    Text("Listed apps bypass native RADV in-driver and transparently delegate to their bundled MoltenVK without modifying the .app bundle. GarnetMetal remains recursion-safe.")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    FileDropRow(
                        systemImage: "hand.raised.circle",
                        message: "Drop an .app bundle here, or choose one to opt out back to MoltenVK",
                        buttonTitle: "Choose .app…",
                        disabled: model.isBusy,
                        onPick: pickAppForDenylist,
                        onDropURL: { model.addVulkanDenylistTarget($0.path) }
                    )

                    HStack {
                        TextField("Bundle ID, app path, or executable name", text: $manualDenyTarget)
                            .textFieldStyle(.roundedBorder)
                        Button("Add Opt-Out") {
                            let value = manualDenyTarget
                            manualDenyTarget = ""
                            model.addVulkanDenylistTarget(value)
                        }
                        .disabled(model.isBusy || manualDenyTarget.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
                    }

                    let entries = model.vulkanStatus?.denylistEntries ?? []
                    if entries.isEmpty {
                        Text("No apps opted out. All Cat 1 and Cat 1.5 Vulkan apps use native RADV when global routing is enabled.")
                            .font(.caption)
                            .foregroundColor(.secondary)
                    } else {
                        ForEach(entries) { entry in
                            HStack(alignment: .center, spacing: 8) {
                                VStack(alignment: .leading, spacing: 2) {
                                    Text(entry.displayLabel)
                                        .fontWeight(.medium)
                                    if !entry.executablePath.isEmpty {
                                        Text(entry.executablePath)
                                            .font(.caption2)
                                            .foregroundColor(.secondary)
                                            .lineLimit(1)
                                            .truncationMode(.middle)
                                    }
                                }
                                Spacer()
                                Button("Remove Opt-Out", role: .destructive) {
                                    model.removeVulkanDenylistEntry(entry)
                                }
                                .buttonStyle(.borderless)
                                .controlSize(.small)
                                .disabled(model.isBusy)
                            }
                        }
                    }
                }

                Section("Steam & Emulator Diagnostics (Read-Only)") {
                    HStack {
                        Button {
                            model.scanVulkanApps()
                        } label: {
                            Label("Scan Installed Apps (Read-Only)", systemImage: "magnifyingglass")
                        }
                        .disabled(model.isBusy || model.isScanningVulkanApps)

                        if model.isScanningVulkanApps {
                            ProgressView()
                                .controlSize(.small)
                        }
                        Spacer()
                    }

                    if let scan = model.vulkanScanReport {
                        if scan.apps.isEmpty {
                            Text("No Vulkan-linked Steam games or emulators detected in scanned locations.")
                                .font(.caption)
                                .foregroundColor(.secondary)
                        } else {
                            ForEach(scan.apps) { app in
                                VStack(alignment: .leading, spacing: 4) {
                                    HStack {
                                        Text(app.name)
                                            .fontWeight(.medium)
                                        Text(app.category.displayName)
                                            .font(.caption2.weight(.semibold))
                                            .padding(.horizontal, 6)
                                            .padding(.vertical, 2)
                                            .background(categoryColor(app.category).opacity(0.16))
                                            .foregroundColor(categoryColor(app.category))
                                            .cornerRadius(4)
                                        Spacer()
                                        if app.category == .cat1LibVulkan || app.category == .cat15LibVulkanPath {
                                            if app.isDenylisted {
                                                Text("Opted Out (MoltenVK)")
                                                    .font(.caption2)
                                                    .foregroundColor(.orange)
                                            } else {
                                                Button("Opt Out to MoltenVK") {
                                                    model.addVulkanDenylistTarget(app.appPath)
                                                }
                                                .controlSize(.small)
                                                .disabled(model.isBusy)
                                            }
                                        }
                                    }
                                    Text(app.routingSummary)
                                        .font(.caption2)
                                        .foregroundColor(.secondary)
                                    Text(app.appPath)
                                        .font(.caption2)
                                        .foregroundColor(.secondary)
                                        .lineLimit(1)
                                        .truncationMode(.middle)
                                }
                                .padding(.vertical, 2)
                            }
                        }
                    } else {
                        Text("Inspects Steam libraries and installed emulators read-only via Mach-O LC_LOAD_DYLIB without touching any .app bundle.")
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }
                }

                Section("OpenGL 4.6 (Mesa 27 Zink)") {
                    let glEnabled = model.openglStatus?.enabled ?? false
                    let lwjglEnabled = model.openglStatus?.globalLWJGLEnabled ?? true

                    Toggle(
                        "Enable OpenGL 4.6 Zink Runtime (/Library/Vulkan/gl)",
                        isOn: Binding(
                            get: { glEnabled },
                            set: { model.setOpenGLEnabled($0) }
                        )
                    )
                    .disabled(model.isBusy)

                    Toggle(
                        "Global LWJGL 3 Auto-Routing (JAVA_TOOL_OPTIONS, Default ON)",
                        isOn: Binding(
                            get: { lwjglEnabled },
                            set: { model.setOpenGLGlobalLWJGLEnabled($0) }
                        )
                    )
                    .disabled(model.isBusy)

                    Text("Merges only inert -Dorg.lwjgl.* properties into JAVA_TOOL_OPTIONS while preserving all existing user JVM options. Unlocks OpenGL 4.6 (Sodium, Iris, Distant Horizons) without modifying any launcher.")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    if let gl = model.openglStatus {
                        HStack(spacing: 8) {
                            statusPill("libEGL.1", ok: gl.eglInstalled)
                            statusPill("Gallium Zink", ok: gl.galliumInstalled)
                            statusPill("libGLESv2.2", ok: gl.glesv2Installed)
                            statusPill("libGLzink", ok: gl.glZinkShimInstalled)
                            statusPill("GLFW 3.4", ok: gl.glfwInstalled)
                            statusPill("Win64 WGL", ok: gl.win64WGLInstalled && gl.win64ManifestValid)
                        }
                        Text("LaunchAgent: \(gl.launchAgentInstalled ? "installed" : "not installed") | Session GARNET_GL_ZINK: \(gl.sessionEnv.garnetGLZink ?? "unset") | LWJGL Tokens Active: \(gl.sessionEnv.hasGarnetLWJGLTokens ? "yes" : "no")")
                            .font(.caption2)
                            .foregroundColor(.secondary)
                    }

                    HStack(spacing: 10) {
                        Button {
                            model.copyMinecraftJVMArgs()
                        } label: {
                            Label("Copy Minecraft JVM Args", systemImage: "doc.on.doc")
                        }
                        .disabled(model.isBusy)

                        Button {
                            model.runOpenGLSelfTest(onscreen: false)
                        } label: {
                            Label("Run GL 4.6 Self-Test", systemImage: "checkmark.shield")
                        }
                        .disabled(model.isBusy || model.isRunningOpenGLSelfTest)

                        if model.isRunningOpenGLSelfTest {
                            ProgressView()
                                .controlSize(.small)
                        }
                        Spacer()
                    }

                    Text(OpenGLRoutingManager.minecraftArgs())
                        .font(.system(.caption2, design: .monospaced))
                        .foregroundColor(.secondary)
                        .textSelection(.enabled)

                    if let testRes = model.openglSelfTestResult {
                        VStack(alignment: .leading, spacing: 2) {
                            Text(testRes.summary)
                                .font(.caption)
                                .foregroundColor(testRes.passed ? .green : .red)
                                .textSelection(.enabled)
                            if let ver = testRes.glVersion {
                                Text("GL_VERSION: \(ver)")
                                    .font(.caption2)
                                    .foregroundColor(.secondary)
                            }
                            if let rend = testRes.glRenderer {
                                Text("GL_RENDERER: \(rend)")
                                    .font(.caption2)
                                    .foregroundColor(.secondary)
                            }
                            Text("Compute Shader: \(testRes.computePassed ? "PASS" : "FAIL") | SSBO Readback: \(testRes.ssboPassed ? "PASS" : "FAIL")")
                                .font(.caption2)
                                .foregroundColor(.secondary)
                        }
                    }

                    if !model.openglActionMessage.isEmpty {
                        Text(model.openglActionMessage)
                            .font(.caption)
                            .foregroundColor(model.openglActionFailed ? .red : .green)
                            .textSelection(.enabled)
                    }
                }

                Section("Per-App Apple OpenGL 4.1 Fallback (OpenGL Denylist)") {
                    Text("Listed apps bypass Zink OpenGL 4.6 in libglfw.3.dylib and libGLzink.dylib and fall back to native Apple OpenGL 4.1 without modifying the .app bundle.")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    FileDropRow(
                        systemImage: "hand.raised.circle",
                        message: "Drop an .app bundle here, or choose one to fall back to Apple OpenGL 4.1",
                        buttonTitle: "Choose .app…",
                        disabled: model.isBusy,
                        onPick: pickAppForOpenGLDenylist,
                        onDropURL: { model.addOpenGLDenylistTarget($0.path) }
                    )

                    HStack {
                        TextField("Bundle ID, app path, or executable name", text: $manualOpenGLDenyTarget)
                            .textFieldStyle(.roundedBorder)
                        Button("Add Fallback") {
                            let value = manualOpenGLDenyTarget
                            manualOpenGLDenyTarget = ""
                            model.addOpenGLDenylistTarget(value)
                        }
                        .disabled(model.isBusy || manualOpenGLDenyTarget.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
                    }

                    let glEntries = model.openglStatus?.denylistEntries ?? []
                    if glEntries.isEmpty {
                        Text("No apps in the OpenGL fallback denylist. LWJGL 3 and GLFW Zink apps use OpenGL 4.6.")
                            .font(.caption)
                            .foregroundColor(.secondary)
                    } else {
                        ForEach(glEntries) { entry in
                            HStack(alignment: .center, spacing: 8) {
                                VStack(alignment: .leading, spacing: 2) {
                                    Text(entry.displayLabel)
                                        .fontWeight(.medium)
                                    if !entry.executablePath.isEmpty {
                                        Text(entry.executablePath)
                                            .font(.caption2)
                                            .foregroundColor(.secondary)
                                            .lineLimit(1)
                                            .truncationMode(.middle)
                                    }
                                }
                                Spacer()
                                Button("Remove Fallback", role: .destructive) {
                                    model.removeOpenGLDenylistEntry(entry)
                                }
                                .buttonStyle(.borderless)
                                .controlSize(.small)
                                .disabled(model.isBusy)
                            }
                        }
                    }
                }

                Section("CrossOver & Wine Bottles (Zero CrossOver.app Mutation)") {
                    let bottles = model.vulkanStatus?.bottles ?? []
                    let win64Ready = (model.openglStatus?.win64WGLInstalled == true) && (model.openglStatus?.win64ManifestValid == true)
                    if bottles.isEmpty {
                        Text("No CrossOver, Sikarugir, Kegworks, or Whisky bottles detected.")
                            .font(.caption)
                            .foregroundColor(.secondary)
                    } else {
                        ForEach(bottles) { bottle in
                            VStack(alignment: .leading, spacing: 4) {
                                HStack {
                                    VStack(alignment: .leading, spacing: 2) {
                                        Text(bottle.name)
                                            .fontWeight(.medium)
                                        let strategyLabel = (bottle.activeStrategy ?? bottle.recommendedStrategy).displayName
                                        Text("\(bottle.engine.rawValue) — \(strategyLabel)")
                                            .font(.caption2)
                                            .foregroundColor(.secondary)
                                    }
                                    Spacer()
                                    if bottle.opengl46Enabled {
                                        Text("OpenGL 4.6")
                                            .font(.caption2.weight(.semibold))
                                            .padding(.horizontal, 6)
                                            .padding(.vertical, 2)
                                            .background(Color.blue.opacity(0.16))
                                            .foregroundColor(.blue)
                                            .cornerRadius(4)
                                    }
                                    if bottle.enabled {
                                        Text("Active")
                                            .font(.caption2.weight(.semibold))
                                            .padding(.horizontal, 6)
                                            .padding(.vertical, 2)
                                            .background(Color.green.opacity(0.16))
                                            .foregroundColor(.green)
                                            .cornerRadius(4)
                                        Button("Undo Bottle Override", role: .destructive) {
                                            model.undoVulkanBottle(bottle)
                                        }
                                        .controlSize(.small)
                                        .disabled(model.isBusy)
                                    } else {
                                        Button("Enable Direct RADV") {
                                            model.enableVulkanBottle(bottle)
                                        }
                                        .buttonStyle(.borderedProminent)
                                        .controlSize(.small)
                                        .disabled(model.isBusy)
                                    }
                                }
                                Toggle(
                                    "Windows OpenGL 4.6 (WGL Zink opengl32.dll)",
                                    isOn: Binding(
                                        get: { bottle.opengl46Enabled },
                                        set: { model.setVulkanBottleOpenGL46(bottle, enabled: $0) }
                                    )
                                )
                                .font(.caption)
                                .disabled(model.isBusy || (!bottle.opengl46Enabled && !win64Ready))
                                Text(bottle.detail)
                                    .font(.caption2)
                                    .foregroundColor(.secondary)
                            }
                            .padding(.vertical, 2)
                        }
                    }
                }
            }
            .formStyle(.grouped)
        }
    }

    private func pickAppForOpenGLDenylist() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.treatsFilePackagesAsDirectories = false
        panel.allowedContentTypes = [UTType.applicationBundle, UTType.unixExecutable]
        panel.prompt = "Add Fallback"
        if panel.runModal() == .OK, let url = panel.url {
            model.addOpenGLDenylistTarget(url.path)
        }
    }

    private func pickAppForDenylist() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.treatsFilePackagesAsDirectories = false
        panel.allowedContentTypes = [UTType.applicationBundle, UTType.unixExecutable]
        panel.prompt = "Opt Out"
        if panel.runModal() == .OK, let url = panel.url {
            model.addVulkanDenylistTarget(url.path)
        }
    }

    private func statusPill(_ title: String, ok: Bool) -> some View {
        HStack(spacing: 4) {
            Image(systemName: ok ? "checkmark.circle.fill" : "minus.circle")
                .foregroundColor(ok ? .green : .secondary)
            Text(title)
                .font(.caption2)
        }
        .padding(.horizontal, 6)
        .padding(.vertical, 3)
        .background((ok ? Color.green : Color.secondary).opacity(0.12))
        .cornerRadius(4)
    }

    private func categoryColor(_ cat: VulkanAppCategory) -> Color {
        switch cat {
        case .cat1LibVulkan: return .green
        case .cat15LibVulkanPath: return .blue
        case .cat2DirectMoltenVK: return .orange
        case .cat3WineCrossOver: return .purple
        }
    }
}
