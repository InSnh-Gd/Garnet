import SwiftUI
import AppKit
import UniformTypeIdentifiers
#if canImport(GarnetCore)
import GarnetCore
#endif

extension GarnetAppModel {
    func saveFXConfig(_ updated: FXConfig, statusNote: String) {
        do {
            try FXPluginManager.saveFXConfig(updated)
            self.fxConfig = updated
            self.fxActionFailed = false
            self.fxActionMessage = statusNote
        } catch {
            self.fxActionFailed = true
            self.fxActionMessage = "Failed to save MetalFX settings: \(error)"
        }
    }

    func updateGlobalFXSelection(
        upscaler: FXUpscalerBackend,
        framegen: FXFrameGenBackend,
        pluginId: String?
    ) {
        var next = fxConfig
        next.upscaler = upscaler
        next.framegen = framegen
        next.pluginId = (pluginId?.isEmpty == false) ? pluginId : nil
        saveFXConfig(next, statusNote: "Saved global MetalFX and frame generation defaults.")
    }

    func setFXAppOverride(
        appKey: String,
        upscaler: FXUpscalerBackend,
        framegen: FXFrameGenBackend,
        pluginId: String?
    ) {
        let trimmed = appKey.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else {
            fxActionFailed = true
            fxActionMessage = "Enter a bundle ID or executable name."
            return
        }
        var next = fxConfig
        next.appOverrides[trimmed] = FXAppOverride(
            upscaler: upscaler,
            framegen: framegen,
            pluginId: (pluginId?.isEmpty == false) ? pluginId : nil
        )
        saveFXConfig(next, statusNote: "Saved MetalFX override for \(trimmed).")
    }

    func removeFXAppOverride(appKey: String) {
        var next = fxConfig
        next.appOverrides.removeValue(forKey: appKey)
        saveFXConfig(next, statusNote: "Removed MetalFX override for \(appKey).")
    }

    func importFXPlugin(from sourceURL: URL) {
        isBusy = true
        fxActionMessage = ""
        let cliURL = Self.locateBundledCLI()
        Task { [weak self] in
            let outcome: Result<FXInstalledPlugin, Error> = await Task.detached {
                do {
                    let installed = try FXPluginManager.installPlugin(
                        from: sourceURL,
                        trustQuarantine: false,
                        cliExecutable: cliURL
                    )
                    return .success(installed)
                } catch {
                    return .failure(error)
                }
            }.value

            guard let self else { return }
            self.isBusy = false
            switch outcome {
            case .success(let installed):
                if let p = installed.probe {
                    self.fxProbeResults[installed.manifest.pluginId] = p
                }
                self.installedFXPlugins = FXPluginManager.listInstalledPlugins()
                self.fxActionFailed = false
                self.fxActionMessage = "Installed plugin \(installed.manifest.displayName)."
            case .failure(let err):
                if let fxErr = err as? FXPluginError,
                   case .quarantineConfirmationRequired(let inspection) = fxErr {
                    self.pendingQuarantineSourceURL = sourceURL
                    self.pendingQuarantineInspection = inspection
                } else {
                    self.fxActionFailed = true
                    self.fxActionMessage = "Plugin import failed: \(err)"
                }
            }
        }
    }

    func confirmTrustAndInstallQuarantinedPlugin() {
        guard let sourceURL = pendingQuarantineSourceURL else { return }
        pendingQuarantineInspection = nil
        pendingQuarantineSourceURL = nil
        isBusy = true
        let cliURL = Self.locateBundledCLI()

        Task { [weak self] in
            let outcome: Result<FXInstalledPlugin, Error> = await Task.detached {
                do {
                    let installed = try FXPluginManager.installPlugin(
                        from: sourceURL,
                        trustQuarantine: true,
                        cliExecutable: cliURL
                    )
                    return .success(installed)
                } catch {
                    return .failure(error)
                }
            }.value

            guard let self else { return }
            self.isBusy = false
            switch outcome {
            case .success(let installed):
                if let p = installed.probe {
                    self.fxProbeResults[installed.manifest.pluginId] = p
                }
                self.installedFXPlugins = FXPluginManager.listInstalledPlugins()
                self.fxActionFailed = false
                self.fxActionMessage = "Trusted and installed plugin \(installed.manifest.displayName)."
            case .failure(let err):
                self.fxActionFailed = true
                self.fxActionMessage = "Trusted install failed: \(err)"
            }
        }
    }

    func cancelQuarantineConfirmation() {
        pendingQuarantineInspection = nil
        pendingQuarantineSourceURL = nil
    }

