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
                Text("Runtime Status, App Denylist & Diagnostics")
                    .font(.title2).bold()
                Spacer()
                Button("Refresh Status") { model.refreshAll() }
                    .disabled(model.isBusy)
            }
            .padding(.horizontal, 20)
            .padding(.vertical, 14)
            Divider()

            if let st = model.runtimeStatus, st.bootWatchdog.state == .parked {
                BootWatchdogParkedBanner(model: model, status: st.bootWatchdog)
            }

            if let bs = model.installedBundleState, bs.driverKextMatchesPayload == false {
                HStack(alignment: .top, spacing: 10) {
                    Image(systemName: "exclamationmark.triangle.fill")
                        .foregroundColor(.orange)
                    VStack(alignment: .leading, spacing: 4) {
                        Text("Loaded Garnet.kext Does Not Match This Release")
                            .font(.subheadline).bold()
                        Text(
                            model.selectedInstallMode == .bootkc
                                ? "Loaded Garnet.kext UUID (\(bs.loadedDriverUUID ?? "unknown")) differs from this release payload (\(bs.expectedDriverUUID ?? "unknown")). Run OpenCore Assistant -> Configure OpenCore in Full SIP BootKC mode to update EFI/OC/Kexts/ and reboot."
                                : "Loaded Garnet.kext UUID (\(bs.loadedDriverUUID ?? "unknown")) differs from this release payload (\(bs.expectedDriverUUID ?? "unknown")). Run Install / Upgrade Driver and reboot."
                        )
                        .font(.caption)
                    }
                    Spacer()
                    Button(model.selectedInstallMode == .bootkc ? "OpenCore Assistant" : "Install / Upgrade") {
                        model.selectedSection = (model.selectedInstallMode == .bootkc) ? .opencore : .install
                    }
                    .controlSize(.small)
                }
                .padding(12)
                .background(Color.orange.opacity(0.12))
                Divider()
            }

            Form {
                Section("Driver & Display Status") {
                    if let st = model.runtimeStatus {
                        Grid(alignment: .leading, horizontalSpacing: 16, verticalSpacing: 6) {
                            GridRow {
                                Text("Garnet.kext:").bold()
                                Text(st.driverAttached ? "Loaded" : (st.driverLoaded ? "Loaded (Parked / Not Attached)" : "Not loaded"))
                                    .foregroundColor(st.driverAttached ? .green : (st.driverLoaded ? .orange : .secondary))
                                Text("GarnetAccel.kext:").bold()
                                Text(st.accelLoaded ? "Loaded" : "Not loaded").foregroundColor(st.accelLoaded ? .green : .secondary)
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
                                Text(st.iopciCompatUUID ?? "n/a").font(.system(.caption, design: .monospaced))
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
                                Text(st.vulkanInstalled ? "Installed" : "Not Installed")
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
                                Text("Hardware Video:").bold()
                                Text((model.videoSelfcheckReport ?? st.hardwareVideo).summary)
                                    .foregroundColor(videoSummaryColor(model.videoSelfcheckReport ?? st.hardwareVideo))
                            }
                            GridRow {
                                Text("MediaExtension (AV1/VP9):").bold()
                                Text(mediaExtBadge(st.mediaExtension))
                                    .foregroundColor(mediaExtColor(st.mediaExtension))
                                Text("Extension Settings:").bold()
                                if st.mediaExtension.needsUserAction {
                                    Button("Open Login Items & Extensions…") {
                                        model.openMediaExtensionSettings()
                                    }
                                    .buttonStyle(.link)
                                    .font(.caption)
                                } else {
                                    Text(GarnetPaths.mediaExtensionSettingsPath)
                                        .font(.caption2)
                                        .foregroundColor(.secondary)
                                }
                            }
                            if let thermal = st.thermalStatus {
                                GridRow {
                                    Text("Thermal (Temp / Fan):").bold()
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
                                Text(amfiStatusLabel(st))
                                    .foregroundColor(st.securityPosture.amfiState == .enabledViaAMFIAnchor ? .green : (st.amfiDisabledByBootArg ? .secondary : .orange))
                                Text("AMFIAnchor Status:").bold()
                                Text(st.amfiAnchorInstallStatus.map { "InstallStatus=\($0)" } ?? (st.amfiAnchorLoaded ? "Present" : "Not loaded"))
                                    .font(.system(.caption, design: .monospaced))
                            }
                            GridRow {
                                Text("Authenticated Root (SSV):").bold()
                                Text(st.securityPosture.authenticatedRootState.displayName)
                                    .foregroundColor(authRootColor(st.securityPosture.authenticatedRootState))
                                Text("SIP Kext / FS Policy:").bold()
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
                        if let recNotice = st.recoveryCompleteNotice {
                            Label {
                                Text("Safe-Boot Recovery Uninstall Completed: \(recNotice.replacingOccurrences(of: "\n", with: " · "))")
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
                        VStack(alignment: .leading, spacing: 4) {
                            Label("macOS Software Update Warning", systemImage: "exclamationmark.triangle.fill")
                                .font(.caption).bold()
                                .foregroundColor(.orange)
                            Text(PreflightChecker.macOSUpdateWarning)
                                .font(.caption2)
                                .foregroundColor(.secondary)
                        }
                        .padding(8)
                        .background(Color.orange.opacity(0.1))
                        .cornerRadius(6)
                        .padding(.top, 4)
                    } else {
                        Text("Collecting runtime status...").font(.caption).foregroundColor(.secondary)
                    }
                }

                if let st = model.runtimeStatus {
                    hardwareVideoSection(model.videoSelfcheckReport ?? st.hardwareVideo)

                    if let fan = st.fanStatus {
                        fanControlSection(fan)
                    }

                    Section("Power Saving Features") {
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
                                Text("Memory Power Saving (SubVP — Deprecated):").bold()
                                Text(st.powerFeatures.subVPBadge)
                                    .foregroundColor(powerBadgeColor(st.powerFeatures.subVPBadge))
                                Text(powerHint(for: "subvp", badge: st.powerFeatures.subVPBadge))
                                    .foregroundColor(.secondary)
                            }
                            if st.s3Telemetry.isAvailable {
                                GridRow {
                                    Text("S3 Deep Sleep (garnet-s3):").bold()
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
                                    Text("Runtime PM (garnet-runpm):").bold()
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
                                    Text("IA32_PAT WC (garnet-pat-wc):").bold()
                                    Text(pat)
                                        .font(.system(.caption, design: .monospaced))
                                    Text("Default ON all-core PA6=WC write-combining; set garnet-pat-wc=0 to disable.")
                                        .foregroundColor(.secondary)
                                }
                            }
                        }
                        .font(.caption)
                        if let fams2 = st.powerFeatures.dalDmubFams2Ver {
                            Text("Firmware version: \(fams2)")
                                .font(.caption2).foregroundColor(.secondary)
                        }
                    }
                }

                Section("Metal Application Denylist") {
                    Text("Desktop Metal apps use Garnet GPU acceleration by default (pass garnet-apps-allowlist=1 for strict allow-list mode) with 3-strike timeout fallback. Add misbehaving apps below; WindowServer and GARNET_ALLOW=1 root tools are always immune. Stored in \(GarnetPaths.denylistPath).")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    FileDropRow(
                        systemImage: "app.dashed",
                        message: "Drop an .app bundle here or choose one to extract its bundle ID and executable",
                        buttonTitle: "Choose .app…",
                        disabled: model.isBusy,
                        onPick: pickAppToDenylist,
                        onDropURL: { model.addDenylistApp(at: $0) }
                    )

                    HStack {
                        TextField("Process name (e.g. AdobeIllustrator)", text: $manualProcName)
                            .textFieldStyle(.roundedBorder)
                        Button("Add") {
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
                        Text("No custom denylist entries configured.")
                            .font(.caption)
                            .foregroundColor(.secondary)
                    } else {
                        ForEach(model.denylistEntries) { entry in
                            HStack {
                                Text(entry.rawLine)
                                    .font(.system(.caption, design: .monospaced))
                                Spacer()
                                Button("Remove…") {
                                    model.removeDenylistEntry(entry)
                                }
                                .buttonStyle(.borderless)
                                .disabled(model.isBusy)
                            }
                        }
                    }
                }

                CacheManagementSectionView(model: model)

                Section("Post-Update AuxKC Recovery") {
                    Text("After a macOS 26.x point update invalidates AuxiliaryKernelExtensions.kc, rebuild it in one step without reinstalling userspace bundles or touching the EFI partition. Verifies kext identity and host KernelCollection layout compatibility before touching disk.")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    HStack(spacing: 12) {
                        Button {
                            model.runRebuildAux(dryRun: true)
                        } label: {
                            Label("Check AuxKC Layout", systemImage: "checkmark.shield")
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

                Section("Troubleshooting Diagnostics") {
                    Text("Exports a .tar.gz archive with activation & translator logs, LaunchDaemon status, preflight JSON, driver/accelerator/display IORegistry dumps, system_profiler displays, kmutil showloaded output, and unified logs (username, home paths, serial number, and hardware UUID scrubbed).")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    HStack(spacing: 12) {
                        Button {
                            model.exportDiagnosticsOneClick()
                        } label: {
                            Label("Export Diagnostics to Desktop", systemImage: "square.and.arrow.up")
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
            .confirmationDialog(
                "Remove all \(model.denylistEntries.count) denylist \(model.denylistEntries.count == 1 ? "entry" : "entries")?",
                isPresented: $showClearDenylistConfirm
            ) {
                Button("Clear All", role: .destructive) {
                    model.clearDenylist()
                }
                Button("Cancel", role: .cancel) {}
            }
        }
    }

    private func amfiStatusLabel(_ st: RuntimeStatusReport) -> String {
        st.securityPosture.amfiState.displayName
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
            return st.smuMetricsPlausible == false ? "UNVERIFIED (Range Check Failed)" : "UNVERIFIED"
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
        let rangeNote = st.smuMetricsPlausible == false ? " Range check FAILED." : ""
        return "SMU PMFW interface \(ver) is outside the verified telemetry layout (0x2e–0x33 for SMU 14.0.2 / Navi 44; 0x2e–0x36 for SMU 14.0.3 / Navi 48).\(rangeNote) Reported clocks and sensors may be inaccurate."
    }

    private func watchdogLabel(_ status: BootWatchdogStatus) -> String {
        switch status.state {
        case .healthy: return "Healthy"
        case .armed: return "Armed\(status.failCount > 0 ? " (\(status.failCount))" : "")"
        case .parked: return "Parked — GPU acceleration paused"
        case .bypassed: return "Bypassed by garnet-watchdog=0"
        case .unavailable: return "Unavailable (NVRAM read/write failed)"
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
        panel.prompt = "Add to Denylist"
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
                    Text("Source:").bold()
                    Text(fan.source)
                        .font(.system(.caption, design: .monospaced))
                }
                GridRow {
                    Text("Current Speed:").bold()
                    Text("\(fan.fanRPM.map { "\($0) RPM" } ?? "n/a") (\(fan.fanPWMPct.map { "\($0)%" } ?? "n/a") PWM)")
                        .font(.system(.caption, design: .monospaced))
                    Text("PWM Limits:").bold()
                    Text("\(bounds.lowerBound)%..\(bounds.upperBound)%")
                        .font(.system(.caption, design: .monospaced))
                }
            }
            .font(.caption)

            if fan.allowed {
                HStack(spacing: 12) {
                    Text("Target PWM:")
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
                    Button("Apply") {
                        model.setFanSpeed(pct: Int(effectiveTarget.rounded()))
                    }
                    .disabled(model.isBusy)
                    Button("Restore Auto") {
                        fanSliderInitialized = false
                        model.resetFanAuto()
                    }
                    .disabled(model.isBusy)
                }
                Text("Manual speed applies a firmware-resident floor curve; high temperatures automatically ramp to 100%.")
                    .font(.caption2)
                    .foregroundColor(.secondary)
            } else {
                Text("Fan write control is unavailable (\(fan.reason ?? "read-only")). Monitoring remains active.")
                    .font(.caption2)
                    .foregroundColor(.secondary)
            }

            if let od = fan.od, od.available {
                overDriveControlsSection(od)
            }
        }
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

        DisclosureGroup("Advanced: 5-Point Fan Curve, Zero-RPM Hysteresis & PPT Limit") {
            VStack(alignment: .leading, spacing: 10) {
                if od.allowed && od.fanCurveSupported {
                    VStack(alignment: .leading, spacing: 4) {
                        Text("5-Point Fan Curve (tempC:pwmPct, live limits \(od.tempMinC)..\(od.tempMaxC)C, \(od.pwmMinPct)..\(od.pwmMaxPct)%)")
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
                                .font(.caption2)
                                .foregroundColor(.red)
                        }
                    }
                }

                if od.allowed && od.zeroRpmSupported {
                    VStack(alignment: .leading, spacing: 4) {
                        Text("Zero-RPM Hysteresis (live stop bounds \(stopLo)..\(stopHi)C, stock \(od.baselineZeroRpmStopTempC)C)")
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

                            Stepper("Stop: \(activeStopTemp)C", value: Binding(
                                get: { activeStopTemp },
                                set: {
                                    odZeroRpmInitialized = true
                                    odZeroRpmStopTempC = $0
                                }
                            ), in: stopLo...stopHi)
                            .font(.caption)
                            .disabled(model.isBusy)

                            Stepper("Hyst: \(activeHyst)C", value: Binding(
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
                    Text("Zero-RPM control is not advertised by this GPU's hardware OverDrive limits.")
                        .font(.caption2)
                        .foregroundColor(.secondary)
                }

                if od.pptAllowed && od.pptSupported && od.pptMinPct < od.pptMaxPct {
                    VStack(alignment: .leading, spacing: 4) {
                        Text("PPT Power Limit Offset (live hardware bounds \(od.pptMinPct)%..+\(od.pptMaxPct)%)")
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

                            Button("Apply PPT") {
                                model.setPptLimit(offsetPct: Int(activePpt.rounded()))
                            }
                            .disabled(model.isBusy)

                            Button("Reset PPT") {
                                odPptInitialized = false
                                model.resetPptLimit()
                            }
                            .disabled(model.isBusy)
                        }
                    }
                } else {
                    Text("PPT power limit tuning is unavailable or locked by this GPU's OverDrive table.")
                        .font(.caption2)
                        .foregroundColor(.secondary)
                }

                if od.allowed || od.pptAllowed {
                    HStack {
                        Text("Persistent curve/PPT settings are re-validated and re-applied on S3 resume (\(od.s3ReapplyCount) restored).")
                            .font(.caption2)
                            .foregroundColor(.secondary)
                        Spacer()
                        Button("Reset Fan & PPT to Stock") {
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
        case .disabled: return "Disabled (Enable in System Settings)"
        case .registeredNotEnabled: return "Registered (Enable in System Settings)"
        case .embeddedNotRegistered: return "Embedded (Not yet registered)"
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
        Section("Hardware Video Selfcheck") {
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
                    Label("Run Video Selfcheck", systemImage: "play.rectangle")
                }
                .disabled(model.isBusy || model.isRunningVideoSelfcheck)
            }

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

            if !videoRep.remedies.isEmpty {
                VStack(alignment: .leading, spacing: 4) {
                    ForEach(videoRep.remedies, id: \.self) { remedy in
                        Text("Remedy: \(remedy)")
                            .font(.caption2)
                            .foregroundColor(.orange)
                    }
                }
                .padding(.top, 2)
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
            return "S3 wake faulted and entered quarantine; reboot to recover, and remove garnet-s3=1 if repeatable."
        }
        if telemetry.isRefused {
            return "Sleep transition was safely refused (for example VRAM eviction budget); remove garnet-s3=1 or set garnet-s3=0 to restore the sleep veto."
        }
        return "Opt-in via garnet-s3=1; remove or set garnet-s3=0 to restore the sleep veto."
    }

    private func runPmHint(_ telemetry: RunPmTelemetry) -> String {
        if telemetry.isQuarantined {
            return "Runtime PM wake faulted and entered quarantine; reboot to recover and remove garnet-runpm=1 if repeatable."
        }
        if telemetry.audioPresent == true && telemetry.audioInD3 == false {
            return "Blocked until companion PCI Function 1 display audio enters D3; requires zero active displays and zero BAR0 mmaps."
        }
        return "Opt-in BAMACO/BACO for idle headless/secondary GPUs (requires zero displays, zero BAR0 mmaps, Func 1 audio D3)."
    }

    private func powerHint(for feature: String, badge: String) -> String {
        switch feature {
        case "gfxoff":
            switch badge {
            case "Active": return "GPU enters low-power idle sleep. Disable in OpenCore Assistant if you notice wake issues."
            case "Refused": return "Driver kept idle sleep off for safety on this system."
            case "Faulted": return "Disabled after an unexpected wake issue. Uncheck in OpenCore Assistant."
            default: return "Enable in the OpenCore Assistant tab to lower idle GPU temperature."
            }
        case "dmub":
            switch badge {
            case "Active": return "Display power firmware active (default ON). Enables hardware-assisted display power management."
            case "Fallback": return "Fell back to VBIOS display firmware. Uncheck in OpenCore Assistant (sets garnet-dmcub-fw=0) if unneeded."
            default: return "Disabled (garnet-dmcub-fw=0) or kept on VBIOS fallback. Re-enable in OpenCore Assistant for default-ON DAL DMUB."
            }
        case "subvp":
            switch badge {
            case "Active": return "Temporarily unsupported (may cause occasional single-frame white-bar flicker on 4K high-refresh UCLK switches). Uncheck in OpenCore Assistant for daily use."
            case "Not needed": return "Not needed for your current display configuration (SubVP is deprecated)."
            case "Fallback": return "Fell back to default mode. Uncheck in the OpenCore Assistant tab."
            default: return "Temporarily unsupported / deprecated; kept opt-in for manual testing in OpenCore Assistant."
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
                "Garnet is paused to protect this Mac from a boot loop",
                systemImage: "exclamationmark.triangle.fill"
            )
            .font(.headline)
            .foregroundColor(.orange)

            Text("Garnet paused GPU acceleration after \(status.failCount) consecutive failed boots. macOS is using its basic safe display so you can recover.")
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

            Text("After the reset succeeds, reboot once so Garnet can load with GPU acceleration again.")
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
