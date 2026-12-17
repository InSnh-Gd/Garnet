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
                    Text("App Tuning")
                        .font(.title2).bold()
                    Text("Optional shader, frame pacing, and frame generation settings for individual apps.")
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
                    Text("Apps use synchronous rendering by default. Overrides below apply when launched from here or with garnetctl launch.")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    FileDropRow(
                        systemImage: "speedometer",
                        message: "Drop an app here or choose one to customize",
                        buttonTitle: "Choose App…",
                        disabled: model.isBusy,
                        onPick: pickAppOrExecutable,
                        onDropURL: { model.addAppPerformanceProfile(at: $0) }
                    )

                    HStack {
                        TextField("Bundle ID or executable name (for example com.example.Game)", text: $manualTarget)
                            .textFieldStyle(.roundedBorder)
                        Button("Add App") {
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

                Section("App Profiles") {
                    if model.appProfiles.isEmpty {
                        Text("No app profiles yet. All apps use default rendering settings.")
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
                    Text("This deletes the saved profile for \(target.displayName) (\(target.id)) and removes its Async PSO, AFMF, frame rate cap, and Game Mode settings.")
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
        panel.prompt = "Add App"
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
                            .font(.caption)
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
                .disabled(disabled)
                Text("Reduces shader stutter in games. Compute, CoreML, and MPS workloads stay synchronous.")
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            VStack(alignment: .leading, spacing: 4) {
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
                    .disabled(disabled)

                    Toggle("Adaptive Guard", isOn: Binding(
                        get: { profile.afmfStrict },
                        set: { next in
                            var updated = profile
                            updated.afmfStrict = next
                            onUpdate(updated)
                        }
                    ))
                    .disabled(disabled || !profile.experimentalAFMF)
                }
                Text("Generates interpolated frames for smoother motion. Adaptive Guard pauses interpolation on scene cuts, fast pans, or low frame rates.")
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            VStack(alignment: .leading, spacing: 4) {
                HStack(spacing: 16) {
                    Toggle("Game Mode", isOn: Binding(
                        get: { profile.gameMode == true },
                        set: { next in
                            var updated = profile
                            updated.gameMode = next ? true : nil
                            onUpdate(updated)
                        }
                    ))
                    .disabled(disabled)

                    Picker("Frame Rate Cap", selection: Binding<Int>(
                        get: { AppColdCacheConfig.normalizeFpsCap(profile.fpsCap) ?? 0 },
                        set: { next in
                            var updated = profile
                            updated.fpsCap = next > 0 ? next : nil
                            onUpdate(updated)
                        }
                    )) {
                        Text("Unlimited").tag(0)
                        ForEach(fpsCapOptions(current: profile.fpsCap), id: \.self) { cap in
                            Text("\(cap) FPS").tag(cap)
                        }
                    }
                    .frame(maxWidth: 230)
                    .disabled(disabled)
                }
                Text("Game Mode prioritizes low-latency frame pacing. Frame Rate Cap limits Metal presentation to hold steady frame times.")
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            DisclosureGroup("Troubleshooting Overrides") {
                VStack(alignment: .leading, spacing: 6) {
                    Toggle("Disable Async Prewarm", isOn: Binding(
                        get: { profile.disableAsyncPrewarm },
                        set: { next in
                            var updated = profile
                            updated.disableAsyncPrewarm = next
                            onUpdate(updated)
                        }
                    ))
                    Toggle("Disable Fast Graphics Pipeline Linking", isOn: Binding(
                        get: { profile.disableGPL },
                        set: { next in
                            var updated = profile
                            updated.disableGPL = next
                            onUpdate(updated)
                        }
                    ))
                    Toggle("Disable Disk Shader Cache", isOn: Binding(
                        get: { profile.disableDiskCache },
                        set: { next in
                            var updated = profile
                            updated.disableDiskCache = next
                            onUpdate(updated)
                        }
                    ))
                }
                .font(.caption)
                .padding(.top, 4)
                .disabled(disabled)
            }
            .font(.caption)
        }
        .padding(.vertical, 4)
    }

    private func fpsCapOptions(current: Int?) -> [Int] {
        var presets = [30, 60, 90, 120, 144, 160, 240]
        if let cap = AppColdCacheConfig.normalizeFpsCap(current), !presets.contains(cap) {
            presets.append(cap)
            presets.sort()
        }
        return presets
    }
}
