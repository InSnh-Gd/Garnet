import SwiftUI
import AppKit
import UniformTypeIdentifiers
#if canImport(GarnetCore)
import GarnetCore
#endif

struct AppsTuningView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var manualTarget: String = ""
    @State private var pendingDeleteProfile: AppPerformanceProfile?

    var body: some View {
        VStack(spacing: 0) {
            HStack {
                VStack(alignment: .leading, spacing: 4) {
                    Text("Apps & Tuning")
                        .font(.title2).bold()
                    Text("Per-app shader compilation and optional frame generation overrides")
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
                Section("Add Application") {
                    Text("Default rendering is strictly synchronous and frame generation is disabled globally. Per-app overrides apply only to apps listed below when launched here or with garnetctl launch, and are stored per-user in ~/Library/Application Support/Garnet/app-profiles.json with no admin privileges or global changes.")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    FileDropRow(
                        systemImage: "speedometer",
                        message: "Drop an .app bundle or executable here, or choose one to add a per-app profile",
                        buttonTitle: "Choose .app…",
                        disabled: model.isBusy,
                        onPick: pickAppOrExecutable,
                        onDropURL: { model.addAppPerformanceProfile(at: $0) }
                    )

                    HStack {
                        TextField("Bundle ID or executable name (e.g. com.example.Game)", text: $manualTarget)
                            .textFieldStyle(.roundedBorder)
                        Button("Add") {
                            let value = manualTarget
                            manualTarget = ""
                            model.addAppPerformanceProfile(target: value)
                        }
                        .disabled(model.isBusy || manualTarget.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
                    }

                    if !model.appProfileMessage.isEmpty {
                        Text(model.appProfileMessage)
                            .font(.caption)
                            .foregroundColor(model.appProfileFailed ? .red : .green)
                            .textSelection(.enabled)
                    }
                }

                Section("Configured App Profiles") {
                    if model.appProfiles.isEmpty {
                        Text("No per-app overrides configured. All apps run with synchronous rendering and without frame generation.")
                            .font(.caption)
                            .foregroundColor(.secondary)
                    } else {
                        ForEach(model.appProfiles) { profile in
                            AppTuningProfileRow(
                                profile: profile,
                                disabled: model.isBusy,
                                onUpdate: { model.updateAppPerformanceProfile($0) },
                                onLaunch: { model.launchAppPerformanceProfile(profile) },
                                onRequestDelete: { pendingDeleteProfile = profile }
                            )
                        }
                    }
                }
            }
            .formStyle(.grouped)
            .confirmationDialog(
                "Delete App Profile for \(pendingDeleteProfile?.displayName ?? "this app")?",
                isPresented: Binding(
                    get: { pendingDeleteProfile != nil },
                    set: { if !$0 { pendingDeleteProfile = nil } }
                ),
                titleVisibility: .visible
            ) {
                if let target = pendingDeleteProfile {
                    Button("Delete App Profile", role: .destructive) {
                        pendingDeleteProfile = nil
                        model.removeAppPerformanceProfile(target)
                    }
                }
                Button("Cancel", role: .cancel) {
                    pendingDeleteProfile = nil
                }
            } message: {
                if let target = pendingDeleteProfile {
                    Text("This deletes the saved profile for \(target.displayName) (\(target.id)) and removes both its Async PSO and AFMF settings.")
                }
            }
        }
    }

    private func pickAppOrExecutable() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.treatsFilePackagesAsDirectories = false
        panel.allowedContentTypes = [UTType.applicationBundle, UTType.unixExecutable]
        panel.prompt = "Add"
        if panel.runModal() == .OK, let url = panel.url {
            model.addAppPerformanceProfile(at: url)
        }
    }
}

