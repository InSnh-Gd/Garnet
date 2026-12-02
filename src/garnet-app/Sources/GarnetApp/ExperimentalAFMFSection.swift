import SwiftUI
import AppKit
import UniformTypeIdentifiers
#if canImport(GarnetCore)
import GarnetCore
#endif

struct ExperimentalAFMFSection: View {
    @ObservedObject var model: GarnetAppModel
    @State private var manualTarget: String = ""

    var body: some View {
        Section("Experimental — Frame Generation (AFMF)") {
            VStack(alignment: .leading, spacing: 4) {
                Label("Experimental Feature — Manual Per-App Allowlist Only", systemImage: "exclamationmark.triangle.fill")
                    .font(.caption).bold()
                    .foregroundColor(.orange)
                Text("Optical-flow frame generation is disabled globally by default and is never enabled automatically for any app. Only apps you manually add below opt in; unlisted processes always bypass the layer with zero GPU overhead. Adaptive Guard automatically pauses interpolation on scene cuts, rapid pans, low base frame rates (< 35 FPS), or when already near the display refresh rate.")
                    .font(.caption)
                    .foregroundColor(.secondary)
            }
            .padding(8)
            .background(Color.orange.opacity(0.08))
            .cornerRadius(6)

            FileDropRow(
                systemImage: "sparkles.tv",
                message: "Drop an .app bundle or executable here, or pick one manually to add to the AFMF allowlist",
                buttonTitle: "Add App…",
                disabled: model.isBusy,
                onPick: pickAppOrExecutable,
                onDropURL: { model.addAFMFAppProfile(at: $0) }
            )

            HStack {
                TextField("Bundle ID or executable name (e.g. com.example.Game)", text: $manualTarget)
                    .textFieldStyle(.roundedBorder)
                Button("Add App") {
                    let value = manualTarget
                    manualTarget = ""
                    model.addAFMFAppProfile(target: value)
                }
                .disabled(model.isBusy || manualTarget.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
            }

            if !model.afmfProfileMessage.isEmpty {
                Text(model.afmfProfileMessage)
                    .font(.caption)
                    .foregroundColor(model.afmfProfileFailed ? .red : .green)
                    .textSelection(.enabled)
            }

            if model.appProfiles.isEmpty {
                Text("No apps manually added. All apps currently run without frame generation.")
                    .font(.caption)
                    .foregroundColor(.secondary)
            } else {
                ForEach(model.appProfiles) { profile in
                    ExperimentalAFMFProfileRow(
                        profile: profile,
                        disabled: model.isBusy,
                        onUpdate: { model.updateAFMFProfile($0) },
                        onLaunch: { model.launchAppPerformanceProfile(profile) },
                        onRemove: { model.removeAFMFProfile(profile) }
                    )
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
        panel.prompt = "Add App to AFMF"
        if panel.runModal() == .OK, let url = panel.url {
            model.addAFMFAppProfile(at: url)
        }
    }
}

private struct ExperimentalAFMFProfileRow: View {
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
                    Label("Launch", systemImage: "play.fill")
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

            HStack(spacing: 16) {
                Toggle("AFMF Frame Generation", isOn: Binding(
                    get: { profile.experimentalAFMF },
                    set: { next in
                        var updated = profile
                        updated.experimentalAFMF = next
                        onUpdate(updated)
                    }
                ))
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
                .help("Automatically bypass interpolation on scene cuts, rapid pans, < 35 FPS, or near display refresh.")
            }
        }
        .padding(.vertical, 4)
    }
}
