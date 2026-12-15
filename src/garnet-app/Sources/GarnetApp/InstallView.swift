import SwiftUI
import AppKit
import UniformTypeIdentifiers
#if canImport(GarnetCore)
import GarnetCore
#endif

struct InstallView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var showUninstallConfirm = false
    @State private var showAMFIWarningConfirm = false

    var body: some View {
        VStack(spacing: 0) {
            headerBanner
                .padding(.horizontal, 20)
                .padding(.vertical, 14)
            Divider()

            if let st = model.runtimeStatus, st.bootWatchdog.state == .parked {
                BootWatchdogParkedBanner(model: model, status: st.bootWatchdog)
            }

            Form {
                if let me = model.runtimeStatus?.mediaExtension,
                   me.needsUserAction || (model.showPostInstallMediaExtCard && me.embedded) {
                    Section("AV1 / VP9 Hardware Decode (MediaExtension)") {
                        MediaExtensionGuidanceCard(model: model, status: me)
                    }
                }

                Section("Preflight") {
                    if let err = model.payloadError {
                        Label(err, systemImage: "xmark.octagon.fill")
                            .foregroundColor(.red)
                    }
                    if let p = model.verifiedPayload {
                        let targetLabel = ["navi48": "Navi 48", "navi44": "Navi 44", "rdna4": "RDNA 4"][p.targetSilicon] ?? p.targetSilicon
                        Text("Payload: Garnet \(p.garnetVersion) | GarnetAccel \(p.accelVersion) | GarnetPCIBarCompat \(p.pcibarCompatVersion) | Target: \(targetLabel) (\(p.targetPCIIDs))")
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }
                    if let pf = model.preflight {
                        ForEach(pf.checks, id: \.name) { item in
                            HStack(alignment: .top, spacing: 8) {
                                Image(systemName: iconName(level: item.level))
                                    .foregroundColor(color(level: item.level))
                                    .frame(width: 18)
                                VStack(alignment: .leading, spacing: 2) {
                                    Text(item.name).fontWeight(.medium)
                                    Text(item.detail).font(.caption).foregroundColor(.secondary)
                                }
                                Spacer()
                                Text(item.level)
                                    .font(.caption2)
                                    .padding(.horizontal, 6)
                                    .padding(.vertical, 2)
                                    .background(color(level: item.level).opacity(0.15))
                                    .cornerRadius(4)
                            }
                        }

                        VStack(alignment: .leading, spacing: 4) {
                            Label(
                                pf.barRecommendation == .fullBar
                                    ? "Recommended OpenCore Mode: \(OpenCoreMode.full.displayName)"
                                    : "Recommended OpenCore Mode: \(OpenCoreMode.modeSmall.displayName)",
                                systemImage: pf.barRecommendation == .fullBar ? "checkmark.shield" : "exclamationmark.triangle"
                            )
                            .fontWeight(.semibold)
                            Text(pf.barReason).font(.caption).foregroundColor(.secondary)
                            Text(pf.biosReminder).font(.caption).foregroundColor(.orange)
                        }

                        if pf.overallStatus == .sipSetupRequired {
                            if model.selectedInstallMode == .bootkc {
                                bootKCSIPMaintenanceCard
                            } else {
                                sipSetupGuide
                            }
                        }
                    } else {
                        Text("Running preflight checks...")
                            .foregroundColor(.secondary)
                    }

                    HStack {
                        Button("Re-run Preflight") { model.refreshAll() }
                            .disabled(model.isBusy)
                        Button {
                            model.exportDiagnosticsOneClick()
                        } label: {
                            Label("Export Diagnostics", systemImage: "square.and.arrow.up")
                        }
                        .disabled(model.isExportingDiag)
                        if model.isExportingDiag {
                            ProgressView()
                                .controlSize(.small)
                        }
                        Spacer()
                    }
                    if !model.diagExportMessage.isEmpty {
                        Text(model.diagExportMessage)
                            .font(.caption)
                            .foregroundColor(model.diagExportFailed ? .red : .green)
                            .textSelection(.enabled)
                    }
                }

                Section("Install & Upgrade") {
                    Picker("Install Mode", selection: Binding(
                        get: { model.selectedInstallMode },
                        set: { model.setInstallModeByUser($0) }
                    )) {
                        Text(OpenCoreInstallMode.auxkc.displayName).tag(OpenCoreInstallMode.auxkc)
                        Text(OpenCoreInstallMode.bootkc.displayName).tag(OpenCoreInstallMode.bootkc)
                    }
                    .pickerStyle(.segmented)

                    Text(
                        model.selectedInstallMode == .bootkc
                            ? "Full SIP (0x00000000) is for daily BootKC runtime without /Library/Extensions or AuxKC writes. Because macOS protects /Library/GPUBundles (SF_RESTRICTED), temporarily disable Filesystem Protections (csr-active-config 0x0002 or 0x0003, or Recovery) before installing or upgrading GarnetMetal.bundle and firmware under \(GarnetPaths.firmwareDir), then configure OpenCore Assistant in Full SIP BootKC mode to re-lock SIP to 0x00000000."
                            : "AuxKC mode installs Garnet kexts into /Library/Extensions (rebuilding AuxKC with SIP 0x0003 and SSV sealed), GarnetMetal.bundle, and translation services. Preserves third-party kexts and migrates v0.1.0 app-denylist.txt into \(GarnetPaths.nativeSupportDir)."
                    )
                        .font(.caption)
                        .foregroundColor(.secondary)

                    VStack(alignment: .leading, spacing: 4) {
                        Label("macOS Software Update Warning", systemImage: "exclamationmark.triangle.fill")
                            .font(.caption).bold()
                            .foregroundColor(.orange)
                        Text(
                            model.selectedInstallMode == .bootkc
                                ? "BootKC late-binding dynamically verifies SystemKernelExtensions.kc after macOS 26.x point updates and fails closed to safe VESA if Apple shifts an ABI slot. Keep GarnetRecover.efi installed and test updates with garnet=0 fallback ready."
                                : PreflightChecker.macOSUpdateWarning
                        )
                            .font(.caption2)
                            .foregroundColor(.secondary)
                    }
                    .padding(8)
                    .background(Color.orange.opacity(0.1))
                    .cornerRadius(6)

                    Toggle("Install Vulkan ICD (\(GarnetPaths.vulkanICDPath) & radv-app)", isOn: $model.installVulkanICD)
                    Text("Default ON: installs RADV Vulkan ICD and radv-app helper (uncheck to omit Vulkan ICD; Metal and OpenGL apps still use GarnetMetal directly).")
                        .font(.caption2)
                        .foregroundColor(.secondary)

                    let needsNavi48Ack = model.requiresExperimentalNavi48Ack && !model.allowExperimentalNavi48
                    if model.requiresExperimentalNavi48Ack {
                        Toggle("Enable experimental Navi 48 support", isOn: $model.allowExperimentalNavi48)
                    }

                    let installReady = (model.preflight?.canInstall == true)

                    if model.preflight?.amfiReady == false {
                        Label(
                            "AMFI / Trust Anchor is not active yet: run OpenCore Assistant before rebooting or macOS will boot to a grey screen with cursor only.",
                            systemImage: "exclamationmark.triangle.fill"
                        )
                        .font(.caption)
                        .foregroundColor(.orange)
                    }

                    if let bs = model.installedBundleState, bs.driverKextMatchesPayload == false {
                        Label(
                            model.selectedInstallMode == .bootkc
                                ? "Loaded Garnet.kext (\(bs.loadedDriverUUID ?? "unknown")) does not match this release payload (\(bs.expectedDriverUUID ?? "unknown")). Run OpenCore Assistant -> Configure OpenCore in Full SIP BootKC mode to update EFI/OC/Kexts/ and reboot."
                                : "Loaded Garnet.kext (\(bs.loadedDriverUUID ?? "unknown")) does not match this release payload (\(bs.expectedDriverUUID ?? "unknown")). Run Install / Upgrade Driver and reboot.",
                            systemImage: "exclamationmark.triangle.fill"
                        )
                        .font(.caption)
                        .foregroundColor(.orange)
                    }

                    if model.selectedInstallMode == .bootkc,
                       let pf = model.preflight,
                       pf.sip.filesystemProtectionsDisabled,
                       (model.justCompletedBootKCInstall || model.installedBundleState?.matchesCurrentPayload == true) {
                        relockFullSIPCard
                    }

                    HStack(spacing: 12) {
                        Button {
                            model.runInstall(dryRun: true)
                        } label: {
                            Label("Dry-Run Plan", systemImage: "doc.text.magnifyingglass")
                        }
                        .disabled(model.isBusy || !installReady || needsNavi48Ack)

                        Button {
                            if model.preflight?.amfiReady == false {
                                showAMFIWarningConfirm = true
                            } else {
                                model.runInstall(dryRun: false)
                            }
                        } label: {
                            Label("Install / Upgrade Driver…", systemImage: "square.and.arrow.down")
                        }
                        .buttonStyle(.borderedProminent)
                        .disabled(model.isBusy || !installReady || needsNavi48Ack)

                        Spacer()
                    }
                }

                Section("Uninstall") {
                    let uninstallBlockedByFullSIP = (model.preflight?.sip.filesystemProtectionsDisabled == false)
                        && (model.installedBundleState?.anyProtectedBundlePresent == true)
                    Toggle("Also remove saved app-denylist.txt", isOn: $model.removeDenylistOnUninstall)
                    Text(
                        model.selectedInstallMode == .bootkc
                            ? "Removes Garnet Data-volume bundles, staged firmware, and legacy v0.1.0 runtime files from \(GarnetPaths.nativeSupportDir) and system directories (AuxKC is rebuilt only if Garnet AuxKC kexts are installed). Temporarily disable Filesystem Protections (0x0002 or 0x0003, or Recovery) before uninstalling /Library/GPUBundles on a Full SIP host, then use OpenCore Assistant -> Restore OpenCore… on your mounted EFI before rebooting."
                            : "Removes Garnet components and legacy v0.1.0 runtime files from \(GarnetPaths.nativeSupportDir) and system directories, then rebuilds AuxKC. Use OpenCore Assistant -> Restore OpenCore… on your mounted EFI before rebooting to revert OpenCore entries."
                    )
                        .font(.caption)
                        .foregroundColor(.secondary)

                    if uninstallBlockedByFullSIP {
                        bootKCSIPMaintenanceCard
                    }

                    HStack(spacing: 12) {
                        Button("Uninstall Dry-Run") {
                            model.runUninstall(dryRun: true)
                        }
                        .disabled(model.isBusy)

                        Button(role: .destructive) {
                            showUninstallConfirm = true
                        } label: {
                            Label("Uninstall Garnet…", systemImage: "trash")
                        }
                        .disabled(model.isBusy || uninstallBlockedByFullSIP)

                        Spacer()
                    }
                }

                Section("Execution Log") {
                    ScrollView {
                        Text(model.actionLog.isEmpty ? "No actions executed yet." : model.actionLog)
                            .font(.system(.caption, design: .monospaced))
                            .textSelection(.enabled)
                            .frame(maxWidth: .infinity, alignment: .leading)
                    }
                    .frame(height: 140)
                }
            }
            .formStyle(.grouped)
            .confirmationDialog(
                model.selectedInstallMode == .bootkc
                    ? "Remove Garnet bundles and staged firmware from this Mac? Use OpenCore Assistant -> Restore OpenCore… to remove BootKC kexts from EFI."
                    : "Remove Garnet from macOS system disk and rebuild AuxKC?",
                isPresented: $showUninstallConfirm
            ) {
                Button("Uninstall Garnet", role: .destructive) {
                    model.runUninstall(dryRun: false)
                }
                Button("Cancel", role: .cancel) {}
            }
            .alert(
                "AMFI / Trust Anchor Is Not Active Yet",
                isPresented: $showAMFIWarningConfirm
            ) {
                Button("Install Anyway (I Will Configure OpenCore Before Rebooting)") {
                    model.runInstall(dryRun: false)
                }
                Button("Cancel", role: .cancel) {}
            } message: {
                Text("Neither AMFIAnchor (with org.garnet.code-signing) nor legacy amfi=0x80 is active on this Mac yet. You MUST run OpenCore Assistant and update EFI/OC/config.plist before rebooting, or macOS will reject GarnetMetal.bundle and boot to a grey screen with a cursor only.")
            }
        }
    }

    private var headerBanner: some View {
        HStack {
            VStack(alignment: .leading, spacing: 4) {
                Text("Garnet Driver Installer")
                    .font(.title2).bold()
                Text("Bare-metal x86_64 macOS 26.x — System disk only (ESP untouched)")
                    .font(.subheadline).foregroundColor(.secondary)
            }
            Spacer()
            if let pf = model.preflight {
                statusBadge(pf.overallStatus)
            }
        }
    }

    private var sipSetupGuide: some View {
        VStack(alignment: .leading, spacing: 4) {
            Label("SIP Setup Required Before AuxKC Install", systemImage: "lock.shield")
                .fontWeight(.semibold)
                .foregroundColor(.orange)
            Text("In OpenCore config.plist set NVRAM -> Add -> 7C436110-AB2A-4BBB-A880-FE41995C9F82 -> csr-active-config = <03000000> (0x0003, SSV sealed), add csr-active-config to NVRAM -> Delete, then reboot and re-open Garnet.app. For Full SIP BootKC daily runtime, temporarily disable Filesystem Protections (0x0002 or 0x0003, or Recovery) to stage /Library/GPUBundles before re-locking SIP to 0x00000000.")
                .font(.caption)
        }
        .padding(8)
        .background(Color.orange.opacity(0.1))
        .cornerRadius(6)
    }

    private var bootKCSIPMaintenanceCard: some View {
        VStack(alignment: .leading, spacing: 6) {
            Label("Full SIP Locks /Library/GPUBundles Read-Only", systemImage: "lock.shield")
                .fontWeight(.semibold)
                .foregroundColor(.orange)
            Text("macOS Full SIP protects /Library/GPUBundles even for administrators. Click below to temporarily unlock Filesystem Protection (0x0002) in OpenCore for one reboot so Garnet can install, upgrade, or uninstall GarnetMetal.bundle. After completing the change, Garnet.app will prompt you to re-lock Full SIP (0x00000000) in one click.")
                .font(.caption)
            HStack(spacing: 8) {
                if model.activeOpenCoreConfigURL == nil,
                   let part = model.selectedEFIPartition,
                   !part.isMounted {
                    Button {
                        model.mountSelectedEFI()
                    } label: {
                        Label("Mount EFI", systemImage: "externaldrive.badge.plus")
                    }
                    .controlSize(.small)
                    .disabled(model.isBusy || model.isMountingEFI)
                }
                Button {
                    applyBootKCSipAction(unlockFs: true)
                } label: {
                    Label(
                        model.activeOpenCoreConfigURL != nil
                            ? "Temporarily Unlock Filesystem Protection (0x0002)"
                            : "Temporarily Unlock Filesystem Protection (0x0002)…",
                        systemImage: "lock.open.fill"
                    )
                }
                .buttonStyle(.borderedProminent)
                .controlSize(.small)
                .disabled(model.isBusy || model.isMountingEFI)
                Spacer()
            }
            if !model.sipActionMessage.isEmpty {
                Text(model.sipActionMessage)
                    .font(.caption2)
                    .foregroundColor(model.sipActionFailed ? .red : .green)
            }
        }
        .padding(8)
        .background(Color.orange.opacity(0.1))
        .cornerRadius(6)
    }

    private var relockFullSIPCard: some View {
        let efiUpToDate = (model.bootKCEFIKextsUpToDate == true)
        return VStack(alignment: .leading, spacing: 6) {
            if efiUpToDate {
                Label("Re-lock Full SIP (0x00000000) for Daily BootKC Mode", systemImage: "checkmark.shield.fill")
                    .fontWeight(.semibold)
                    .foregroundColor(.green)
                Text("Data-volume bundles and EFI/OC/Kexts/ both match this release payload. Click below to re-lock Full SIP (0x00000000) in OpenCore, then reboot into daily Full SIP mode.")
                    .font(.caption)
                HStack(spacing: 8) {
                    Button {
                        applyBootKCSipAction(unlockFs: false)
                    } label: {
                        Label("Re-lock Full SIP (0x00000000) in OpenCore", systemImage: "lock.shield.fill")
                    }
                    .buttonStyle(.borderedProminent)
                    .controlSize(.small)
                    .disabled(model.isBusy || model.isMountingEFI)
                    Spacer()
                }
            } else {
                Label("Next Step: Update EFI/OC/Kexts/ in OpenCore Assistant", systemImage: "exclamationmark.triangle.fill")
                    .fontWeight(.semibold)
                    .foregroundColor(.orange)
                Text(
                    model.bootKCEFIKextsUpToDate == false
                        ? "Install / Upgrade Driver only updated Data-volume bundles and firmware; EFI/OC/Kexts/ still contains older kexts. Open OpenCore Assistant and run Configure OpenCore (Full SIP BootKC mode) to update EFI/OC/Kexts/ and re-lock SIP before rebooting."
                        : "Install / Upgrade Driver only updates Data-volume bundles and firmware, not EFI/OC/Kexts/. Mount your EFI and run Configure OpenCore (Full SIP BootKC mode) in OpenCore Assistant to stage the updated kexts and re-lock SIP before rebooting."
                )
                .font(.caption)
                HStack(spacing: 8) {
                    if model.activeOpenCoreConfigURL == nil,
                       let part = model.selectedEFIPartition,
                       !part.isMounted {
                        Button {
                            model.mountSelectedEFI()
                        } label: {
                            Label("Mount EFI", systemImage: "externaldrive.badge.plus")
                        }
                        .controlSize(.small)
                        .disabled(model.isBusy || model.isMountingEFI)
                    }
                    Button {
                        model.selectedSection = .opencore
                    } label: {
                        Label("Open OpenCore Assistant", systemImage: "checklist")
                    }
                    .buttonStyle(.borderedProminent)
                    .controlSize(.small)
                    .disabled(model.isBusy)
                    Spacer()
                }
            }
            if !model.sipActionMessage.isEmpty {
                Text(model.sipActionMessage)
                    .font(.caption2)
                    .foregroundColor(model.sipActionFailed ? .red : .green)
            }
        }
        .padding(8)
        .background((efiUpToDate ? Color.green : Color.orange).opacity(0.1))
        .cornerRadius(6)
    }

    private func applyBootKCSipAction(unlockFs: Bool) {
        if let active = model.activeOpenCoreConfigURL,
           FileManager.default.fileExists(atPath: active.path) {
            model.setOpenCoreBootKCSipFsMode(unlockFs: unlockFs, at: active)
        } else {
            let panel = NSOpenPanel()
            panel.canChooseFiles = true
            panel.canChooseDirectories = true
            panel.allowedContentTypes = [UTType.propertyList, UTType.folder]
            panel.prompt = unlockFs ? "Unlock FS-SIP (0x0002)" : "Re-lock Full SIP"
            panel.message = "Select your mounted EFI folder, OC folder, or config.plist"
            if panel.runModal() == .OK, let u = panel.url {
                model.setOpenCoreBootKCSipFsMode(unlockFs: unlockFs, at: u)
            }
        }
    }

    private func statusBadge(_ s: PreflightStatus) -> some View {
        let (label, col): (String, Color) = {
            switch s {
            case .ready: return ("READY", .green)
            case .sipSetupRequired: return ("SIP SETUP NEEDED", .orange)
            case .blocked: return ("BLOCKED", .red)
            }
        }()
        return Text(label)
            .font(.caption).bold()
            .padding(.horizontal, 10)
            .padding(.vertical, 5)
            .background(col.opacity(0.18))
            .foregroundColor(col)
            .cornerRadius(6)
    }

    private func iconName(level: String) -> String {
        switch level {
        case "PASS": return "checkmark.circle.fill"
        case "INFO": return "info.circle.fill"
        case "WARN": return "exclamationmark.triangle.fill"
        default: return "xmark.octagon.fill"
        }
    }

    private func color(level: String) -> Color {
        switch level {
        case "PASS": return .green
        case "INFO": return .blue
        case "WARN": return .orange
        default: return .red
        }
    }
}

