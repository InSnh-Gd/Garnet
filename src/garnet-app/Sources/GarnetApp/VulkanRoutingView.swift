import SwiftUI
import AppKit
import UniformTypeIdentifiers
#if canImport(GarnetCore)
import GarnetCore
#endif

struct VulkanRoutingView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var manualDenyTarget: String = ""
    @State private var manualOpenGLAllowTarget: String = ""
    @State private var manualOpenGLDenyTarget: String = ""
    @State private var showVulkanDetails: Bool = false
    @State private var showOpenGLDetails: Bool = false

    var body: some View {
        VStack(spacing: 0) {
            HStack {
                VStack(alignment: .leading, spacing: 4) {
                    Text("Vulkan & OpenGL")
                        .font(.title2).bold()
                    Text("Native RADV Vulkan and Zink OpenGL 4.6 routing without modifying apps.")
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
                                Text("Restart Steam to Apply")
                                    .font(.caption).bold()
                                    .foregroundColor(.orange)
                                Text(advisory)
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }
                        }
                    }
                }

                Section("Vulkan Routing") {
                    let isEnabled = model.vulkanStatus?.globalRoutingEnabled ?? false
                    VStack(alignment: .leading, spacing: 2) {
                        Toggle(
                            "Route Vulkan apps through Garnet",
                            isOn: Binding(
                                get: { isEnabled },
                                set: { model.setVulkanGlobalRoutingEnabled($0) }
                            )
                        )
                        .disabled(model.isBusy)

                        Text("Directs compatible macOS apps to Garnet's native Vulkan driver without changing app bundles or code signatures.")
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }

                    if let st = model.vulkanStatus {
                        let ready = st.icdManifestInstalled && st.icdManifestValid && st.loaderInstalled && st.mvkBridgeInstalled
                        HStack(spacing: 8) {
                            Image(systemName: ready ? "checkmark.circle.fill" : "exclamationmark.triangle.fill")
                                .foregroundColor(ready ? .green : .orange)
                            Text(vulkanStatusSummary(st, ready: ready))
                                .font(.caption)
                                .foregroundColor(.secondary)
                            Spacer()
                        }

                        DisclosureGroup("Runtime Details", isExpanded: $showVulkanDetails) {
                            VStack(alignment: .leading, spacing: 6) {
                                HStack(spacing: 8) {
                                    statusPill("ICD Manifest", ok: st.icdManifestInstalled && st.icdManifestValid)
                                    statusPill("libvulkan.1.dylib", ok: st.loaderInstalled)
                                    statusPill("MoltenVK Bridge", ok: st.mvkBridgeInstalled)
                                    statusPill("Session Env", ok: st.sessionEnv.isRoutingActive)
                                }
                                if let api = st.icdManifestAPIVersion {
                                    Text("Vulkan API: \(api) · LaunchAgent: \(st.launchAgentInstalled ? "installed" : "not installed")")
                                        .font(.caption)
                                        .foregroundColor(.secondary)
                                }
                            }
                            .padding(.top, 4)
                        }
                        .font(.caption)
                    }

                    if !model.vulkanActionMessage.isEmpty {
                        Text(model.vulkanActionMessage)
                            .font(.caption)
                            .foregroundColor(model.vulkanActionFailed ? .red : .green)
                            .textSelection(.enabled)
                    }
                }

                Section("Vulkan Presentation") {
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
                        Text(wsiModeDescription(model.selectedVulkanWSIMode))
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }

                    if model.selectedVulkanWSIMode.isExperimental {
                        Text("Requires Full-BAR and at least 512 MiB of free VRAM. Switch back to Auto or Metal Blit if you see screen-capture issues or frame drops.")
                            .font(.caption)
                            .foregroundColor(.orange)
                    }

                    HStack {
                        Button("Apply Present Mode") {
                            model.applyVulkanWSIMode(model.selectedVulkanWSIMode)
                        }
                        .disabled(model.isBusy || model.selectedVulkanWSIMode == model.vulkanStatus?.wsiPresentMode)
                        Spacer()
                    }
                }

                Section("MoltenVK Opt-Out") {
                    Text("Apps on this list skip native RADV and use their bundled MoltenVK instead.")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    FileDropRow(
                        systemImage: "hand.raised.circle",
                        message: "Drop an app here or choose one to use MoltenVK",
                        buttonTitle: "Choose App…",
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
                        Text("No apps opted out. Compatible Vulkan apps use native RADV when routing is enabled.")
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
                                            .font(.caption)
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

                Section("Installed Vulkan Apps") {
                    HStack {
                        Button {
                            model.scanVulkanApps()
                        } label: {
                            Label("Scan Installed Apps", systemImage: "magnifyingglass")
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
                            Text("No Vulkan games or emulators found in scanned locations.")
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
                                                Text("Using MoltenVK")
                                                    .font(.caption)
                                                    .foregroundColor(.orange)
                                            } else {
                                                Button("Use MoltenVK") {
                                                    model.addVulkanDenylistTarget(app.appPath)
                                                }
                                                .controlSize(.small)
                                                .disabled(model.isBusy)
                                            }
                                        }
                                    }
                                    Text(app.routingSummary)
                                        .font(.caption)
                                        .foregroundColor(.secondary)
                                    Text(app.appPath)
                                        .font(.caption)
                                        .foregroundColor(.secondary)
                                        .lineLimit(1)
                                        .truncationMode(.middle)
                                }
                                .padding(.vertical, 2)
                            }
                        }
                    } else {
                        Text("Scans Steam libraries and emulators read-only to check how they load Vulkan, without changing any app.")
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }
                }

                Section("OpenGL 4.6 (Zink)") {
                    let glEnabled = model.openglStatus?.enabled ?? false
                    let lwjglEnabled = model.openglStatus?.globalLWJGLEnabled ?? false
                    let glMode = model.openglStatus?.routingMode ?? .whitelist

                    Toggle(
                        "Enable OpenGL 4.6 (Zink)",
                        isOn: Binding(
                            get: { glEnabled },
                            set: { model.setOpenGLEnabled($0) }
                        )
                    )
                    .disabled(model.isBusy)

                    VStack(alignment: .leading, spacing: 2) {
                        Picker("Routing Mode", selection: Binding<OpenGLRoutingMode>(
                            get: { glMode },
                            set: { model.setOpenGLRoutingMode($0) }
                        )) {
                            Text("Whitelist (Recommended)").tag(OpenGLRoutingMode.whitelist)
                            Text("Denylist (All Except Fallback)").tag(OpenGLRoutingMode.denylist)
                        }
                        .disabled(model.isBusy)

                        Text(glMode == .whitelist
                             ? "Only built-in defaults (Minecraft, Blender) and apps on the allowlist below use Zink OpenGL 4.6."
                             : "All OpenGL apps use Zink OpenGL 4.6 unless listed in OpenGL 4.1 Fallback below.")
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }

                    VStack(alignment: .leading, spacing: 2) {
                        Toggle(
                            "Auto-configure Minecraft (LWJGL 3)",
                            isOn: Binding(
                                get: { lwjglEnabled },
                                set: { model.setOpenGLGlobalLWJGLEnabled($0) }
                            )
                        )
                        .disabled(model.isBusy)

                        Text("Unlocks OpenGL 4.6 for Minecraft shaders and mods like Sodium, Iris, and Distant Horizons while keeping your existing JVM flags intact.")
                            .font(.caption)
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
                            Label("Run OpenGL Check", systemImage: "checkmark.shield")
                        }
                        .disabled(model.isBusy || model.isRunningOpenGLSelfTest)

                        if model.isRunningOpenGLSelfTest {
                            ProgressView()
                                .controlSize(.small)
                        }
                        Spacer()
                    }

                    if let testRes = model.openglSelfTestResult {
                        VStack(alignment: .leading, spacing: 2) {
                            Text(testRes.summary)
                                .font(.caption)
                                .foregroundColor(testRes.passed ? .green : .red)
                                .textSelection(.enabled)
                            if let ver = testRes.glVersion {
                                Text("Version: \(ver)")
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }
                            if let rend = testRes.glRenderer {
                                Text("Renderer: \(rend)")
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }
                            Text("Compute shader: \(testRes.computePassed ? "Pass" : "Fail") · SSBO readback: \(testRes.ssboPassed ? "Pass" : "Fail")")
                                .font(.caption)
                                .foregroundColor(.secondary)
                        }
                    }

                    DisclosureGroup("Runtime Details", isExpanded: $showOpenGLDetails) {
                        VStack(alignment: .leading, spacing: 8) {
                            if let gl = model.openglStatus {
                                HStack(spacing: 8) {
                                    statusPill("GarnetZinkGLDriver", ok: gl.zinkBundleInstalled)
                                    statusPill("libEGL.1", ok: gl.eglInstalled)
                                    statusPill("Gallium Zink", ok: gl.galliumInstalled)
                                    statusPill("libGLESv2.2", ok: gl.glesv2Installed)
                                    statusPill("libGLzink", ok: gl.glZinkShimInstalled)
                                    statusPill("GLFW 3.4", ok: gl.glfwInstalled)
                                    statusPill("Win64 WGL", ok: gl.win64WGLInstalled && gl.win64ManifestValid)
                                }
                                Text("Mode: \(gl.routingMode.rawValue) · LaunchAgent: \(gl.launchAgentInstalled ? "installed" : "not installed") · GARNET_GL_ZINK: \(gl.sessionEnv.garnetGLZink ?? "unset") · LWJGL tokens: \(gl.sessionEnv.hasGarnetLWJGLTokens ? "active" : "inactive")")
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }

                            VStack(alignment: .leading, spacing: 2) {
                                Text("Minecraft JVM Arguments")
                                    .font(.caption).bold()
                                Text(OpenGLRoutingManager.minecraftArgs())
                                    .font(.system(.caption, design: .monospaced))
                                    .foregroundColor(.secondary)
                                    .textSelection(.enabled)
                            }
                        }
                        .padding(.top, 4)
                    }
                    .font(.caption)

                    if !model.openglActionMessage.isEmpty {
                        Text(model.openglActionMessage)
                            .font(.caption)
                            .foregroundColor(model.openglActionFailed ? .red : .green)
                            .textSelection(.enabled)
                    }
                }

                Section("OpenGL 4.6 Allowlist (Whitelist Mode)") {
                    Text("Apps on this list use Zink OpenGL 4.6 when Whitelist mode is active. Built-in defaults stay active automatically.")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    FileDropRow(
                        systemImage: "checkmark.seal",
                        message: "Drop an app here or choose one to use Zink OpenGL 4.6",
                        buttonTitle: "Choose App…",
                        disabled: model.isBusy,
                        onPick: pickAppForOpenGLWhitelist,
                        onDropURL: { model.addOpenGLWhitelistTarget($0.path) }
                    )

                    HStack {
                        TextField("Bundle ID, app path, or executable name", text: $manualOpenGLAllowTarget)
                            .textFieldStyle(.roundedBorder)
                        Button("Add App") {
                            let value = manualOpenGLAllowTarget
                            manualOpenGLAllowTarget = ""
                            model.addOpenGLWhitelistTarget(value)
                        }
                        .disabled(model.isBusy || manualOpenGLAllowTarget.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
                    }

                    let allowEntries = model.openglStatus?.whitelistEntries ?? []
                    if allowEntries.isEmpty {
                        Text("No apps on the OpenGL 4.6 allowlist.")
                            .font(.caption)
                            .foregroundColor(.secondary)
                    } else {
                        ForEach(allowEntries) { entry in
                            HStack(alignment: .center, spacing: 8) {
                                VStack(alignment: .leading, spacing: 2) {
                                    Text(entry.displayLabel)
                                        .fontWeight(.medium)
                                    if !entry.executablePath.isEmpty {
                                        Text(entry.executablePath)
                                            .font(.caption)
                                            .foregroundColor(.secondary)
                                            .lineLimit(1)
                                            .truncationMode(.middle)
                                    }
                                }
                                Spacer()
                                if entry.addedAt == "built-in" {
                                    Text("Built-in")
                                        .font(.caption2.weight(.semibold))
                                        .padding(.horizontal, 6)
                                        .padding(.vertical, 2)
                                        .background(Color.secondary.opacity(0.14))
                                        .foregroundColor(.secondary)
                                        .cornerRadius(4)
                                } else {
                                    Button("Remove", role: .destructive) {
                                        model.removeOpenGLWhitelistEntry(entry)
                                    }
                                    .buttonStyle(.borderless)
                                    .controlSize(.small)
                                    .disabled(model.isBusy)
                                }
                            }
                        }
                    }
                }

                Section("OpenGL 4.1 Fallback") {
                    Text("Apps on this list skip Zink OpenGL 4.6 and use Apple's built-in OpenGL 4.1 instead.")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    FileDropRow(
                        systemImage: "hand.raised.circle",
                        message: "Drop an app here or choose one to use Apple OpenGL 4.1",
                        buttonTitle: "Choose App…",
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
                        Text("No apps on the OpenGL fallback list.")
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
                                            .font(.caption)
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

                Section("CrossOver & Wine Bottles") {
                    let bottles = model.vulkanStatus?.bottles ?? []
                    let win64Ready = (model.openglStatus?.win64WGLInstalled == true) && (model.openglStatus?.win64ManifestValid == true)
                    if bottles.isEmpty {
                        Text("No CrossOver, Sikarugir, Kegworks, or Whisky bottles found.")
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
                                        Text("\(bottle.engine.rawValue) · \(strategyLabel)")
                                            .font(.caption)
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
                                        Button("Undo Override", role: .destructive) {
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
                                    "Enable Windows OpenGL 4.6 (Zink)",
                                    isOn: Binding(
                                        get: { bottle.opengl46Enabled },
                                        set: { model.setVulkanBottleOpenGL46(bottle, enabled: $0) }
                                    )
                                )
                                .font(.caption)
                                .disabled(model.isBusy || (!bottle.opengl46Enabled && !win64Ready))
                                Text(bottle.detail)
                                    .font(.caption)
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

    private func vulkanStatusSummary(_ st: VulkanRoutingStatus, ready: Bool) -> String {
        if ready {
            if let api = st.icdManifestAPIVersion {
                return st.sessionEnv.isRoutingActive
                    ? "Active (Vulkan \(api))"
                    : "Installed (Vulkan \(api), routing off)"
            }
            return st.sessionEnv.isRoutingActive ? "Active" : "Installed (routing off)"
        }
        return "Some Vulkan runtime components are missing. Open Runtime Details to inspect."
    }

    private func wsiModeDescription(_ mode: VulkanWSIPresentMode) -> String {
        switch mode {
        case .auto:
            return "Uses Direct IOSurface zero-copy presentation on Full-BAR and falls back to Metal automatically."
        case .iosurface:
            return "Presents directly via IOSurface zero-copy on Full-BAR."
        case .metal:
            return "Uses Metal blit presentation for broad compatibility."
        case .vramShadow:
            return "Compatibility alias for Direct IOSurface presentation."
        }
    }

    private func pickAppForOpenGLWhitelist() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.treatsFilePackagesAsDirectories = false
        panel.allowedContentTypes = [UTType.applicationBundle, UTType.unixExecutable]
        panel.prompt = "Add App"
        if panel.runModal() == .OK, let url = panel.url {
            model.addOpenGLWhitelistTarget(url.path)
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
        panel.prompt = "Add Opt-Out"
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