    func reprobeFXPlugin(_ plugin: FXInstalledPlugin) {
        guard let cliURL = Self.locateBundledCLI() else {
            fxActionFailed = true
            fxActionMessage = "Bundled garnetctl not found for plugin check."
            return
        }
        isBusy = true
        let bundleURL = URL(fileURLWithPath: plugin.bundlePath)
        let pid = plugin.manifest.pluginId
        Task { [weak self] in
            let probe = await Task.detached {
                FXPluginManager.probeSubprocess(at: bundleURL, cliExecutable: cliURL)
            }.value
            guard let self else { return }
            self.isBusy = false
            self.fxProbeResults[pid] = probe
            self.fxActionFailed = !probe.ok
            if probe.ok {
                self.fxActionMessage = "Verified \(probe.displayName) v\(probe.version)."
            } else {
                self.fxActionMessage = "Check failed for \(pid): \(probe.error ?? "unknown error")"
            }
        }
    }

    func removeFXPlugin(_ plugin: FXInstalledPlugin) {
        let pid = plugin.manifest.pluginId
        do {
            try FXPluginManager.removePlugin(id: pid)
            self.fxProbeResults.removeValue(forKey: pid)
            if self.fxConfig.pluginId == pid {
                var next = self.fxConfig
                next.pluginId = nil
                if next.framegen == .plugin {
                    next.framegen = .auto
                }
                try? FXPluginManager.saveFXConfig(next)
                self.fxConfig = next
            }
            self.installedFXPlugins = FXPluginManager.listInstalledPlugins()
            self.fxActionFailed = false
            self.fxActionMessage = "Removed plugin \(plugin.manifest.displayName)."
        } catch {
            self.fxActionFailed = true
            self.fxActionMessage = "Failed to remove plugin \(pid): \(error)"
        }
    }
}