struct MediaExtensionGuidanceCard: View {
    @ObservedObject var model: GarnetAppModel
    let status: MediaExtensionStatus

    var body: some View {
        let isEnabled = status.enabled
        let accent: Color = isEnabled ? .green : .orange

        VStack(alignment: .leading, spacing: 6) {
            Label(titleText, systemImage: isEnabled ? "checkmark.circle.fill" : "film.stack")
                .font(.caption).bold()
                .foregroundColor(accent)

            Text(detailText)
                .font(.caption2)
                .foregroundColor(.secondary)

            if let path = status.bundlePath, !path.hasPrefix("/Applications/") {
                Text("Tip: Copy Garnet.app into /Applications so AV1/VP9 hardware decode stays available after ejecting the installer disk image.")
                    .font(.caption2)
                    .foregroundColor(.orange)
            }

            if !isEnabled {
                HStack(spacing: 10) {
                    Button {
                        model.openMediaExtensionSettings()
                    } label: {
                        Label("Open Login Items & Extensions…", systemImage: "gearshape")
                    }
                    .buttonStyle(.borderedProminent)
                    .controlSize(.small)

                    Button {
                        model.registerMediaExtension()
                    } label: {
                        Label("Register Extension", systemImage: "arrow.triangle.2.circlepath")
                    }
                    .controlSize(.small)
                    .disabled(model.isBusy || model.isRegisteringMediaExtension)

                    Button("Refresh Status") {
                        model.refreshAll()
                    }
                    .controlSize(.small)
                    .disabled(model.isBusy || model.isRegisteringMediaExtension)

                    if model.isRegisteringMediaExtension {
                        ProgressView()
                            .controlSize(.small)
                    }
                }
            }

            if !model.mediaExtensionActionMessage.isEmpty {
                Text(model.mediaExtensionActionMessage)
                    .font(.caption2)
                    .foregroundColor(model.mediaExtensionActionFailed ? .orange : .green)
            }
        }
        .padding(8)
        .background(accent.opacity(0.1))
        .cornerRadius(6)
    }

    private var titleText: String {
        switch status.state {
        case .enabled:
            return "AV1 / VP9 Hardware Decode Enabled (MediaExtension)"
        case .disabled:
            return "Garnet Video Decoder Is Disabled in System Settings"
        case .registeredNotEnabled:
            return "One-Time Toggle Needed for AV1 / VP9 Hardware Decode"
        case .embeddedNotRegistered:
            return "Register & Enable Garnet Video Decoder for AV1 / VP9 Decode"
        case .notEmbedded:
            return "Garnet Video Decoder Not Embedded"
        }
    }

    private var detailText: String {
        if status.enabled {
            return "Garnet Video Decoder is registered and enabled for system-wide AV1 and VP9 hardware decode."
        }
        return status.actionGuidance
            ?? "macOS keeps third-party MediaExtensions off by default under SIP until approved once. Open \(GarnetPaths.mediaExtensionSettingsPath) and toggle Garnet Video Decoder on."
    }
}
