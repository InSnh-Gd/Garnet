import SwiftUI
import AppKit
import UniformTypeIdentifiers
#if canImport(GarnetCore)
import GarnetCore
#endif

struct StatusTroubleshootView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var manualProcName: String = ""
    @State private var showClearDenylistConfirm: Bool = false
    @State private var showClearSavedTuningConfirm: Bool = false
    @State private var showTechnicalDetails: Bool = false
    @State private var showVideoCheckDetails: Bool = false
    @State private var showPowerDetails: Bool = false
    @State private var fanTargetPct: Double = 50.0
    @State private var fanSliderInitialized: Bool = false
    @State private var odCurveSpecText: String = ""
    @State private var odCurveInitialized: Bool = false
    @State private var odCurveValidationError: String? = nil
    @State private var odZeroRpmEnable: Bool = false
    @State private var odZeroRpmStopTempC: Int = 0
    @State private var odZeroRpmHysteresisC: Int = 0
    @State private var odZeroRpmInitialized: Bool = false
    @State private var odPptOffsetPct: Double = 0.0
    @State private var odPptInitialized: Bool = false

    var body: some View {
        VStack(spacing: 0) {
            HStack {
                VStack(alignment: .leading, spacing: 4) {
                    Text("Status")
                        .font(.title2).bold()
                    Text("Live driver health, cooling, video decoding, and troubleshooting tools.")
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

            if let st = model.runtimeStatus, st.bootWatchdog.state == .parked {
                BootWatchdogParkedBanner(model: model, status: st.bootWatchdog)
            }

            if let bs = model.installedBundleState, bs.driverKextMatchesPayload == false {
                let mismatchSummary = bs.mismatchedLoadedKexts.isEmpty
                    ? "Garnet.kext"
                    : bs.mismatchedLoadedKexts.joined(separator: ", ")
                HStack(alignment: .top, spacing: 10) {
                    Image(systemName: "exclamationmark.triangle.fill")
                        .foregroundColor(.orange)
                    VStack(alignment: .leading, spacing: 4) {
                        Text("Loaded Driver Does Not Match This Release")
                            .font(.subheadline).bold()
                        Text(
                            model.selectedInstallMode == .bootkc
                                ? "Version mismatch detected (\(mismatchSummary)). Apply your Full SIP (BootKC) configuration on the OpenCore tab and reboot."
                                : "Version mismatch detected (\(mismatchSummary)). Run Install or Upgrade on the Install tab and reboot."
                        )
                        .font(.caption)
                    }
                    Spacer()
                    Button(model.selectedInstallMode == .bootkc ? "Open OpenCore" : "Open Install") {
                        model.selectedSection = (model.selectedInstallMode == .bootkc) ? .opencore : .install
                    }
                    .controlSize(.small)
                }
                .padding(12)
                .background(Color.orange.opacity(0.12))
                Divider()
            }

            Form {
                Section("Overview") {
                    if let st = model.runtimeStatus {
                        let activeVideoReport = model.videoSelfcheckReport ?? st.hardwareVideo

                        Grid(alignment: .leading, horizontalSpacing: 16, verticalSpacing: 8) {
                            GridRow {
                                Text("Driver")
                                    .foregroundColor(.secondary)
                                HStack(spacing: 6) {
                                    Text(driverOverviewLabel(st))
                                        .fontWeight(.medium)
                                        .foregroundColor(driverOverviewColor(st))
                                    if st.runningKextVersionMismatch {
                                        Text("Update Needed")
                                            .font(.caption2.weight(.semibold))
                                            .padding(.horizontal, 6)
                                            .padding(.vertical, 1)
                                            .background(Color.orange.opacity(0.18))
                                            .foregroundColor(.orange)
                                            .cornerRadius(4)
                                    }
                                }
                            }
                            GridRow {
                                Text("Displays")
                                    .foregroundColor(.secondary)
                                Text(displayOverviewLabel(st))
                                    .foregroundColor(multiDisplayColor(st.multiDisplay.badge))
                            }
                            GridRow {
                                Text("Thermal & Fan")
                                    .foregroundColor(.secondary)
                                Text(thermalOverviewLabel(st))
                                    .foregroundColor(st.thermalStatus != nil || st.fanStatus != nil ? .primary : .secondary)
                            }
                            GridRow {
                                Text("Security")
                                    .foregroundColor(.secondary)
                                Text(securityOverviewLabel(st))
                                    .foregroundColor(securityOverviewColor(st))
                            }
                            GridRow {
                                Text("Hardware Video")
                                    .foregroundColor(.secondary)
                                HStack(spacing: 8) {
                                    Text(activeVideoReport.summary)
                                        .foregroundColor(videoSummaryColor(activeVideoReport))
                                    if st.mediaExtension.needsUserAction {
                                        Button("Open Extensions…") {
                                            model.openMediaExtensionSettings()
                                        }
                                        .buttonStyle(.link)
                                        .font(.caption)
                                    }
                                }
                            }
                        }

                        if let recNotice = st.recoveryCompleteNotice {
                            Label {
                                Text("Safe-boot recovery completed: \(recNotice.replacingOccurrences(of: "\n", with: " · "))")
                                    .font(.caption)
                            } icon: {
                                Image(systemName: "arrow.uturn.backward.circle.fill")
                            }
                            .foregroundColor(.blue)
                            .padding(.top, 4)
                        }

                        if st.smuTelemetryState == .unverified {
                            Label {
                                Text(smuUnverifiedWarning(st))
                                    .font(.caption)
                            } icon: {
                                Image(systemName: "exclamationmark.triangle.fill")
                            }
                            .foregroundColor(st.smuMetricsPlausible == false ? .red : .orange)
                            .padding(.top, 4)
                        }

                        if st.mediaExtension.needsUserAction {
                            MediaExtensionGuidanceCard(model: model, status: st.mediaExtension)
                        }

                        DisclosureGroup("Technical Details", isExpanded: $showTechnicalDetails) {
                            technicalDetailsGrid(st)
                                .padding(.top, 6)
                        }
                    } else {
                        HStack(spacing: 8) {
                            ProgressView().controlSize(.small)
                            Text("Collecting driver status...")
                                .font(.caption)
                                .foregroundColor(.secondary)
                        }
                    }
                }

                if let st = model.runtimeStatus {
                    hardwareVideoSection(model.videoSelfcheckReport ?? st.hardwareVideo)

                    if let fan = st.fanStatus {
                        fanControlSection(fan)
                    } else if let saved = model.savedTuningStatus,
                              saved.profileExists || saved.daemon.installed {
                        savedTuningFallbackSection(saved)
                    }

                    powerManagementSection(st)
                }

                Section("Metal App Denylist") {
                    Text("Exclude apps from Garnet Metal acceleration if they crash or render incorrectly. WindowServer is always exempt.")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    FileDropRow(
                        systemImage: "app.dashed",
                        message: "Drop an app here or choose one to exclude from Garnet Metal",
                        buttonTitle: "Choose App…",
                        disabled: model.isBusy,
                        onPick: pickAppToDenylist,
                        onDropURL: { model.addDenylistApp(at: $0) }
                    )

                    HStack {
                        TextField("Process name (for example AdobeIllustrator)", text: $manualProcName)
                            .textFieldStyle(.roundedBorder)
                        Button("Add Process") {
                            let v = manualProcName
                            manualProcName = ""
                            model.addDenylistProc(v)
                        }
                        .disabled(model.isBusy || manualProcName.trimmingCharacters(in: .whitespaces).isEmpty)

                        Button("Clear All…", role: .destructive) {
                            showClearDenylistConfirm = true
                        }
                        .disabled(model.isBusy || model.denylistEntries.isEmpty)
                    }

                    if model.denylistEntries.isEmpty {
                        Text("No apps excluded.")
                            .font(.caption)
                            .foregroundColor(.secondary)
                    } else {
                        ForEach(model.denylistEntries) { entry in
                            HStack {
                                Text(entry.rawLine)
                                    .font(.system(.caption, design: .monospaced))
                                Spacer()
                                Button("Remove Entry") {
                                    model.removeDenylistEntry(entry)
                                }
                                .buttonStyle(.borderless)
                                .disabled(model.isBusy)
                            }
                        }
                    }
                }

                CacheManagementSectionView(model: model)

                Section("AuxKC Recovery") {
                    Text("After a macOS update clears AuxKC extensions, rebuild the extension cache here without reinstalling bundles or changing your EFI.")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    HStack(spacing: 12) {
                        Button {
                            model.runRebuildAux(dryRun: true)
                        } label: {
                            Label("Check Layout", systemImage: "checkmark.shield")
                        }
                        .disabled(model.isBusy)

                        Button {
                            model.runRebuildAux(dryRun: false)
                        } label: {
                            Label("Rebuild AuxKC…", systemImage: "arrow.triangle.2.circlepath")
                        }
                        .buttonStyle(.borderedProminent)
                        .disabled(model.isBusy)

                        if model.isBusy {
                            ProgressView().controlSize(.small)
                        }
                        Spacer()
                    }
                }

                Section("Export Diagnostics") {
                    Text("Save a sanitized diagnostics archive with driver logs, display info, and system status for troubleshooting. Personal paths and hardware IDs are scrubbed.")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    HStack(spacing: 12) {
                        Button {
                            model.exportDiagnosticsOneClick()
                        } label: {
                            Label("Export to Desktop", systemImage: "square.and.arrow.up")
                        }
                        .buttonStyle(.borderedProminent)
                        .disabled(model.isExportingDiag)

                        Button("Save As…") {
                            exportDiagnostics()
                        }
                        .disabled(model.isExportingDiag)

                        if let exportedURL = model.lastExportedDiagURL {
                            Button("Reveal in Finder") {
                                NSWorkspace.shared.activateFileViewerSelecting([exportedURL])
                            }
                        }

                        if model.isExportingDiag {
                            ProgressView()
                                .controlSize(.small)
                        }
                    }

                    if !model.diagExportMessage.isEmpty {
                        Text(model.diagExportMessage)
                            .font(.caption)
                            .foregroundColor(model.diagExportFailed ? .red : .green)
                            .textSelection(.enabled)
                    }
                }
            }
            .formStyle(.grouped)
            .onAppear {
                syncExpandedDisclosures()
            }
            .onChange(of: model.videoSelfcheckReport) {
                if model.videoSelfcheckReport != nil {
                    showVideoCheckDetails = true
                }
            }
            .onChange(of: model.runtimeStatus?.hardwareVideo.passed) {
                syncExpandedDisclosures()
            }
            .onChange(of: model.runtimeStatus?.hardwareVideo.degraded) {
                syncExpandedDisclosures()
            }
            .confirmationDialog(
                "Remove all \(model.denylistEntries.count) excluded \(model.denylistEntries.count == 1 ? "app" : "apps")?",
                isPresented: $showClearDenylistConfirm,
                titleVisibility: .visible
            ) {
                Button("Clear Denylist", role: .destructive) {
                    model.clearDenylist()
                }
                Button("Cancel", role: .cancel) {}
            }
            .confirmationDialog(
                "Clear saved fan and power profile?",
                isPresented: $showClearSavedTuningConfirm,
                titleVisibility: .visible
            ) {
                Button("Clear Saved Profile", role: .destructive) {
                    model.clearSavedTuningProfile()
                }
                Button("Cancel", role: .cancel) {}
            } message: {
                Text("Deletes /Library/Application Support/Garnet/tuning-profile.json and removes the com.garnet.fan-profile boot daemon. Live driver settings remain active until reset or reboot.")
            }
        }
    }

    private func syncExpandedDisclosures() {
        if let st = model.runtimeStatus {
            let video = model.videoSelfcheckReport ?? st.hardwareVideo
            if !video.passed || video.degraded || model.videoSelfcheckReport != nil {
                showVideoCheckDetails = true
            }
            let powerAlert = [st.powerFeatures.gfxOffBadge, st.powerFeatures.dalDmubBadge, st.powerFeatures.subVPBadge]
                .contains(where: { $0 == "Faulted" || $0 == "Refused" || $0 == "Quarantined" })
                || st.s3Telemetry.isQuarantined
                || st.runPmTelemetry.isQuarantined
            if powerAlert {
                showPowerDetails = true
            }
        }
    }

    @ViewBuilder
    private func technicalDetailsGrid(_ st: RuntimeStatusReport) -> some View {
        Grid(alignment: .leading, horizontalSpacing: 16, verticalSpacing: 6) {
            GridRow {
                Text("Garnet.kext:").bold()
                Text(st.driverAttached ? "Loaded" : (st.driverLoaded ? "Loaded (Parked)" : "Not loaded"))
                    .foregroundColor(st.driverAttached ? .green : (st.driverLoaded ? .orange : .secondary))
                Text("GarnetAccel.kext:").bold()
                Text(st.accelLoaded ? "Loaded" : "Not loaded")
                    .foregroundColor(st.accelLoaded ? .green : .secondary)
            }
            GridRow {
                Text("GarnetHDAU.kext:").bold()
                Text(st.hdauLoaded ? (st.hdauState.map { "Loaded (\($0))" } ?? "Loaded") : "Not loaded")
                    .foregroundColor(st.hdauLoaded ? .green : .secondary)
                Text("SMCGarnetGPU.kext:").bold()
                Text(st.smcLoaded ? "Loaded" : "Not loaded")
                    .foregroundColor(st.smcLoaded ? .green : .secondary)
            }
            GridRow {
                Text("GarnetPCIBarCompat:").bold()
                Text(st.pciBarCompatLoaded ? "Loaded (\(st.iopciCompatMatchMode ?? "?"))" : "Not loaded")
                Text("IOPCIFamily UUID:").bold()
                Text(st.iopciCompatUUID ?? "n/a")
                    .font(.system(.caption, design: .monospaced))
                    .textSelection(.enabled)
            }
            GridRow {
                Text("BAR0 Aperture:").bold()
                Text(st.bar0CurrentMB.map { "\($0) MB" } ?? "unknown")
                Text("Display:").bold()
                Text(st.displayPrimaryStatus ?? "unknown")
            }
            GridRow {
                Text("AppleVTD / IOMMU:").bold()
                Text(st.iommuSummary)
                    .font(.system(.caption, design: .monospaced))
                    .foregroundColor(st.iommuStatus == "refused-killswitch" ? .orange : (st.iommuActive == true ? .green : .secondary))
                    .gridCellColumns(3)
            }
            GridRow {
                Text("Multi-Display (DP / HDMI):").bold()
                Text(st.multiDisplay.summary)
                    .font(.system(.caption, design: .monospaced))
                    .foregroundColor(multiDisplayColor(st.multiDisplay.badge))
                    .gridCellColumns(3)
            }
            GridRow {
                Text("Installed Payload:").bold()
                Text(st.installedVersion ?? "none")
                Text("Vulkan ICD:").bold()
                Text(st.vulkanInstalled ? "Installed" : "Not installed")
            }
            if let runningVer = st.loadedDriverVersion {
                GridRow {
                    Text("Running Kext:").bold()
                    Text(st.loadedDriverBuild.map { "\(runningVer) (build \($0))" } ?? runningVer)
                        .foregroundColor(st.runningKextVersionMismatch ? .orange : .green)
                        .gridCellColumns(3)
                }
                if st.runningKextVersionMismatch {
                    GridRow {
                        Text("Version Mismatch:").bold()
                        Text("Running kext (\(runningVer)) differs from installed macOS payload (\(st.installedVersion ?? "none")). Update EFI/OC/Kexts or AuxKC and reboot.")
                            .foregroundColor(.orange)
                            .gridCellColumns(3)
                    }
                }
            }
            GridRow {
                Text("VideoToolbox Bridge:").bold()
                Text(st.videoToolboxBridgeInstalled ? "Installed" : "Not installed")
                    .foregroundColor(st.videoToolboxBridgeInstalled ? .green : .secondary)
                Text("VT Launcher:").bold()
                Text(st.videoToolboxBridgeInstalled ? "garnetctl vt-run -- <cmd>" : "n/a")
                    .font(.system(.caption, design: .monospaced))
            }
            GridRow {
                Text("VA-GVA Driver:").bold()
                Text(st.vaDriverInstalled ? "Installed" : "Not installed")
                    .foregroundColor(st.vaDriverInstalled ? .green : .secondary)
                Text("MediaExtension:").bold()
                Text(mediaExtBadge(st.mediaExtension))
                    .foregroundColor(mediaExtColor(st.mediaExtension))
            }
            if let thermal = st.thermalStatus {
                GridRow {
                    Text("Thermal:").bold()
                    Text(thermal)
                        .font(.system(.caption, design: .monospaced))
                        .gridCellColumns(3)
                }
            }
            GridRow {
                Text("SMU Telemetry:").bold()
                Text(smuTelemetryLabel(st))
                    .foregroundColor(smuTelemetryColor(st))
                Text("SMU Driver IF:").bold()
                Text(st.smuDriverIfVersion ?? "n/a")
                    .font(.system(.caption, design: .monospaced))
            }
            GridRow {
                Text("AMFI Trust Mode:").bold()
                Text(st.securityPosture.amfiState.displayName)
                    .foregroundColor(st.securityPosture.amfiState == .enabledViaAMFIAnchor ? .green : (st.amfiDisabledByBootArg ? .secondary : .orange))
                Text("AMFIAnchor Status:").bold()
                Text(st.amfiAnchorInstallStatus.map { "InstallStatus=\($0)" } ?? (st.amfiAnchorLoaded ? "Present" : "Not loaded"))
                    .font(.system(.caption, design: .monospaced))
            }
            GridRow {
                Text("Authenticated Root (SSV):").bold()
                Text(st.securityPosture.authenticatedRootState.displayName)
                    .foregroundColor(authRootColor(st.securityPosture.authenticatedRootState))
                Text("SIP Policy:").bold()
                Text(st.securityPosture.sipKextFsState.displayName(csrHex: st.securityPosture.csrActiveConfigHex))
                    .font(.system(.caption, design: .monospaced))
            }
            GridRow {
                Text("Boot Watchdog:").bold()
                Text(watchdogLabel(st.bootWatchdog))
                    .foregroundColor(watchdogColor(st.bootWatchdog))
                Text("Failed Boot Count:").bold()
                Text("\(st.bootWatchdog.failCount)")
            }
        }
        .font(.caption)
    }

    @ViewBuilder
    private func powerManagementSection(_ st: RuntimeStatusReport) -> some View {
        Section("Power Management") {
            HStack(spacing: 12) {
                Label("Idle Sleep: \(st.powerFeatures.gfxOffBadge)", systemImage: "moon.zzz")
                    .font(.caption)
                    .foregroundColor(powerBadgeColor(st.powerFeatures.gfxOffBadge))
                Text("·")
                    .foregroundColor(.secondary)
                Label("Display Firmware: \(st.powerFeatures.dalDmubBadge)", systemImage: "display")
                    .font(.caption)
                    .foregroundColor(powerBadgeColor(st.powerFeatures.dalDmubBadge))
                Spacer()
            }

            DisclosureGroup("Power Management Details", isExpanded: $showPowerDetails) {
                VStack(alignment: .leading, spacing: 8) {
                    Grid(alignment: .leading, horizontalSpacing: 16, verticalSpacing: 6) {
                        GridRow {
                            Text("Idle GPU Sleep (GFXOFF):").bold()
                            Text(st.powerFeatures.gfxOffBadge)
                                .foregroundColor(powerBadgeColor(st.powerFeatures.gfxOffBadge))
                            Text(powerHint(for: "gfxoff", badge: st.powerFeatures.gfxOffBadge))
                                .foregroundColor(.secondary)
                        }
                        GridRow {
                            Text("Display Power Firmware (DMUB):").bold()
                            Text(st.powerFeatures.dalDmubBadge)
                                .foregroundColor(powerBadgeColor(st.powerFeatures.dalDmubBadge))
                            Text(powerHint(for: "dmub", badge: st.powerFeatures.dalDmubBadge))
                                .foregroundColor(.secondary)
                        }
                        GridRow {
                            Text("Memory Power Saving (SubVP):").bold()
                            Text(st.powerFeatures.subVPBadge)
                                .foregroundColor(powerBadgeColor(st.powerFeatures.subVPBadge))
                            Text(powerHint(for: "subvp", badge: st.powerFeatures.subVPBadge))
                                .foregroundColor(.secondary)
                        }
                        if st.s3Telemetry.isAvailable {
                            GridRow {
                                Text("S3 Deep Sleep:").bold()
                                Text(st.s3Telemetry.badge)
                                    .foregroundColor(powerBadgeColor(st.s3Telemetry.badge))
                                VStack(alignment: .leading, spacing: 2) {
                                    Text(st.s3Telemetry.summary)
                                        .font(.system(.caption, design: .monospaced))
                                    Text(s3Hint(st.s3Telemetry))
                                        .foregroundColor(.secondary)
                                }
                            }
                        }
                        if st.runPmTelemetry.isAvailable {
                            GridRow {
                                Text("Runtime PM (BACO):").bold()
                                Text(st.runPmTelemetry.badge)
                                    .foregroundColor(powerBadgeColor(st.runPmTelemetry.badge))
                                VStack(alignment: .leading, spacing: 2) {
                                    Text(st.runPmTelemetry.summary)
                                        .font(.system(.caption, design: .monospaced))
                                    Text(runPmHint(st.runPmTelemetry))
                                        .foregroundColor(.secondary)
                                }
                            }
                        }
                        if let pat = st.patStatus {
                            GridRow {
                                Text("Write-Combining (PAT):").bold()
                                Text(pat)
                                    .font(.system(.caption, design: .monospaced))
                                Text("All-core write-combining is enabled by default for GPU memory performance.")
                                    .foregroundColor(.secondary)
                            }
                        }
                    }
                    .font(.caption)

                    if let fams2 = st.powerFeatures.dalDmubFams2Ver {
                        Text("Display firmware version: \(fams2)")
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }
                }
                .padding(.top, 6)
            }
        }
    }

    private func driverOverviewLabel(_ st: RuntimeStatusReport) -> String {
        let state = st.driverAttached ? "Running" : (st.driverLoaded ? "Parked" : "Not loaded")
        let ver = st.loadedDriverVersion ?? st.installedVersion
        if let ver, !ver.isEmpty {
            return "\(state) (\(ver))"
        }
        return state
    }

    private func driverOverviewColor(_ st: RuntimeStatusReport) -> Color {
        if st.runningKextVersionMismatch { return .orange }
        if st.driverAttached { return .green }
        if st.driverLoaded { return .orange }
        return .secondary
    }

    private func displayOverviewLabel(_ st: RuntimeStatusReport) -> String {
        if !st.multiDisplay.summary.isEmpty && st.multiDisplay.badge != "Unavailable" {
            return st.multiDisplay.summary
        }
        return st.displayPrimaryStatus ?? "Unknown"
    }

    private func thermalOverviewLabel(_ st: RuntimeStatusReport) -> String {
        if let thermal = st.thermalStatus, !thermal.isEmpty {
            return thermal
        }
        if let fan = st.fanStatus {
            let rpm = fan.fanRPM.map { "\($0) RPM" } ?? "n/a"
            let pwm = fan.fanPWMPct.map { "\($0)%" } ?? "n/a"
            return "\(rpm) (\(pwm), \(fan.modeDisplayLabel))"
        }
        return "Unavailable"
    }

    private func securityOverviewLabel(_ st: RuntimeStatusReport) -> String {
        let base = "\(st.securityPosture.authenticatedRootState.displayName) · \(st.securityPosture.amfiState.displayName)"
        if st.bootWatchdog.state == .parked {
            return "\(base) · Watchdog Parked"
        }
        return base
    }

    private func securityOverviewColor(_ st: RuntimeStatusReport) -> Color {
        if st.bootWatchdog.state == .parked { return .orange }
        if st.securityPosture.authenticatedRootState == .sealed && st.securityPosture.amfiState == .enabledViaAMFIAnchor {
            return .green
        }
        return .primary
    }

    private func authRootColor(_ state: AuthenticatedRootState) -> Color {
        switch state {
        case .sealed: return .green
        case .unauthenticated: return .orange
        case .unknown: return .secondary
        }
    }

    private func smuTelemetryLabel(_ st: RuntimeStatusReport) -> String {
        switch st.smuTelemetryState {
        case .verified:
            return "Verified"
        case .unverified:
            return st.smuMetricsPlausible == false ? "Unverified (range check failed)" : "Unverified"
        case .unavailable:
            return "Unavailable"
        }
    }

    private func smuTelemetryColor(_ st: RuntimeStatusReport) -> Color {
        switch st.smuTelemetryState {
        case .verified: return .green
        case .unverified: return st.smuMetricsPlausible == false ? .red : .orange
        case .unavailable: return .secondary
        }
    }

    private func smuUnverifiedWarning(_ st: RuntimeStatusReport) -> String {
        let ver = st.smuDriverIfVersion ?? "unknown"
        let rangeNote = st.smuMetricsPlausible == false ? " Sensor range check failed." : ""
        return "SMU firmware interface \(ver) is outside the verified telemetry layout (0x2e to 0x33 on Navi 44, 0x2e to 0x36 on Navi 48).\(rangeNote) Reported clocks and sensors may be inaccurate."
    }

    private func watchdogLabel(_ status: BootWatchdogStatus) -> String {
        switch status.state {
        case .healthy: return "Healthy"
        case .armed: return "Armed\(status.failCount > 0 ? " (\(status.failCount))" : "")"
        case .parked: return "Parked (GPU acceleration paused)"
        case .bypassed: return "Bypassed"
        case .unavailable: return "Unavailable"
        }
    }

    private func watchdogColor(_ status: BootWatchdogStatus) -> Color {
        switch status.state {
        case .healthy: return .green
        case .armed: return .secondary
        case .parked: return .orange
        case .bypassed, .unavailable: return .secondary
        }
    }

    private func pickAppToDenylist() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.allowedContentTypes = [UTType.applicationBundle]
        panel.prompt = "Exclude App"
        if panel.runModal() == .OK, let u = panel.url {
            model.addDenylistApp(at: u)
        }
    }

    private func exportDiagnostics() {
        let panel = NSSavePanel()
        panel.nameFieldStringValue = DiagnosticsManager.defaultDiagnosticsArchiveURL().lastPathComponent
        panel.allowedContentTypes = [UTType.gzip]
        if panel.runModal() == .OK, let outURL = panel.url {
            model.exportDiagnostics(to: outURL, revealInFinder: true)
        }
    }

    @ViewBuilder
    private func fanControlSection(_ fan: GarnetFanSnapshot) -> some View {
        let bounds = fan.sliderBounds
        let lo = Double(bounds.lowerBound)
        let hi = Double(max(bounds.lowerBound + 1, bounds.upperBound))
        let effectiveTarget = min(hi, max(lo, fanSliderInitialized ? fanTargetPct : Double(fan.userPct > 0 ? fan.userPct : bounds.lowerBound)))

        Section("GPU Fan Control") {
            Grid(alignment: .leading, horizontalSpacing: 16, verticalSpacing: 6) {
                GridRow {
                    Text("Mode:").bold()
                    Text(fan.modeDisplayLabel)
                        .foregroundColor(fan.overrideActive ? .orange : (fan.allowed ? .primary : .secondary))
                    Text("Current Speed:").bold()
                    Text("\(fan.fanRPM.map { "\($0) RPM" } ?? "n/a") (\(fan.fanPWMPct.map { "\($0)%" } ?? "n/a"))")
                        .font(.system(.caption, design: .monospaced))
                }
                GridRow {
                    Text("Safe Range:").bold()
                    Text("\(bounds.lowerBound)% to \(bounds.upperBound)%")
                        .font(.system(.caption, design: .monospaced))
                    Text("Control Source:").bold()
                    Text(fan.source)
                        .font(.system(.caption, design: .monospaced))
                        .foregroundColor(.secondary)
                }
            }
            .font(.caption)

            if fan.allowed {
                HStack(spacing: 12) {
                    Text("Target Speed:")
                        .font(.caption)
                    Slider(
                        value: Binding(
                            get: { effectiveTarget },
                            set: {
                                fanSliderInitialized = true
                                fanTargetPct = $0.rounded()
                            }
                        ),
                        in: lo...hi,
                        step: 1
                    )
                    .disabled(model.isBusy)
                    Text("\(Int(effectiveTarget.rounded()))%")
                        .font(.system(.caption, design: .monospaced))
                        .frame(width: 40, alignment: .trailing)
                    Button("Apply Fan Speed") {
                        model.setFanSpeed(pct: Int(effectiveTarget.rounded()))
                    }
                    .disabled(model.isBusy)
                    Button("Restore Auto") {
                        fanSliderInitialized = false
                        model.resetFanAuto()
                    }
                    .disabled(model.isBusy)
                }
                Text("Manual speed sets a minimum floor. The GPU still ramps to 100% automatically under high temperatures.")
                    .font(.caption)
                    .foregroundColor(.secondary)
            } else {
                Text("Manual fan control is unavailable (\(fan.reason ?? "read-only")). Monitoring remains active.")
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            if fan.allowed || (fan.od?.available == true) {
                VStack(alignment: .leading, spacing: 2) {
                    Toggle("Save fan and power changes across reboots", isOn: $model.persistFanSettingsAcrossReboots)
                        .disabled(model.isBusy)
                    Text("Stores custom curves, Zero-RPM, fan floor, and power limit in /Library/Application Support/Garnet/tuning-profile.json and installs the com.garnet.fan-profile boot daemon. S3 sleep wake is restored automatically by the driver.")
                        .font(.caption)
                        .foregroundColor(.secondary)
                }
            }

            if let od = fan.od, od.available {
                overDriveControlsSection(od)
            }

            if let saved = model.savedTuningStatus {
                Divider()
                savedTuningStatusBlock(saved, allowApplyNow: fan.allowed || (fan.od?.available == true))
            }
        }
    }

    @ViewBuilder
    private func savedTuningFallbackSection(_ saved: GarnetTuningSavedStatus) -> some View {
        Section("Saved Fan & Power Profile") {
            savedTuningStatusBlock(saved, allowApplyNow: false)
        }
    }

    @ViewBuilder
    private func savedTuningStatusBlock(_ saved: GarnetTuningSavedStatus, allowApplyNow: Bool) -> some View {
        VStack(alignment: .leading, spacing: 6) {
            if let loadErr = saved.profileLoadError {
                Label("Saved tuning profile is invalid and will not be applied at boot: \(loadErr)", systemImage: "xmark.octagon.fill")
                    .font(.caption)
                    .foregroundColor(.red)
            } else if let file = saved.profileFile, !file.profiles.isEmpty {
                HStack(spacing: 8) {
                    Label(
                        "Saved Boot Profile (\(file.profiles.count) GPU\(file.profiles.count == 1 ? "" : "s"))",
                        systemImage: "checkmark.circle.fill"
                    )
                    .font(.caption).bold()
                    .foregroundColor(.green)

                    Text(savedDaemonStatusLabel(saved.daemon))
                        .font(.caption)
                        .foregroundColor(savedDaemonStatusColor(saved.daemon))
                    Spacer()
                }

                ForEach(file.profiles.indices, id: \.self) { idx in
                    Text(savedProfileSummaryLine(file.profiles[idx]))
                        .font(.system(.caption, design: .monospaced))
                        .foregroundColor(.secondary)
                        .textSelection(.enabled)
                }
            } else {
                HStack(spacing: 8) {
                    Text("No saved boot tuning profile.")
                        .font(.caption)
                        .foregroundColor(.secondary)
                    if saved.daemon.installed || saved.daemon.isSymlink {
                        Text(savedDaemonStatusLabel(saved.daemon))
                            .font(.caption)
                            .foregroundColor(savedDaemonStatusColor(saved.daemon))
                    }
                    Spacer()
                }
            }

            if saved.profileExists || saved.daemon.installed || saved.daemon.isSymlink {
                HStack(spacing: 10) {
                    if allowApplyNow {
                        Button {
                            model.applySavedTuningProfile()
                        } label: {
                            Label("Apply Saved Now", systemImage: "play.circle")
                        }
                        .controlSize(.small)
                        .disabled(model.isBusy || saved.profileFile == nil)
                    }

                    Button(role: .destructive) {
                        showClearSavedTuningConfirm = true
                    } label: {
                        Label("Clear Saved Profile…", systemImage: "trash")
                    }
                    .controlSize(.small)
                    .disabled(model.isBusy)

                    Spacer()
                }
            }
        }
    }

    private func savedDaemonStatusLabel(_ daemon: GarnetFanDaemonStatus) -> String {
        if daemon.isSymlink {
            return "Boot daemon blocked (symlink)"
        }
        if daemon.installed && daemon.loaded {
            return "Boot daemon active"
        }
        if daemon.installed {
            return "Boot daemon installed (runs at boot)"
        }
        return "Boot daemon not installed"
    }

    private func savedDaemonStatusColor(_ daemon: GarnetFanDaemonStatus) -> Color {
        if daemon.isSymlink { return .red }
        if daemon.installed { return .green }
        return .orange
    }

    private func savedProfileSummaryLine(_ profile: GarnetGpuTuningProfile) -> String {
        var parts: [String] = []
        if let curve = profile.fanCurve {
            parts.append("curve=\(curve.formatSpec())")
        }
        if let floor = profile.fanFloorPct {
            parts.append("floor=\(floor)%")
        }
        if let zr = profile.zeroRpm {
            if zr.enable {
                let stopText = zr.stopTempC.map { "\($0)C" } ?? "stock"
                parts.append("zero-rpm=on(\(stopText), hyst=\(zr.hysteresisC)C)")
            } else {
                parts.append("zero-rpm=off")
            }
        }
        if let ppt = profile.pptOffsetPct {
            parts.append("ppt=\(ppt > 0 ? "+" : "")\(ppt)%")
        }
        let body = parts.isEmpty ? "empty" : parts.joined(separator: ", ")
        return "\(profile.gpu.displayLabel): \(body)"
    }

    @ViewBuilder
    private func overDriveControlsSection(_ od: GarnetOdSnapshot) -> some View {
        let defaultCurveSpec = od.curvePoints.isEmpty
            ? ""
            : GarnetFanCurve(points: od.curvePoints).formatSpec()
        let activeCurveSpec = odCurveInitialized ? odCurveSpecText : defaultCurveSpec
        let safeStopMax = min(od.tempMaxC, GarnetFanControl.safeZeroRpmStopMaxC)
        let stopLo = min(od.tempMinC, safeStopMax)
        let stopHi = max(stopLo, safeStopMax)
        let activeZeroEnable = odZeroRpmInitialized ? odZeroRpmEnable : od.zeroRpmEnable
        let activeStopTemp = min(stopHi, max(stopLo, odZeroRpmInitialized ? odZeroRpmStopTempC : (od.zeroRpmStopTempC > 0 ? od.zeroRpmStopTempC : od.baselineZeroRpmStopTempC)))
        let activeHyst = min(GarnetFanControl.maxZeroRpmHysteresisC, max(0, odZeroRpmInitialized ? odZeroRpmHysteresisC : od.zeroRpmHysteresisC))
        let pptLo = Double(od.pptMinPct)
        let pptHi = Double(max(od.pptMinPct + 1, od.pptMaxPct))
        let activePpt = min(pptHi, max(pptLo, odPptInitialized ? odPptOffsetPct : Double(od.pptOffsetPct)))

        DisclosureGroup("Fan Curve & Power Limit") {
            VStack(alignment: .leading, spacing: 10) {
                if od.allowed && od.fanCurveSupported {
                    VStack(alignment: .leading, spacing: 4) {
                        Text("5-Point Fan Curve (\(od.tempMinC) to \(od.tempMaxC) °C, \(od.pwmMinPct)% to \(od.pwmMaxPct)%)")
                            .font(.caption).bold()
                        HStack(spacing: 8) {
                            TextField(
                                "40:25,55:35,70:55,80:75,90:100",
                                text: Binding(
                                    get: { activeCurveSpec },
                                    set: {
                                        odCurveInitialized = true
                                        odCurveSpecText = $0
                                        odCurveValidationError = nil
                                    }
                                )
                            )
                            .font(.system(.caption, design: .monospaced))
                            .textFieldStyle(.roundedBorder)
                            .disabled(model.isBusy)

                            Button("Apply Curve") {
                                do {
                                    let parsed = try GarnetFanControl.parseFanCurveSpec(activeCurveSpec)
                                    try GarnetFanControl.validateFanCurve(
                                        parsed,
                                        tempMin: od.tempMinC,
                                        tempMax: od.tempMaxC,
                                        pwmMin: od.pwmMinPct,
                                        pwmMax: od.pwmMaxPct
                                    )
                                    odCurveValidationError = nil
                                    model.setFanCurve(parsed)
                                } catch {
                                    odCurveValidationError = error.localizedDescription
                                }
                            }
                            .disabled(model.isBusy)
                        }
                        if let err = odCurveValidationError {
                            Text(err)
                                .font(.caption)
                                .foregroundColor(.red)
                        }
                    }
                }

                if od.allowed && od.zeroRpmSupported {
                    VStack(alignment: .leading, spacing: 4) {
                        Text("Zero-RPM Fan Stop (\(stopLo) to \(stopHi) °C, stock \(od.baselineZeroRpmStopTempC) °C)")
                            .font(.caption).bold()
                        HStack(spacing: 12) {
                            Toggle("Enable Zero-RPM", isOn: Binding(
                                get: { activeZeroEnable },
                                set: {
                                    odZeroRpmInitialized = true
                                    odZeroRpmEnable = $0
                                }
                            ))
                            .font(.caption)
                            .disabled(model.isBusy)

                            Stepper("Stop: \(activeStopTemp) °C", value: Binding(
                                get: { activeStopTemp },
                                set: {
                                    odZeroRpmInitialized = true
                                    odZeroRpmStopTempC = $0
                                }
                            ), in: stopLo...stopHi)
                            .font(.caption)
                            .disabled(model.isBusy)

                            Stepper("Hysteresis: \(activeHyst) °C", value: Binding(
                                get: { activeHyst },
                                set: {
                                    odZeroRpmInitialized = true
                                    odZeroRpmHysteresisC = $0
                                }
                            ), in: 0...GarnetFanControl.maxZeroRpmHysteresisC)
                            .font(.caption)
                            .disabled(model.isBusy)

                            Button("Apply Zero-RPM") {
                                model.setFanZeroRpm(
                                    enable: activeZeroEnable,
                                    stopTempC: activeStopTemp,
                                    hysteresisC: activeHyst
                                )
                            }
                            .disabled(model.isBusy)
                        }
                    }
                } else {
                    Text("Zero-RPM control is not exposed by this GPU's firmware limits.")
                        .font(.caption)
                        .foregroundColor(.secondary)
                }

                if od.pptAllowed && od.pptSupported && od.pptMinPct < od.pptMaxPct {
                    VStack(alignment: .leading, spacing: 4) {
                        Text("Power Limit Offset (\(od.pptMinPct)% to +\(od.pptMaxPct)%)")
                            .font(.caption).bold()
                        HStack(spacing: 12) {
                            Slider(
                                value: Binding(
                                    get: { activePpt },
                                    set: {
                                        odPptInitialized = true
                                        odPptOffsetPct = $0.rounded()
                                    }
                                ),
                                in: pptLo...pptHi,
                                step: 1
                            )
                            .disabled(model.isBusy)

                            let roundedPpt = Int(activePpt.rounded())
                            Text("\(roundedPpt > 0 ? "+" : "")\(roundedPpt)%")
                                .font(.system(.caption, design: .monospaced))
                                .frame(width: 48, alignment: .trailing)

                            Button("Apply Power Limit") {
                                model.setPptLimit(offsetPct: Int(activePpt.rounded()))
                            }
                            .disabled(model.isBusy)

                            Button("Reset Power Limit") {
                                odPptInitialized = false
                                model.resetPptLimit()
                            }
                            .disabled(model.isBusy)
                        }
                    }
                } else {
                    Text("Power limit tuning is unavailable or locked on this GPU.")
                        .font(.caption)
                        .foregroundColor(.secondary)
                }

                if od.allowed || od.pptAllowed {
                    HStack {
                        Text("Saved curve and power settings are re-applied after sleep (\(od.s3ReapplyCount) restored).")
                            .font(.caption)
                            .foregroundColor(.secondary)
                        Spacer()
                        Button("Reset Fan & Power to Stock") {
                            fanSliderInitialized = false
                            odCurveInitialized = false
                            odZeroRpmInitialized = false
                            odPptInitialized = false
                            odCurveValidationError = nil
                            model.resetOdStock()
                        }
                        .disabled(model.isBusy)
                    }
                }
            }
            .padding(.top, 6)
        }
        .font(.caption)
    }

    private func mediaExtBadge(_ status: MediaExtensionStatus) -> String {
        switch status.state {
        case .enabled: return "Enabled"
        case .disabled: return "Disabled in System Settings"
        case .registeredNotEnabled: return "Needs approval in System Settings"
        case .embeddedNotRegistered: return "Not yet registered"
        case .notEmbedded: return "Not embedded"
        }
    }

    private func mediaExtColor(_ status: MediaExtensionStatus) -> Color {
        switch status.state {
        case .enabled: return .green
        case .disabled, .registeredNotEnabled, .embeddedNotRegistered: return .orange
        case .notEmbedded: return .secondary
        }
    }

    @ViewBuilder
    private func hardwareVideoSection(_ videoRep: HardwareVideoSelfcheckReport) -> some View {
        Section("Hardware Video") {
            HStack(spacing: 10) {
                Text(videoRep.summary)
                    .font(.caption).bold()
                    .foregroundColor(videoSummaryColor(videoRep))
                Spacer()
                if model.isRunningVideoSelfcheck {
                    ProgressView().controlSize(.small)
                }
                Button {
                    model.runHardwareVideoSelfcheck()
                } label: {
                    Label("Run Video Check", systemImage: "play.rectangle")
                }
                .disabled(model.isBusy || model.isRunningVideoSelfcheck)
            }

            if !videoRep.remedies.isEmpty {
                VStack(alignment: .leading, spacing: 4) {
                    ForEach(videoRep.remedies, id: \.self) { remedy in
                        Text(remedy)
                            .font(.caption)
                            .foregroundColor(.orange)
                    }
                }
            }

            DisclosureGroup("Check Details (\(videoRep.checks.count))", isExpanded: $showVideoCheckDetails) {
                Grid(alignment: .leading, horizontalSpacing: 12, verticalSpacing: 6) {
                    ForEach(videoRep.checks) { item in
                        GridRow {
                            Text(videoStatusBadge(item.status))
                                .font(.system(.caption2, design: .monospaced)).bold()
                                .foregroundColor(videoStatusColor(item.status))
                            Text(item.name).bold()
                            Text(item.detail)
                                .foregroundColor(.secondary)
                                .textSelection(.enabled)
                        }
                    }
                }
                .font(.caption)
                .padding(.top, 6)
            }
        }
    }

    private func videoStatusBadge(_ status: VideoCheckStatus) -> String {
        switch status {
        case .pass: return "PASS"
        case .warn: return "WARN"
        case .fail: return "FAIL"
        case .skipped: return "SKIP"
        }
    }

    private func videoStatusColor(_ status: VideoCheckStatus) -> Color {
        switch status {
        case .pass: return .green
        case .warn: return .orange
        case .fail: return .red
        case .skipped: return .secondary
        }
    }

    private func videoSummaryColor(_ report: HardwareVideoSelfcheckReport) -> Color {
        if !report.passed { return .red }
        if report.degraded { return .orange }
        return .green
    }

    private func multiDisplayColor(_ badge: String) -> Color {
        switch badge {
        case "Active": return .green
        case "Probing", "Sleep", "Unplugged": return .blue
        case "Faulted": return .orange
        default: return .secondary
        }
    }

    private func powerBadgeColor(_ badge: String) -> Color {
        switch badge {
        case "Active": return .green
        case "Sleeping", "Waking", "Suspended": return .blue
        case "Off": return .secondary
        case "Not needed": return .secondary
        case "Blocked", "Refused", "Faulted", "Fallback": return .orange
        case "Quarantined": return .red
        default: return .secondary
        }
    }

    private func s3Hint(_ telemetry: S3Telemetry) -> String {
        if telemetry.isQuarantined {
            return "S3 wake failed and entered quarantine. Reboot to recover and turn off ACPI S3 Deep Sleep on the OpenCore tab."
        }
        if telemetry.isRefused {
            return "Sleep was safely blocked by the driver. Turn off ACPI S3 Deep Sleep on the OpenCore tab if you do not need it."
        }
        return "Controlled under Experimental Power Options on the OpenCore tab."
    }

    private func runPmHint(_ telemetry: RunPmTelemetry) -> String {
        if telemetry.isQuarantined {
            return "Runtime power management failed to wake and entered quarantine. Reboot and turn it off on the OpenCore tab."
        }
        if telemetry.audioPresent == true && telemetry.audioInD3 == false {
            return "Waiting for GPU display audio to enter low power. Requires no active displays."
        }
        return "For idle headless or secondary GPUs with no active displays or audio."
    }

    private func powerHint(for feature: String, badge: String) -> String {
        switch feature {
        case "gfxoff":
            switch badge {
            case "Active": return "GPU enters low-power sleep when idle."
            case "Refused": return "Driver kept idle sleep off for safety on this system."
            case "Faulted": return "Disabled after a wake issue. Turn off Idle GPU Sleep on the OpenCore tab."
            default: return "Disabled in OpenCore settings. Re-enable on the OpenCore tab to reduce idle GPU power draw."
            }
        case "dmub":
            switch badge {
            case "Active": return "Hardware-assisted display power management is active."
            case "Fallback": return "Using VBIOS display firmware fallback."
            default: return "Disabled or using VBIOS fallback. Re-enable on the OpenCore tab for normal power management."
            }
        case "subvp":
            switch badge {
            case "Active": return "Deprecated due to occasional 4K high-refresh flicker. Turn off on the OpenCore tab for daily use."
            case "Not needed": return "Not needed for your current displays."
            case "Fallback": return "Using standard display mode."
            default: return "Deprecated and off by default."
            }
        default:
            return ""
        }
    }
}

struct BootWatchdogParkedBanner: View {
    @ObservedObject var model: GarnetAppModel
    let status: BootWatchdogStatus

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            Label(
                "Garnet is paused to prevent a boot loop",
                systemImage: "exclamationmark.triangle.fill"
            )
            .font(.headline)
            .foregroundColor(.orange)

            Text("Garnet paused GPU acceleration after \(status.failCount) incomplete boots. macOS is using a basic safe display so you can recover.")
                .font(.callout)

            HStack(spacing: 10) {
                Button {
                    model.resetBootWatchdog()
                } label: {
                    Label("Reset Watchdog & Re-enable", systemImage: "arrow.clockwise.circle.fill")
                }
                .buttonStyle(.borderedProminent)
                .disabled(model.isBusy)

                Button("Export Diagnostics") {
                    model.exportDiagnosticsOneClick()
                }
                .disabled(model.isExportingDiag)

                if model.isBusy {
                    ProgressView().controlSize(.small)
                }
            }

            Text("Reboot once after resetting so Garnet can load normally again.")
                .font(.caption)
                .foregroundColor(.secondary)
        }
        .padding(14)
        .background(Color.orange.opacity(0.12))
        .overlay(
            RoundedRectangle(cornerRadius: 8)
                .stroke(Color.orange.opacity(0.45), lineWidth: 1)
        )
        .padding(.horizontal, 20)
        .padding(.vertical, 12)
    }
}