private struct AppTuningProfileRow: View {
    let profile: AppPerformanceProfile
    let disabled: Bool
    let onUpdate: (AppPerformanceProfile) -> Void
    let onLaunch: () -> Void
    let onRequestDelete: () -> Void

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack(alignment: .center, spacing: 8) {
                VStack(alignment: .leading, spacing: 2) {
                    Text(profile.displayName)
                        .fontWeight(.medium)
                    Text(profile.id)
                        .font(.system(.caption, design: .monospaced))
                        .foregroundColor(.secondary)
                    if let path = profile.appPath, !path.isEmpty {
                        Text(path)
                            .font(.caption2)
                            .foregroundColor(.secondary)
                            .lineLimit(1)
                            .truncationMode(.middle)
                    }
                }
                Spacer()
                Button {
                    onLaunch()
                } label: {
                    Label("Launch", systemImage: "play.fill")
                }
                .buttonStyle(.borderedProminent)
                .controlSize(.small)
                .disabled(disabled)

                Button("Delete App Profile", role: .destructive) {
                    onRequestDelete()
                }
                .buttonStyle(.borderless)
                .controlSize(.small)
                .disabled(disabled)
            }

            VStack(alignment: .leading, spacing: 2) {
                Toggle("Async PSO (Graphics Only)", isOn: Binding(
                    get: { profile.asyncPSO },
                    set: { next in
                        var updated = profile
                        updated.asyncPSO = next
                        onUpdate(updated)
                    }
                ))
                .font(.caption)
                .disabled(disabled)
                Text("Reduces cold-cache shader hitches for graphics pipelines. Compute, CoreML, and MPS pipelines always stay synchronous.")
                    .font(.caption2)
                    .foregroundColor(.secondary)
            }

            VStack(alignment: .leading, spacing: 3) {
                HStack(spacing: 16) {
                    Toggle(isOn: Binding(
                        get: { profile.experimentalAFMF },
                        set: { next in
                            var updated = profile
                            updated.experimentalAFMF = next
                            onUpdate(updated)
                        }
                    )) {
                        HStack(spacing: 6) {
                            Text("AFMF Frame Generation")
                            Text("Experimental")
                                .font(.caption2.weight(.semibold))
                                .padding(.horizontal, 5)
                                .padding(.vertical, 1)
                                .background(Color.orange.opacity(0.18))
                                .foregroundColor(.orange)
                                .cornerRadius(4)
                        }
                    }
                    .font(.caption)
                    .disabled(disabled)

                    Toggle("Adaptive Guard", isOn: Binding(
                        get: { profile.afmfStrict },
                        set: { next in
                            var updated = profile
                            updated.afmfStrict = next
                            onUpdate(updated)
                        }
                    ))
                    .font(.caption)
                    .disabled(disabled || !profile.experimentalAFMF)
                }
                Text("Opt-in optical-flow interpolation (disabled by default; unlisted apps bypass the layer with zero GPU overhead). Adaptive Guard pauses interpolation on scene cuts, rapid pans, < 35 FPS, or near display refresh.")
                    .font(.caption2)
                    .foregroundColor(.secondary)
            }

            DisclosureGroup("Diagnostic Kill-Switches") {
                VStack(alignment: .leading, spacing: 4) {
                    Toggle("Disable Async Prewarm (GARNET_ASYNC_PREWARM=0)", isOn: Binding(
                        get: { profile.disableAsyncPrewarm },
                        set: { next in
                            var updated = profile
                            updated.disableAsyncPrewarm = next
                            onUpdate(updated)
                        }
                    ))
                    Toggle("Disable GPL Fast-Link (GARNET_GPL=0)", isOn: Binding(
                        get: { profile.disableGPL },
                        set: { next in
                            var updated = profile
                            updated.disableGPL = next
                            onUpdate(updated)
                        }
                    ))
                    Toggle("Disable Disk Shader Cache (GARNET_NO_DISK_CACHE=1)", isOn: Binding(
                        get: { profile.disableDiskCache },
                        set: { next in
                            var updated = profile
                            updated.disableDiskCache = next
                            onUpdate(updated)
                        }
                    ))
                }
                .font(.caption)
                .padding(.top, 2)
                .disabled(disabled)
            }
            .font(.caption)
        }
        .padding(.vertical, 4)
    }
}
