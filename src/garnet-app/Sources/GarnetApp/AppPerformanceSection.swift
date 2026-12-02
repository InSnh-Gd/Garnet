import SwiftUI
import AppKit
import UniformTypeIdentifiers
#if canImport(GarnetCore)
import GarnetCore
#endif

struct AppPerformanceSection: View {
    @ObservedObject var model: GarnetAppModel
    @State private var manualTarget: String = ""

    var body: some View {
        Section("App Cold-Cache & Async PSO Overrides") {
            Text("Default rendering is strictly synchronous for all apps and games. Enable per-app Async PSO (graphics only) to reduce cold-cache shader hitches when launched from here or via `garnetctl launch`. Compute, CoreML, and MPS pipelines always stay strictly synchronous. Stored per-user in ~/Library/Application Support/Garnet/app-profiles.json with no admin privileges or global changes.")
                .font(.caption)
                .foregroundColor(.secondary)

            FileDropRow(
                systemImage: "speedometer",
                message: "Drop an .app bundle here or choose one to add a per-app cold-cache profile",
                buttonTitle: "Choose .app…",
                disabled: model.isBusy,
                onPick: pickAppForProfile,
                onDropURL: { model.addAppPerformanceProfile(at: $0) }
            )

            HStack {
                TextField("Bundle ID or executable name (e.g. com.example.Game)", text: $manualTarget)
                    .textFieldStyle(.roundedBorder)
                Button("Add Profile") {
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

            if model.appProfiles.isEmpty {
                Text("No per-app cold-cache overrides configured.")
                    .font(.caption)
                    .foregroundColor(.secondary)
            } else {
                ForEach(model.appProfiles) { profile in
                    AppPerformanceProfileRow(
                        profile: profile,
                        disabled: model.isBusy,
                        onUpdate: { model.updateAppPerformanceProfile($0) },
                        onLaunch: { model.launchAppPerformanceProfile(profile) },
                        onRemove: { model.removeAppPerformanceProfile(profile) }
                    )
                }
            }
        }
    }

    private func pickAppForProfile() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.allowedContentTypes = [UTType.applicationBundle]
        panel.prompt = "Add App Profile"
        if panel.runModal() == .OK, let url = panel.url {
            model.addAppPerformanceProfile(at: url)
        }
    }
}

private struct AppPerformanceProfileRow: View {
    let profile: AppPerformanceProfile
    let disabled: Bool
    let onUpdate: (AppPerformanceProfile) -> Void
    let onLaunch: () -> Void
    let onRemove: () -> Void

    var body: some View {
        VStack(alignment: .leading, spacing: 6) {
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
                    Label("Launch with Profile", systemImage: "play.fill")
                }
                .buttonStyle(.borderedProminent)
                .controlSize(.small)
                .disabled(disabled)

                Button("Remove", role: .destructive) {
                    onRemove()
                }
                .buttonStyle(.borderless)
                .disabled(disabled)
            }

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
