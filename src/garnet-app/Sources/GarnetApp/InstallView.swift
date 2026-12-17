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
    @State private var showCheckDetails = false
    @State private var showActivityLog = false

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
                    Section("AV1 & VP9 Hardware Video") {
                        MediaExtensionGuidanceCard(model: model, status: me)
                    }
                }

                Section("System Check") {
                    if let err = model.payloadError {
                        Label(err, systemImage: "xmark.octagon.fill")
                            .foregroundColor(.red)
                    }

                    if let pf = model.preflight {
                        let attentionItems = pf.checks.filter { $0.level != "PASS" && $0.level != "INFO" }
                        let passCount = pf.checks.filter { $0.level == "PASS" }.count

                        HStack(alignment: .center, spacing: 10) {
                            Image(systemName: summaryIcon(pf.overallStatus))
                                .font(.title3)
                                .foregroundColor(summaryColor(pf.overallStatus))
                            VStack(alignment: .leading, spacing: 2) {
                                Text(summaryTitle(pf.overallStatus))
                                    .fontWeight(.semibold)
                                Text(summarySubtitle(pf, passCount: passCount))
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }
                            Spacer()
                        }

                        if !attentionItems.isEmpty {
                            VStack(alignment: .leading, spacing: 6) {
                                ForEach(attentionItems, id: \.name) { item in
                                    preflightRow(item)
                                }
                            }
                        }

                        if pf.barRecommendation != .fullBar {
                            Label(
                                "Recommended OpenCore mode: \(OpenCoreMode.modeSmall.displayName). Check BIOS Above 4G Decoding and Re-Size BAR before enabling Full-BAR.",
                                systemImage: "exclamationmark.triangle"
                            )
                            .font(.caption)
                            .foregroundColor(.orange)
                        }

                        if pf.overallStatus == .sipSetupRequired {
                            if model.selectedInstallMode == .bootkc {
                                bootKCSIPMaintenanceCard
                            } else {
                                sipSetupGuide
                            }
                        }

                        DisclosureGroup("System Check Details", isExpanded: $showCheckDetails) {
                            VStack(alignment: .leading, spacing: 8) {
                                if let p = model.verifiedPayload {
                                    let targetLabel = siliconLabel(p.targetSilicon)
                                    Text("Components: Garnet \(p.garnetVersion), GarnetAccel \(p.accelVersion), GarnetPCIBarCompat \(p.pcibarCompatVersion) (\(targetLabel), PCI IDs: \(p.targetPCIIDs))")
                                        .font(.caption)
                                        .foregroundColor(.secondary)
                                }

                                ForEach(pf.checks, id: \.name) { item in
                                    preflightRow(item)
                                }

                                Divider()

                                VStack(alignment: .leading, spacing: 4) {
                                    Text("Recommended OpenCore Mode: \(pf.barRecommendation == .fullBar ? OpenCoreMode.full.displayName : OpenCoreMode.modeSmall.displayName)")
                                        .font(.caption)
                                        .fontWeight(.semibold)
                                    Text(pf.barReason)
                                        .font(.caption)
                                        .foregroundColor(.secondary)
                                    Text(pf.biosReminder)
                                        .font(.caption)
                                        .foregroundColor(.orange)
                                }
                            }
                            .padding(.top, 4)
                        }
                    } else {
                        HStack(spacing: 8) {
                            ProgressView().controlSize(.small)
                            Text("Checking this Mac...")
                                .foregroundColor(.secondary)
                        }
                    }

                    HStack(spacing: 10) {
                        Button("Re-check") { model.refreshAll() }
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

                Section("Release Channel & Updates") {
                    Picker("Release Channel", selection: Binding(
                        get: { model.selectedReleaseChannel },
                        set: { model.setReleaseChannel($0) }
                    )) {
                        Text("Stable").tag(ReleaseChannel.stable)
                        Text("Cutting Edge").tag(ReleaseChannel.cuttingEdge)
                    }
                    .pickerStyle(.segmented)
                    .disabled(model.isCheckingForUpdates || model.isBusy)

                    Text(
                        model.selectedReleaseChannel == .stable
                            ? "Stable tracks signed production releases and is recommended for daily use."
                            : "Cutting Edge tracks prerelease builds with newer features and automatically graduates to Stable GA releases."
                    )
                    .font(.caption)
                    .foregroundColor(.secondary)

                    if let ch = model.channelStatus {
                        Grid(alignment: .leading, horizontalSpacing: 16, verticalSpacing: 6) {
                            GridRow {
                                Text("Installed:").bold()
                                Text(ch.installed.map { "\($0.version.canonicalString) (\($0.channel.displayName))" } ?? "Not installed")
                                    .font(.system(.caption, design: .monospaced))
                                Text("Bundled:").bold()
                                Text(ch.bundled.map { "\($0.version.canonicalString) (\($0.channel.displayName))" } ?? "Unavailable")
                                    .font(.system(.caption, design: .monospaced))
                            }
                            if let lastVer = ch.lastKnownLatestVersion {
                                GridRow {
                                    Text("Latest Known:").bold()
                                    Text(lastVer)
                                        .font(.system(.caption, design: .monospaced))
                                    Text("Last Checked:").bold()
                                    Text(ch.lastCheckedISO8601 ?? "Saved")
                                        .font(.system(.caption, design: .monospaced))
                                        .foregroundColor(.secondary)
                                }
                            }
                        }
                        .font(.caption)

                        if let cfgErr = ch.configLoadError {
                            Label(cfgErr, systemImage: "exclamationmark.triangle.fill")
                                .font(.caption)
                                .foregroundColor(.red)
                        }

                        if let transition = ch.bundledTransition {
                            Text("Bundled payload vs installed: \(transition.reason)")
                                .font(.caption)
                                .foregroundColor(
                                    !transition.allowed ? .orange : (transition.kind == .upToDate ? .secondary : .green)
                                )
                        }
                    }

                    HStack(spacing: 10) {
                        Button {
                            model.checkForChannelUpdates()
                        } label: {
                            Label("Check for Updates", systemImage: "arrow.triangle.2.circlepath")
                        }
                        .disabled(model.isCheckingForUpdates || model.isBusy)

                        if let releaseURL = model.channelUpdateResult?.releaseURL ?? model.channelStatus?.lastKnownReleaseURL {
                            Button {
                                model.openVerifiedReleaseURL(releaseURL)
                            } label: {
                                Label("Open Release Page", systemImage: "safari")
                            }
                        }

                        if model.isCheckingForUpdates {
                            ProgressView()
                                .controlSize(.small)
                        }
                        Spacer()
                    }

                    if !model.channelActionMessage.isEmpty {
                        Text(model.channelActionMessage)
                            .font(.caption)
                            .foregroundColor(model.channelActionFailed ? .red : .green)
                            .textSelection(.enabled)
                    }
                }

                Section("Install & Upgrade") {
                    Picker("Install Mode", selection: Binding(
                        get: { model.selectedInstallMode },
                        set: { model.setInstallModeByUser($0) }
                    )) {
                        Text("AuxKC").tag(OpenCoreInstallMode.auxkc)
                        Text("Full SIP (BootKC)").tag(OpenCoreInstallMode.bootkc)
                    }
                    .pickerStyle(.segmented)

                    Text(
                        model.selectedInstallMode == .bootkc
                            ? "Loads Garnet from your OpenCore EFI so macOS can keep full SIP enabled for daily use. Filesystem protection only needs a temporary unlock during installation or removal."
                            : "Installs Garnet into macOS system extensions with a sealed system volume and partial SIP."
                    )
                    .font(.caption)
                    .foregroundColor(.secondary)

                    VStack(alignment: .leading, spacing: 4) {
                        Label("Before macOS Updates", systemImage: "exclamationmark.triangle.fill")
                            .font(.caption).bold()
                            .foregroundColor(.orange)
                        Text(
                            model.selectedInstallMode == .bootkc
                                ? "Switch OpenCore from Full-BAR to 256 MiB Small-BAR before installing a macOS update, and keep GarnetRecover.efi ready in case Apple changes kernel internals."
                                : "Before installing a macOS update, disable Garnet (garnet=0) and switch Full-BAR to 256 MiB Small-BAR in OpenCore, or restore your backup config first."
                        )
                        .font(.caption)
                        .foregroundColor(.secondary)
                    }
                    .padding(8)
                    .background(Color.orange.opacity(0.1))
                    .cornerRadius(6)

                    VStack(alignment: .leading, spacing: 2) {
                        Toggle("Install Vulkan driver (RADV)", isOn: $model.installVulkanICD)
                        Text("Includes native Vulkan support and the radv-app helper. Metal and OpenGL work either way.")
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }

                    let needsNavi48Ack = model.requiresExperimentalNavi48Ack && !model.allowExperimentalNavi48
                    if model.requiresExperimentalNavi48Ack {
                        Toggle("Enable experimental Navi 48 support", isOn: $model.allowExperimentalNavi48)
                    }

                    let installReady = (model.preflight?.canInstall == true)

                    if model.preflight?.amfiReady == false {
                        Label(
                            "Configure OpenCore before rebooting so macOS can trust Garnet's graphics bundle.",
                            systemImage: "exclamationmark.triangle.fill"
                        )
                        .font(.caption)
                        .foregroundColor(.orange)
                    }

                    if let bs = model.installedBundleState, bs.driverKextMatchesPayload == false {
                        let mismatchSummary = bs.mismatchedLoadedKexts.isEmpty
                            ? "Garnet.kext"
                            : bs.mismatchedLoadedKexts.joined(separator: ", ")
                        Label(
                            model.selectedInstallMode == .bootkc
                                ? "Loaded kext version mismatch (\(mismatchSummary)). Apply your Full SIP (BootKC) configuration on the OpenCore tab and reboot."
                                : "Loaded kext version mismatch (\(mismatchSummary)). Run Install or Upgrade below and reboot.",
                            systemImage: "exclamationmark.triangle.fill"
                        )
                        .font(.caption)
                        .foregroundColor(.orange)
                    }

                    if model.selectedInstallMode == .bootkc,
                       let pf = model.preflight,
                       (model.bootKCEFIKextsUpToDate == false
                        || (pf.sip.filesystemProtectionsDisabled
                            && (model.justCompletedBootKCInstall || model.installedBundleState?.matchesCurrentPayload == true))) {
                        relockFullSIPCard
                    }

                    HStack(spacing: 12) {
                        Button {
                            model.runInstall(dryRun: true)
                        } label: {
                            Label("Preview Changes", systemImage: "doc.text.magnifyingglass")
                        }
                        .disabled(model.isBusy || !installReady || needsNavi48Ack)

                        Button {
                            if model.preflight?.amfiReady == false {
                                showAMFIWarningConfirm = true
                            } else {
                                model.runInstall(dryRun: false)
                            }
                        } label: {
                            Label("Install or Upgrade…", systemImage: "square.and.arrow.down")
                        }
                        .buttonStyle(.borderedProminent)
                        .disabled(model.isBusy || !installReady || needsNavi48Ack)

                        Spacer()
                    }
                }

                Section("Uninstall") {
                    let uninstallBlockedByFullSIP = (model.preflight?.sip.filesystemProtectionsDisabled == false)
                        && (model.installedBundleState?.anyProtectedBundlePresent == true)

                    Text(
                        model.selectedInstallMode == .bootkc
                            ? "Removes Garnet system files and firmware from this Mac. Use Restore OpenCore on the OpenCore tab before rebooting to remove EFI kexts."
                            : "Removes Garnet system files from this Mac and rebuilds the extension cache. Use Restore OpenCore on the OpenCore tab before rebooting."
                    )
                    .font(.caption)
                    .foregroundColor(.secondary)

                    Toggle("Also remove saved app denylist", isOn: $model.removeDenylistOnUninstall)

                    if uninstallBlockedByFullSIP {
                        bootKCSIPMaintenanceCard
                    }

                    HStack(spacing: 12) {
                        Button("Preview Uninstall") {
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

                Section {
                    DisclosureGroup("Activity Log", isExpanded: $showActivityLog) {
                        ScrollView {
                            Text(model.actionLog.isEmpty ? "No actions run yet." : model.actionLog)
                                .font(.system(.caption, design: .monospaced))
                                .textSelection(.enabled)
                                .frame(maxWidth: .infinity, alignment: .leading)
                        }
                        .frame(height: 150)
                        .padding(.top, 4)
                    }
                }
            }
            .formStyle(.grouped)
            .onAppear {
                if let pf = model.preflight, pf.overallStatus != .ready {
                    showCheckDetails = true
                }
                if !model.actionLog.isEmpty {
                    showActivityLog = true
                }
            }
            .onChange(of: model.preflight?.overallStatus) {
                if let status = model.preflight?.overallStatus, status != .ready {
                    showCheckDetails = true
                }
            }
            .onChange(of: model.actionLog) {
                if !model.actionLog.isEmpty {
                    showActivityLog = true
                }
            }
            .confirmationDialog(
                model.selectedInstallMode == .bootkc
                    ? "Uninstall Garnet from this Mac?"
                    : "Uninstall Garnet and rebuild the extension cache?",
                isPresented: $showUninstallConfirm,
                titleVisibility: .visible
            ) {
                Button("Uninstall Garnet", role: .destructive) {
                    model.runUninstall(dryRun: false)
                }
                Button("Cancel", role: .cancel) {}
            } message: {
                Text(
                    model.selectedInstallMode == .bootkc
                        ? "This removes Garnet bundles and firmware from macOS. Use Restore OpenCore on the OpenCore tab to remove BootKC kexts from your EFI before rebooting."
                        : "This removes Garnet components from macOS and rebuilds AuxKC. Use Restore OpenCore on the OpenCore tab to revert your OpenCore config before rebooting."
                )
            }
            .alert(
                "OpenCore Trust Anchor Is Not Active Yet",
                isPresented: $showAMFIWarningConfirm
            ) {
                Button("Install Anyway") {
                    model.runInstall(dryRun: false)
                }
                Button("Cancel", role: .cancel) {}
            } message: {
                Text("Neither AMFIAnchor nor legacy amfi=0x80 is active yet. Configure OpenCore before rebooting, or macOS will reject Garnet's graphics bundle and boot to a grey screen with only a cursor.")
            }
            .alert(
                "Update OpenCore EFI Before Rebooting",
                isPresented: $model.showPostBootKCUpdateEFIAlert
            ) {
                if let activeURL = model.activeOpenCoreConfigURL {
                    Button("Update OpenCore EFI Now") {
                        model.configureOpenCore(at: activeURL)
                    }
                }
                Button("Open OpenCore Tab") {
                    model.selectedSection = .opencore
                }
                Button("Later", role: .cancel) {}
            } message: {
                Text("macOS driver files are now installed, but your OpenCore EFI still has older BootKC kexts. Do not reboot yet — update your OpenCore EFI first so macOS boots with matching kernel extensions and graphics acceleration.")
            }
        }
    }

    private var headerBanner: some View {
        HStack {
            VStack(alignment: .leading, spacing: 4) {
                HStack(spacing: 8) {
                    Text("Install Garnet")
                        .font(.title2).bold()
                    if let p = model.verifiedPayload {
                        Text("Release \(p.garnetVersion) (\(siliconLabel(p.targetSilicon)))")
                            .font(.caption)
                            .foregroundColor(.secondary)
                            .padding(.horizontal, 8)
                            .padding(.vertical, 3)
                            .background(Color.secondary.opacity(0.12))
                            .cornerRadius(5)
                    }
                }
                Text("Install, upgrade, or remove the RDNA 4 graphics driver on this Mac.")
                    .font(.subheadline)
                    .foregroundColor(.secondary)
            }
            Spacer()
            if let pf = model.preflight {
                statusBadge(pf.overallStatus)
            }
        }
    }

    @ViewBuilder
    private func preflightRow(_ item: PreflightCheckItem) -> some View {
        HStack(alignment: .top, spacing: 8) {
            Image(systemName: iconName(level: item.level))
                .foregroundColor(color(level: item.level))
                .frame(width: 16)
            VStack(alignment: .leading, spacing: 2) {
                Text(item.name)
                    .font(.caption)
                    .fontWeight(.medium)
                Text(item.detail)
                    .font(.caption)
                    .foregroundColor(.secondary)
            }
            Spacer()
        }
    }

    private var sipSetupGuide: some View {
        VStack(alignment: .leading, spacing: 6) {
            Label("Adjust SIP in OpenCore Before Installing", systemImage: "lock.shield")
                .fontWeight(.semibold)
                .foregroundColor(.orange)
            Text("Apply your AuxKC configuration on the OpenCore tab so macOS allows Garnet extensions, then reboot and return here.")
                .font(.caption)
            HStack(spacing: 8) {
                Button {
                    model.selectedSection = .opencore
                } label: {
                    Label("Open OpenCore Tab", systemImage: "checklist")
                }
                .buttonStyle(.borderedProminent)
                .controlSize(.small)
                Spacer()
            }
        }
        .padding(8)
        .background(Color.orange.opacity(0.1))
        .cornerRadius(6)
    }

    private var bootKCSIPMaintenanceCard: some View {
        VStack(alignment: .leading, spacing: 6) {
            Label("Unlock Filesystem Protection to Make Changes", systemImage: "lock.shield")
                .fontWeight(.semibold)
                .foregroundColor(.orange)
            Text("Full SIP keeps macOS graphics folders read-only. Unlock filesystem protection in OpenCore for one reboot to install or remove Garnet, then re-lock it when finished.")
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
                            ? "Unlock Filesystem Protection"
                            : "Unlock Filesystem Protection…",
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
                    .font(.caption)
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
                Label("Ready to Re-lock Full SIP", systemImage: "checkmark.shield.fill")
                    .fontWeight(.semibold)
                    .foregroundColor(.green)
                Text("Both macOS driver files and your OpenCore EFI kexts match this release. Re-lock Full SIP, then reboot.")
                    .font(.caption)
                HStack(spacing: 8) {
                    Button {
                        applyBootKCSipAction(unlockFs: false)
                    } label: {
                        Label("Re-lock Full SIP in OpenCore", systemImage: "lock.shield.fill")
                    }
                    .buttonStyle(.borderedProminent)
                    .controlSize(.small)
                    .disabled(model.isBusy || model.isMountingEFI)
                    Spacer()
                }
            } else {
                Label("Next Step: Update Your OpenCore EFI", systemImage: "exclamationmark.triangle.fill")
                    .fontWeight(.semibold)
                    .foregroundColor(.orange)
                Text(
                    model.bootKCEFIKextsUpToDate == false
                        ? "Your macOS bundles are up to date, but your EFI kexts are older. Open the OpenCore tab and apply your Full SIP (BootKC) configuration before rebooting."
                        : "Your macOS bundles are installed. Mount your EFI on the OpenCore tab and apply your Full SIP (BootKC) configuration before rebooting."
                )
                .font(.caption)
                HStack(spacing: 8) {
                    if let activeURL = model.activeOpenCoreConfigURL {
                        Button {
                            model.configureOpenCore(at: activeURL)
                        } label: {
                            Label("Update OpenCore EFI Now", systemImage: "slider.horizontal.3")
                        }
                        .buttonStyle(.borderedProminent)
                        .controlSize(.small)
                        .disabled(model.isBusy || model.isMountingEFI)
                    } else if let part = model.selectedEFIPartition,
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
                        Label("Open OpenCore Tab", systemImage: "checklist")
                    }
                    .controlSize(.small)
                    .disabled(model.isBusy)
                    Spacer()
                }
                if let ocErr = model.ocError {
                    Text(ocErr)
                        .font(.caption)
                        .foregroundColor(.red)
                }
            }
            if !model.sipActionMessage.isEmpty {
                Text(model.sipActionMessage)
                    .font(.caption)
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
            panel.prompt = unlockFs ? "Unlock Protection" : "Re-lock Full SIP"
            panel.message = "Select your mounted EFI folder, OC folder, or config.plist"
            if panel.runModal() == .OK, let u = panel.url {
                model.setOpenCoreBootKCSipFsMode(unlockFs: unlockFs, at: u)
            }
        }
    }

    private func siliconLabel(_ raw: String) -> String {
        ["navi48": "Navi 48", "navi44": "Navi 44", "rdna4": "RDNA 4"][raw] ?? raw
    }

    private func summaryIcon(_ s: PreflightStatus) -> String {
        switch s {
        case .ready: return "checkmark.circle.fill"
        case .sipSetupRequired: return "lock.shield.fill"
        case .blocked: return "xmark.octagon.fill"
        }
    }

    private func summaryColor(_ s: PreflightStatus) -> Color {
        switch s {
        case .ready: return .green
        case .sipSetupRequired: return .orange
        case .blocked: return .red
        }
    }

    private func summaryTitle(_ s: PreflightStatus) -> String {
        switch s {
        case .ready: return "Ready to install"
        case .sipSetupRequired: return "SIP update needed before installing"
        case .blocked: return "Requirements not met"
        }
    }

    private func summarySubtitle(_ pf: PreflightReport, passCount: Int) -> String {
        let modeText = pf.barRecommendation == .fullBar ? OpenCoreMode.full.displayName : OpenCoreMode.modeSmall.displayName
        return "\(passCount) of \(pf.checks.count) checks passed. Recommended OpenCore mode: \(modeText)."
    }

    private func statusBadge(_ s: PreflightStatus) -> some View {
        let (label, col): (String, Color) = {
            switch s {
            case .ready: return ("Ready", .green)
            case .sipSetupRequired: return ("SIP Setup Needed", .orange)
            case .blocked: return ("Blocked", .red)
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
                .font(.caption)
                .foregroundColor(.secondary)

            if let path = status.bundlePath, !path.hasPrefix("/Applications/") {
                Text("Move Garnet.app into /Applications so AV1 and VP9 hardware video stays available after ejecting the disk image.")
                    .font(.caption)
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

                    Button("Refresh") {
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
                    .font(.caption)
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
            return "AV1 and VP9 Hardware Video Enabled"
        case .disabled:
            return "Garnet Video Decoder Is Turned Off"
        case .registeredNotEnabled:
            return "Approve Garnet Video Decoder in System Settings"
        case .embeddedNotRegistered:
            return "Register Garnet Video Decoder"
        case .notEmbedded:
            return "Video Decoder Extension Not Included"
        }
    }

    private var detailText: String {
        switch status.state {
        case .enabled:
            return "AV1 and VP9 hardware video decoding is active across macOS."
        case .disabled, .registeredNotEnabled:
            return "macOS requires a one-time approval for third-party video decoders. Open Login Items & Extensions and turn on Garnet Video Decoder."
        case .embeddedNotRegistered:
            return "Copy Garnet.app to /Applications, click Register Extension, then turn on Garnet Video Decoder in Login Items & Extensions."
        case .notEmbedded:
            return "This build of Garnet.app does not include the AV1 and VP9 MediaExtension."
        }
    }
}