struct MetalFXPluginsView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var newAppKey: String = ""
    @State private var newAppUpscaler: FXUpscalerBackend = .auto
    @State private var newAppFrameGen: FXFrameGenBackend = .auto
    @State private var newAppPluginId: String = ""

    private let upscalerChoices: [FXUpscalerBackend] = [.auto, .fsr3, .apple]

    var body: some View {
        VStack(spacing: 0) {
            HStack {
                VStack(alignment: .leading, spacing: 4) {
                    Text("MetalFX")
                        .font(.title2).bold()
                    Text("Choose upscaling and frame generation backends, or manage external plugins.")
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
                Section("Global Defaults") {
                    Picker(
                        "MetalFX Upscaler",
                        selection: Binding(
                            get: { model.fxConfig.upscaler == .off ? .auto : model.fxConfig.upscaler },
                            set: { model.updateGlobalFXSelection(upscaler: $0, framegen: model.fxConfig.framegen, pluginId: model.fxConfig.pluginId) }
                        )
                    ) {
                        ForEach(upscalerChoices, id: \.self) { backend in
                            Text(backend.displayName).tag(backend)
                        }
                    }
                    .disabled(model.isBusy)

                    Picker(
                        "Frame Generation",
                        selection: Binding(
                            get: { model.fxConfig.framegen },
                            set: { newFG in
                                let pid = (newFG == .plugin && model.fxConfig.pluginId == nil)
                                    ? model.installedFXPlugins.first?.manifest.pluginId
                                    : model.fxConfig.pluginId
                                model.updateGlobalFXSelection(upscaler: model.fxConfig.upscaler, framegen: newFG, pluginId: pid)
                            }
                        )
                    ) {
                        ForEach(FXFrameGenBackend.allCases, id: \.self) { backend in
                            Text(backend.displayName).tag(backend)
                        }
                    }
                    .disabled(model.isBusy)

                    if model.fxConfig.framegen == .plugin || !model.installedFXPlugins.isEmpty {
                        Picker(
                            "External Plugin",
                            selection: Binding(
                                get: { model.fxConfig.pluginId ?? "" },
                                set: { pid in
                                    model.updateGlobalFXSelection(
                                        upscaler: model.fxConfig.upscaler,
                                        framegen: model.fxConfig.framegen,
                                        pluginId: pid.isEmpty ? nil : pid
                                    )
                                }
                            )
                        ) {
                            Text("None").tag("")
                            ForEach(model.installedFXPlugins) { plugin in
                                Text("\(plugin.manifest.displayName) (\(plugin.manifest.pluginId))")
                                    .tag(plugin.manifest.pluginId)
                            }
                        }
                        .disabled(model.isBusy)
                    }

                    Text("Applies automatically to standalone apps, Steam, and CrossOver without admin access. Sandboxed Mac App Store apps stay on Auto.")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    if !model.fxActionMessage.isEmpty {
                        Text(model.fxActionMessage)
                            .font(.caption)
                            .foregroundColor(model.fxActionFailed ? .red : .green)
                            .textSelection(.enabled)
                    }
                }

                Section("Per-App Overrides") {
                    HStack(spacing: 8) {
                        TextField("Bundle ID or executable name (for example com.example.game)", text: $newAppKey)
                            .textFieldStyle(.roundedBorder)
                        Picker("Upscaler", selection: $newAppUpscaler) {
                            ForEach(upscalerChoices, id: \.self) { u in
                                Text(u.displayName).tag(u)
                            }
                        }
                        .labelsHidden()
                        .frame(width: 110)

                        Picker("Frame Generation", selection: $newAppFrameGen) {
                            ForEach(FXFrameGenBackend.allCases, id: \.self) { f in
                                Text(f.displayName).tag(f)
                            }
                        }
                        .labelsHidden()
                        .frame(width: 155)

                        Button("Save Override") {
                            let pid = newAppFrameGen == .plugin
                                ? (newAppPluginId.isEmpty ? model.installedFXPlugins.first?.manifest.pluginId : newAppPluginId)
                                : nil
                            model.setFXAppOverride(
                                appKey: newAppKey,
                                upscaler: newAppUpscaler,
                                framegen: newAppFrameGen,
                                pluginId: pid
                            )
                            newAppKey = ""
                        }
                        .disabled(model.isBusy || newAppKey.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
                    }

                    if newAppFrameGen == .plugin && !model.installedFXPlugins.isEmpty {
                        Picker("Override Plugin", selection: $newAppPluginId) {
                            Text("Use Global / First Installed").tag("")
                            ForEach(model.installedFXPlugins) { plugin in
                                Text(plugin.manifest.displayName).tag(plugin.manifest.pluginId)
                            }
                        }
                    }

                    let sortedKeys = model.fxConfig.appOverrides.keys.sorted()
                    if sortedKeys.isEmpty {
                        Text("No per-app overrides yet. All apps use the global defaults above.")
                            .font(.caption)
                            .foregroundColor(.secondary)
                    } else {
                        ForEach(sortedKeys, id: \.self) { key in
                            if let ov = model.fxConfig.appOverrides[key] {
                                HStack {
                                    VStack(alignment: .leading, spacing: 2) {
                                        Text(key)
                                            .font(.subheadline).bold()
                                        let uLabel = (ov.upscaler ?? model.fxConfig.upscaler).displayName
                                        let fLabel = (ov.framegen ?? model.fxConfig.framegen).displayName
                                        let pSuffix = ov.pluginId.map { " · Plugin: \($0)" } ?? ""
                                        Text("Upscaler: \(uLabel) · FrameGen: \(fLabel)\(pSuffix)")
                                            .font(.caption)
                                            .foregroundColor(.secondary)
                                    }
                                    Spacer()
                                    Button("Remove Override", role: .destructive) {
                                        model.removeFXAppOverride(appKey: key)
                                    }
                                    .disabled(model.isBusy)
                                }
                            }
                        }
                    }
                }

                Section("External Plugins") {
                    FileDropRow(
                        systemImage: "puzzlepiece.extension",
                        message: "Drop a .garnetfx plugin or .dylib here to verify and install",
                        buttonTitle: "Import Plugin…",
                        disabled: model.isBusy,
                        onPick: { pickPluginPanel() },
                        onDropURL: { url in model.importFXPlugin(from: url) }
                    )

                    if model.installedFXPlugins.isEmpty {
                        Text("No external plugins installed. Built-in FSR 3.1 and Garnet frame generation work out of the box.")
                            .font(.caption)
                            .foregroundColor(.secondary)
                    } else {
                        ForEach(model.installedFXPlugins) { plugin in
                            pluginCard(plugin)
                        }
                    }
                }
            }
            .formStyle(.grouped)
        }
        .sheet(
            isPresented: Binding(
                get: { model.pendingQuarantineInspection != nil },
                set: { if !$0 { model.cancelQuarantineConfirmation() } }
            )
        ) {
            if let inspection = model.pendingQuarantineInspection {
                quarantineSheet(inspection)
            }
        }
    }

    @ViewBuilder
    private func pluginCard(_ plugin: FXInstalledPlugin) -> some View {
        let probe = model.fxProbeResults[plugin.manifest.pluginId]
        let caps = (probe?.ok == true && !probe!.capabilities.isEmpty) ? probe!.capabilities : plugin.manifest.capabilities
        VStack(alignment: .leading, spacing: 6) {
            HStack(alignment: .top) {
                VStack(alignment: .leading, spacing: 2) {
                    Text("\(plugin.manifest.displayName) v\(plugin.manifest.version)")
                        .font(.headline)
                    Text(plugin.manifest.vendor)
                        .font(.caption)
                        .foregroundColor(.secondary)
                }
                Spacer()
                compatibilityBadgeView(plugin.signature.compatibilityBadge)
            }

            HStack(spacing: 6) {
                ForEach(caps, id: \.self) { cap in
                    Text(capLabel(cap))
                        .font(.caption2.weight(.medium))
                        .padding(.horizontal, 6)
                        .padding(.vertical, 2)
                        .background(Color.accentColor.opacity(0.14))
                        .foregroundColor(.accentColor)
                        .cornerRadius(4)
                }
                if plugin.hasQuarantine {
                    Text("Quarantined")
                        .font(.caption2.weight(.semibold))
                        .padding(.horizontal, 6)
                        .padding(.vertical, 2)
                        .background(Color.red.opacity(0.16))
                        .foregroundColor(.red)
                        .cornerRadius(4)
                }
            }

            if let p = probe {
                Text(p.ok ? "Plugin verified." : "Check failed: \(p.error ?? "unknown error")")
                    .font(.caption)
                    .foregroundColor(p.ok ? .green : .red)
            }

            DisclosureGroup("Signing & Hash Details") {
                VStack(alignment: .leading, spacing: 3) {
                    Text("Plugin ID: \(plugin.manifest.pluginId)")
                    Text("SHA-256: \(plugin.manifest.sha256)")
                    Text("Signing: \(plugin.signature.authority)")
                    if let p = probe, p.ok {
                        Text("Required host features: 0x\(String(p.requiredHostFeatures, radix: 16))")
                    }
                }
                .font(.system(.caption, design: .monospaced))
                .foregroundColor(.secondary)
                .textSelection(.enabled)
                .padding(.top, 2)
            }
            .font(.caption)

            HStack {
                Button("Check Plugin") {
                    model.reprobeFXPlugin(plugin)
                }
                .disabled(model.isBusy)

                Button("Remove Plugin", role: .destructive) {
                    model.removeFXPlugin(plugin)
                }
                .disabled(model.isBusy)
                Spacer()
            }
        }
        .padding(.vertical, 4)
    }

    private func compatibilityBadgeView(_ badge: FXPluginCompatibilityBadge) -> some View {
        let isAllApps = (badge == .allAppsAMFIAnchor)
        return Text(badge.rawValue)
            .font(.caption2.weight(.semibold))
            .padding(.horizontal, 8)
            .padding(.vertical, 3)
            .background((isAllApps ? Color.green : Color.orange).opacity(0.16))
            .foregroundColor(isAllApps ? .green : .orange)
            .cornerRadius(5)
    }

    private func capLabel(_ cap: String) -> String {
        switch cap {
        case "engine_assisted": return "Engine-Assisted"
        case "color_only": return "Color-Only (AFMF)"
        case "multi_frame": return "Multi-Frame"
        case "fp16_hdr": return "FP16 HDR"
        case "bgra8_sdr": return "BGRA8 SDR"
        case "bgr10a2_hdr10": return "BGR10A2 HDR10"
        default: return cap
        }
    }

    private func quarantineSheet(_ inspection: FXPluginStaticInspection) -> some View {
        VStack(alignment: .leading, spacing: 14) {
            HStack(spacing: 10) {
                Image(systemName: "exclamationmark.shield.fill")
                    .font(.title2)
                    .foregroundColor(.orange)
                Text("Trust Downloaded Plugin?")
                    .font(.title3).bold()
            }

            Text("macOS blocks newly downloaded plugins until you approve them. Garnet never removes quarantine automatically.")
                .font(.callout)
                .foregroundColor(.secondary)

            VStack(alignment: .leading, spacing: 6) {
                Text("Source: \(inspection.sourcePath)")
                    .font(.caption).textSelection(.enabled)
                Text("SHA-256: \(inspection.sha256)")
                    .font(.caption.monospaced()).textSelection(.enabled)
                Text("Signing Identity: \(inspection.signature.authority)")
                    .font(.caption)
                Text("Compatibility: \(inspection.signature.compatibilityBadge.rawValue)")
                    .font(.caption)
                Text("Binary: \(inspection.machO.detail)")
                    .font(.caption)
            }
            .padding(10)
            .background(Color.secondary.opacity(0.08))
            .cornerRadius(8)

            Text("Trusting this plugin copies it into your Garnet Plugins folder and clears quarantine on the installed copy only.")
                .font(.caption)
                .foregroundColor(.secondary)

            HStack {
                Spacer()
                Button("Cancel") {
                    model.cancelQuarantineConfirmation()
                }
                Button("Trust and Install") {
                    model.confirmTrustAndInstallQuarantinedPlugin()
                }
                .buttonStyle(.borderedProminent)
            }
        }
        .padding(20)
        .frame(width: 520)
    }

    private func pickPluginPanel() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = true
        panel.allowsMultipleSelection = false
        panel.message = "Select a .garnetfx plugin bundle or bare .dylib library"
        panel.prompt = "Import"
        if panel.runModal() == .OK, let url = panel.url {
            model.importFXPlugin(from: url)
        }
    }
}
