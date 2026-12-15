import SwiftUI
import AppKit
import UniformTypeIdentifiers
#if canImport(GarnetCore)
import GarnetCore
#endif

struct OpenCoreAssistantView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var exportStatus: String = ""
    @State private var exportFailed: Bool = false
    @State private var copiedBanner: String?

    var body: some View {
        VStack(spacing: 0) {
            VStack(alignment: .leading, spacing: 4) {
                Text("OpenCore Configuration Assistant")
                    .font(.title2).bold()
                Text("Mount your EFI partition first. Garnet only reads or updates a config.plist you choose.")
                    .font(.subheadline)
                    .foregroundColor(.secondary)
            }
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding(.horizontal, 20)
            .padding(.vertical, 14)
            Divider()

            Form {
                Section("EFI Partition (ESP)") {
                    if model.efiPartitions.isEmpty {
                        HStack {
                            Text("No EFI partitions detected.")
                                .font(.caption)
                                .foregroundColor(.secondary)
                            Spacer()
                            Button {
                                model.refreshEFIPartitions()
                            } label: {
                                Label("Refresh", systemImage: "arrow.clockwise")
                            }
                        }
                    } else {
                        Picker("Target EFI", selection: $model.selectedEFIDeviceID) {
                            ForEach(model.efiPartitions) { part in
                                Text(part.displayLabel).tag(part.deviceIdentifier)
                            }
                        }

                        HStack(spacing: 10) {
                            if let part = model.selectedEFIPartition {
                                if part.isMounted {
                                    Button {
                                        model.unmountSelectedEFI()
                                    } label: {
                                        Label("Unmount EFI", systemImage: "eject")
                                    }
                                    .disabled(model.isMountingEFI)

                                    if let mp = part.mountPoint {
                                        Button {
                                            NSWorkspace.shared.open(URL(fileURLWithPath: mp))
                                        } label: {
                                            Label("Open in Finder", systemImage: "folder")
                                        }
                                    }
                                } else {
                                    Button {
                                        model.mountSelectedEFI()
                                    } label: {
                                        Label("Mount EFI", systemImage: "externaldrive.badge.plus")
                                    }
                                    .buttonStyle(.borderedProminent)
                                    .disabled(model.isMountingEFI)
                                }
                            }

                            Button {
                                model.refreshEFIPartitions()
                            } label: {
                                Label("Refresh", systemImage: "arrow.clockwise")
                            }
                            .disabled(model.isMountingEFI)

                            Spacer()
                        }
                    }

                    if let activeURL = model.activeOpenCoreConfigURL {
                        Text("Active config.plist: \(activeURL.path)")
                            .font(.caption)
                            .foregroundColor(.green)
                    }
                    if !model.efiStatusMessage.isEmpty {
                        Text(model.efiStatusMessage)
                            .font(.caption)
                            .foregroundColor(model.efiStatusFailed ? .red : .secondary)
                    }
                }

                Section("OpenCore Configuration") {
                    Picker("BAR Mode", selection: Binding(
                        get: { model.selectedOCMode },
                        set: { newValue in
                            model.selectedOCMode = newValue
                            model.markOCModeEditedByUser()
                        }
                    )) {
                        Text(OpenCoreMode.full.displayName).tag(OpenCoreMode.full)
                        Text(OpenCoreMode.modeSmall.displayName).tag(OpenCoreMode.modeSmall)
                    }
                    .pickerStyle(.segmented)

                    Picker("AMFI Mode", selection: Binding(
                        get: { model.selectedAMFIMode },
                        set: { newValue in
                            model.selectedAMFIMode = newValue
                            model.markAMFIModeEditedByUser()
                        }
                    )) {
                        Text(OpenCoreAMFIMode.anchor.displayName).tag(OpenCoreAMFIMode.anchor)
                        Text(OpenCoreAMFIMode.legacy.displayName).tag(OpenCoreAMFIMode.legacy)
                    }
                    .pickerStyle(.segmented)

                    if !model.amfiRecommendationNote.isEmpty {
                        let noteIsWarning = model.amfiRecommendationNote.contains("older than required")
                            || model.amfiRecommendationNote.contains("missing a valid")
                            || model.amfiRecommendationNote.contains("Advisory:")
                        Text(model.amfiRecommendationNote)
                            .font(.caption2)
                            .foregroundColor(noteIsWarning ? .orange : (model.selectedAMFIMode == .anchor ? .green : .secondary))
                    }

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
                            ? "Stages verified late-binding Garnet.kext + GarnetAccel.kext (GarnetBootKCLateBind=true, zero SystemKC links) into EFI/OC/Kexts/ in exact load order and sets csr-active-config = <00000000> (Full SIP ON for daily runtime, zero AuxKC). Install, upgrade, or uninstall /Library/GPUBundles first while Filesystem Protections are temporarily disabled (0x0002 or 0x0003, or Recovery), then apply this profile to re-lock SIP. Requires AMFIAnchor with a CA-signed payload and Lilu.kext 1.7.2+."
                            : "Keeps Garnet.kext + GarnetAccel.kext in /Library/Extensions/ (AuxKC) and sets csr-active-config = <03000000> (SSV sealed, preserving custom user SIP bits)."
                    )
                        .font(.caption2)
                        .foregroundColor(.secondary)

                    let showBootKCSelfLockoutWarning = OpenCoreValidator.shouldWarnBootKCSelfLockout(
                        installMode: model.selectedInstallMode,
                        bundleState: model.installedBundleState,
                        sip: model.preflight?.sip
                    )

                    if showBootKCSelfLockoutWarning {
                        VStack(alignment: .leading, spacing: 4) {
                            Label("Install Driver Bundles Before Locking Full SIP", systemImage: "exclamationmark.triangle.fill")
                                .font(.caption).bold()
                                .foregroundColor(.orange)
                            Text("GarnetMetal.bundle in /Library/GPUBundles is not installed yet or does not match this release. Locking SIP to 0x00000000 before installing will block /Library/GPUBundles writes on the next boot. Install the driver on the Install / Uninstall tab first, or keep Filesystem Protection temporarily unlocked (0x0002) below until installation completes.")
                                .font(.caption2)
                                .foregroundColor(.secondary)
                        }
                        .padding(8)
                        .background(Color.orange.opacity(0.1))
                        .cornerRadius(6)
                    }

                    if model.selectedInstallMode == .bootkc {
                        Toggle("Keep Filesystem Protection unlocked (0x0002) until driver install completes", isOn: Binding(
                            get: { model.keepFsSipUnlockedInBootKC },
                            set: { newValue in
                                model.keepFsSipUnlockedInBootKC = newValue
                                model.markKeepFsSipEditedByUser()
                            }
                        ))
                        .font(.caption)
                    }

                    let sipPostureLabel = model.selectedInstallMode == .bootkc
                        ? (model.keepFsSipUnlockedInBootKC ? "FS-SIP Temporarily Unlocked (0x0002), SSV Sealed" : "Full SIP (0x00000000), SSV Sealed")
                        : "SSV Sealed (SIP 0x0003)"
                    Text("Security Posture: \(sipPostureLabel) · \(model.selectedAMFIMode == .anchor ? "AMFI Enabled (AMFIAnchor)" : "AMFI Disabled (amfi=0x80)") · SecureBootModel Preserved.")
                        .font(.caption2)
                        .foregroundColor(.secondary)

                    let bootKCRequiresAnchor = (model.selectedInstallMode == .bootkc && model.selectedAMFIMode == .legacy)
                    let needsPayloadForConfigure = (model.selectedOCMode == .full || model.selectedInstallMode == .bootkc) && model.payloadURL == nil
                    let configureBlocked = needsPayloadForConfigure || bootKCRequiresAnchor

                    if bootKCRequiresAnchor {
                        VStack(alignment: .leading, spacing: 6) {
                            Label("Full SIP BootKC Requires AMFIAnchor", systemImage: "xmark.octagon.fill")
                                .font(.caption).bold()
                                .foregroundColor(.red)
                            Text("Full SIP BootKC (0x00000000) does not allow Legacy (amfi=0x80). Switch AMFI Mode to AMFIAnchor with a CA-signed payload (GarnetAnchorInjector.kext), AMFIAnchor.kext, and Lilu.kext 1.7.2+ in EFI/OC/Kexts/, or switch Install Mode back to AuxKC.")
                                .font(.caption2)
                                .foregroundColor(.secondary)
                            Button("Switch AMFI Mode to AMFIAnchor") {
                                model.selectedAMFIMode = .anchor
                                model.markAMFIModeEditedByUser()
                            }
                            .controlSize(.small)
                        }
                        .padding(8)
                        .background(Color.red.opacity(0.1))
                        .cornerRadius(6)
                    }

                    HStack(spacing: 10) {
                        Button {
                            applyConfigurationToActiveOrPick()
                        } label: {
                            Label(
                                model.activeOpenCoreConfigURL != nil ? "Apply to Mounted config.plist" : "Configure OpenCore…",
                                systemImage: "slider.horizontal.3"
                            )
                        }
                        .buttonStyle(.borderedProminent)
                        .disabled(configureBlocked)

                        if model.activeOpenCoreConfigURL != nil {
                            Button {
                                pickAndConfigureOpenCore()
                            } label: {
                                Label("Choose Other…", systemImage: "doc")
                            }
                            .disabled(configureBlocked)
                        }

                        Spacer()

                        Button(role: .destructive) {
                            pickAndRestoreOpenCore()
                        } label: {
                            Label("Restore OpenCore…", systemImage: "arrow.uturn.backward.circle")
                        }
                    }

                    Text(
                        model.selectedInstallMode == .bootkc
                            ? "Configure saves a one-time baseline backup (config.plist.garnet-pre-garnet), stages verified BootKC Garnet.kext and GarnetAccel.kext, GarnetPCIBarCompat.kext (Full-BAR), GarnetRecover.efi (Misc -> Tools), and refreshes GarnetAnchorInjector.kext from payload (AMFIAnchor mode, requires user Lilu.kext 1.7.2+ in EFI/OC/Kexts/), and sets csr-active-config = <00000000>. Restore removes verified Garnet kexts (never touching Lilu or AMFIAnchor) and reverts to baseline or strips Garnet entries."
                            : "Configure saves a one-time baseline backup (config.plist.garnet-pre-garnet), installs GarnetPCIBarCompat.kext (Full-BAR), GarnetRecover.efi (Misc -> Tools), and refreshes GarnetAnchorInjector.kext from payload (AMFIAnchor mode, requires user Lilu.kext 1.7.2+ in EFI/OC/Kexts/). Restore reverts to the baseline or strips Garnet entries."
                    )
                        .font(.caption)
                        .foregroundColor(.secondary)

                    Text("Emergency recovery: two consecutive incomplete boots automatically park Garnet on the third boot and skip GPU bring-up so macOS can reach a safe desktop. Reset from the Status & Denylist tab or run sudo garnetctl watchdog reset, then reboot once. garnet-watchdog=0 bypasses the watchdog for development.")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    Text("In the OpenCore Picker, GarnetRecover.efi [2] Safe Boot & Uninstall Garnet restores a validated config.plist.garnet-pre-garnet on the exact booted ESP after saving config.plist.garnet-before-recover. If no valid baseline exists, the ESP is left untouched and you can finish with garnetctl restore-oc --strip-only from the safe desktop.")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    if let res = model.ocConfigureResult {
                        VStack(alignment: .leading, spacing: 4) {
                            Text("Updated: \(res.configPath) [\(res.mode.displayName), \(res.amfiMode.displayName), \(res.installMode.displayName)]")
                                .font(.caption).foregroundColor(.green)
                            Text("Backup: \(res.backupPath)")
                                .font(.caption2).foregroundColor(.secondary)
                            if let base = res.baselineBackupPath {
                                Text("Baseline backup: \(base)")
                                    .font(.caption2).foregroundColor(.secondary)
                            }
                            if let kextPath = res.kextInstalledPath {
                                Text("Installed kext: \(kextPath)")
                                    .font(.caption2).foregroundColor(.secondary)
                            }
                            if let gPath = res.bootKCGarnetInstalledPath {
                                Text("Installed BootKC Garnet.kext: \(gPath)")
                                    .font(.caption2).foregroundColor(.secondary)
                            }
                            if let aPath = res.bootKCAccelInstalledPath {
                                Text("Installed BootKC GarnetAccel.kext: \(aPath)")
                                    .font(.caption2).foregroundColor(.secondary)
                            }
                            if let recPath = res.recoverToolInstalledPath {
                                Text("Installed recovery tool: \(recPath)")
                                    .font(.caption2).foregroundColor(.secondary)
                            }
                            if let injPath = res.anchorInjectorInstalledPath {
                                Text("Installed trust anchor: \(injPath)")
                                    .font(.caption2).foregroundColor(.secondary)
                            }
                        }
                    }

                    if let rest = model.ocRestoreResult {
                        VStack(alignment: .leading, spacing: 4) {
                            Text("Restored: \(rest.configPath)")
                                .font(.caption).foregroundColor(.green)
                            if let src = rest.restoredFromBackupPath {
                                Text("Restored from baseline: \(src)")
                                    .font(.caption2).foregroundColor(.secondary)
                            } else {
                                Text("Stripped Garnet entries in-place (no pre-Garnet baseline found)")
                                    .font(.caption2).foregroundColor(.secondary)
                            }
                            Text("Pre-restore backup: \(rest.preRestoreBackupPath)")
                                .font(.caption2).foregroundColor(.secondary)
                            if !rest.removedArtifacts.isEmpty {
                                Text("Removed Garnet EFI files: \(rest.removedArtifacts.count)")
                                    .font(.caption2).foregroundColor(.secondary)
                            }
                        }
                    }

                    if let ocErr = model.ocError {
                        Text(ocErr).font(.caption).foregroundColor(.red)
                    }
                    if let rep = model.ocReport {
                        validationReportView(rep)
                    }
                }

                Section("Automatic Multi-Display (DP / HDMI, up to 4 Displays)") {
                    Toggle(isOn: Binding(
                        get: { model.multiDisplayEnabled },
                        set: { newValue in
                            toggleMultiDisplayOneClick(enabled: newValue)
                        }
                    )) {
                        VStack(alignment: .leading, spacing: 3) {
                            HStack(spacing: 6) {
                                Text("Automatic Multi-Display (DP / HDMI)")
                                Text("Default ON")
                                    .font(.caption2.weight(.semibold))
                                    .padding(.horizontal, 6)
                                    .padding(.vertical, 1)
                                    .background(Color.green.opacity(0.18))
                                    .foregroundColor(.green)
                                    .cornerRadius(4)
                            }
                            Text("Enabled by default without boot-args: automatically discovers and brings up up to 4 simultaneous DP and HDMI displays across DCN 4.01 pipes with independent refresh rate, HiDPI, and HDR while keeping full single-monitor DET0/UCLK power savings when no secondary display is connected. Disabling writes garnet-multi-display=0.")
                                .font(.caption2)
                                .foregroundColor(.secondary)
                        }
                    }

                    if let st = model.runtimeStatus {
                        HStack(spacing: 8) {
                            Text("Live Status:")
                                .font(.caption).bold()
                            Text(st.multiDisplay.summary)
                                .font(.system(.caption, design: .monospaced))
                                .foregroundColor(multiDisplayBadgeColor(st.multiDisplay.badge))
                        }
                    }

                    if let res = model.multiDisplayToggleResult {
                        VStack(alignment: .leading, spacing: 4) {
                            Label(
                                "Reboot required — Multi-Display \(res.enabled ? "enabled (default ON)" : "disabled (garnet-multi-display=0)") in \(URL(fileURLWithPath: res.configPath).lastPathComponent).",
                                systemImage: "arrow.triangle.2.circlepath.circle.fill"
                            )
                            .font(.caption)
                            .foregroundColor(.orange)
                            Text("Backup: \(res.backupPath)")
                                .font(.caption2)
                                .foregroundColor(.secondary)
                            if !res.removedLegacyTokens.isEmpty {
                                Text("Cleaned legacy tokens: \(res.removedLegacyTokens.joined(separator: " "))")
                                    .font(.caption2)
                                    .foregroundColor(.secondary)
                            }
                        }
                        .padding(8)
                        .background(Color.orange.opacity(0.10))
                        .cornerRadius(6)
                    }

                    if let err = model.multiDisplayToggleError {
                        Text(err)
                            .font(.caption)
                            .foregroundColor(.red)
                    }

                    Text(model.activeOpenCoreConfigURL != nil
                         ? "One click updates your mounted config.plist immediately (with a timestamped backup). Reboot to apply; toggle off anytime to revert cleanly."
                         : "Mount your EFI partition above first, or flip the switch to pick your config.plist directly. Reboot required after toggling.")
                        .font(.caption)
                        .foregroundColor(.secondary)
                }

                Section("Display, High-Refresh & HDR") {
                    Toggle(isOn: Binding(
                        get: { model.displayOptions.hdrEnabled },
                        set: { newValue in
                            model.displayOptions.hdrEnabled = newValue
                            if newValue && model.displayOptions.linkBpcCap < 10 {
                                model.displayOptions.linkBpcCap = 10
                            }
                            model.markDisplayOptionsEdited()
                        }
                    )) {
                        VStack(alignment: .leading, spacing: 2) {
                            Text("HDR10 & 10-bit Deep Color (Default ON)")
                            Text("Enables 30-bit ARGB2101010 framebuffer, BT.2020 PQ HDR10 signaling (DP & HDMI), and the macOS High Dynamic Range toggle. Disabling writes garnet-hdradv=0.")
                                .font(.caption2).foregroundColor(.secondary)
                        }
                    }

                    Picker("Link Color Depth Cap", selection: Binding(
                        get: { model.displayOptions.linkBpcCap },
                        set: { newValue in
                            model.displayOptions.linkBpcCap = newValue
                            if newValue < 10 {
                                model.displayOptions.hdrEnabled = false
                            }
                            model.markDisplayOptionsEdited()
                        }
                    )) {
                        Text("8 bpc (SDR only, garnet-linkbpc=8)").tag(8)
                        Text("10 bpc (Default — HDR10)").tag(10)
                        Text("12 bpc (garnet-linkbpc=12)").tag(12)
                    }
                    .pickerStyle(.segmented)

                    Toggle(isOn: Binding(
                        get: { model.displayOptions.highRefreshSynth },
                        set: { newValue in
                            model.displayOptions.highRefreshSynth = newValue
                            model.markDisplayOptionsEdited()
                        }
                    )) {
                        VStack(alignment: .leading, spacing: 2) {
                            Text("High-Refresh Mode Synthesis (DP & HDMI — Default ON)")
                            Text("Synthesizes safe CVT-RB2 refresh steps (e.g. 120/144/165/240 Hz within link ceiling: HDMI 2.0 TMDS up to 600 MHz and DP HBR3/UHBR). Disabling writes garnet-synth-modes=0.")
                                .font(.caption2).foregroundColor(.secondary)
                        }
                    }

                    Toggle(isOn: Binding(
                        get: { model.displayOptions.hidpiScaler },
                        set: { newValue in
                            model.displayOptions.hidpiScaler = newValue
                            model.markDisplayOptionsEdited()
                        }
                    )) {
                        VStack(alignment: .leading, spacing: 2) {
                            Text("HiDPI Scaled Resolutions (Default ON)")
                            Text("Publishes IODisplayScalerInformation and virtual Retina HiDPI modes for primary and secondary displays. Disabling writes garnet-scaler=0.")
                                .font(.caption2).foregroundColor(.secondary)
                        }
                    }

                    Toggle(isOn: Binding(
                        get: { model.displayOptions.dpUhbr },
                        set: { newValue in
                            model.displayOptions.dpUhbr = newValue
                            model.markDisplayOptionsEdited()
                        }
                    )) {
                        VStack(alignment: .leading, spacing: 2) {
                            Text("DisplayPort 2.1 UHBR 128b/132b (Default ON)")
                            Text("Allows UHBR10/13.5/20 link rates on DP 2.1 monitors for 4K 240 Hz+ without DSC. Disabling writes garnet-uhbr=0.")
                                .font(.caption2).foregroundColor(.secondary)
                        }
                    }

                    Picker("Adaptive Sync / VRR", selection: Binding(
                        get: { model.displayOptions.vrrMode },
                        set: { newValue in
                            model.displayOptions.vrrMode = newValue
                            model.markDisplayOptionsEdited()
                        }
                    )) {
                        Text("Off (garnet-vrr=0)").tag(0)
                        Text("Standby (Default)").tag(1)
                        Text("Force Active (garnet-vrr=2)").tag(2)
                    }
                    .pickerStyle(.segmented)

                    Toggle(isOn: Binding(
                        get: { model.displayOptions.hdmiFrlOptIn },
                        set: { newValue in
                            model.displayOptions.hdmiFrlOptIn = newValue
                            model.markDisplayOptionsEdited()
                        }
                    )) {
                        VStack(alignment: .leading, spacing: 2) {
                            HStack(spacing: 6) {
                                Text("HDMI 2.1 FRL Opt-In (garnet-hdmi-frl=1)")
                                Text("Pending HPO PHY")
                                    .font(.caption2.weight(.semibold))
                                    .padding(.horizontal, 6)
                                    .padding(.vertical, 1)
                                    .background(Color.orange.opacity(0.18))
                                    .foregroundColor(.orange)
                                    .cornerRadius(4)
                            }
                            Text("Opt-in flag for HDMI 2.1 FRL (> 600 MHz, e.g. 4K 120 Hz+). HDMI 2.0 TMDS high-refresh and HDR10 (<= 600 MHz, such as 1080p 240 Hz, 1440p 144 Hz, and 4K 60 Hz) work automatically without this flag; > 600 MHz FRL currently stays fail-closed until HPO FRL PHY programming is implemented.")
                                .font(.caption2).foregroundColor(.secondary)
                        }
                    }

                    HStack(spacing: 10) {
                        Button {
                            applyDisplayOptionsToActiveOrPick()
                        } label: {
                            Label(
                                model.activeOpenCoreConfigURL != nil ? "Save Display Settings" : "Save Display Settings…",
                                systemImage: "display.2"
                            )
                        }
                        .buttonStyle(.borderedProminent)

                        if model.displayOptionsEditedByUser {
                            Text("Unsaved changes — click Save Display Settings, then reboot.")
                                .font(.caption)
                                .foregroundColor(.orange)
                        } else if let res = model.displayOptionsUpdateResult {
                            Text("Saved display boot-args to \(URL(fileURLWithPath: res.configPath).lastPathComponent). Reboot to take effect.")
                                .font(.caption)
                                .foregroundColor(.green)
                        }
                        Spacer()
                    }

                    if let dispErr = model.displayOptionsUpdateError {
                        Text(dispErr)
                            .font(.caption)
                            .foregroundColor(.red)
                    }

                    Text("Save Display Settings updates only display, high-refresh, and HDR boot-args in config.plist (with a timestamped backup) without changing kexts, power settings, quirks, or SIP policy. Resolution, refresh rate, and HDR toggles are selected in macOS System Settings -> Displays.")
                        .font(.caption)
                        .foregroundColor(.secondary)
                }

                Section("Power Saving Features (Optional)") {
                    Toggle(isOn: Binding(
                        get: { model.powerOptions.idleGpuSleep },
                        set: { newValue in
                            model.powerOptions.idleGpuSleep = newValue
                            model.markPowerOptionsEdited()
                        }
                    )) {
                        VStack(alignment: .leading, spacing: 2) {
                            Text("Idle GPU Sleep (GFXOFF)")
                            Text("Lowers idle GPU temperature and power. Safe to try; uncheck if you notice wake issues.")
                                .font(.caption2).foregroundColor(.secondary)
                        }
                    }

                    Toggle(isOn: Binding(
                        get: { model.powerOptions.displayPowerFirmware },
                        set: { newValue in
                            model.powerOptions.displayPowerFirmware = newValue
                            if !newValue { model.powerOptions.highRefreshMemorySaving = false }
                            model.markPowerOptionsEdited()
                        }
                    )) {
                        VStack(alignment: .leading, spacing: 2) {
                            Text("Display Power Firmware (DAL DMUB — Default ON)")
                            Text("Enabled by default for hardware-assisted display power management (disabling writes garnet-dmcub-fw=0 and retains VBIOS DMUB).")
                                .font(.caption2).foregroundColor(.secondary)
                        }
                    }

                    Toggle(isOn: Binding(
                        get: { model.powerOptions.highRefreshMemorySaving },
                        set: { newValue in
                            model.powerOptions.highRefreshMemorySaving = newValue
                            if newValue { model.powerOptions.displayPowerFirmware = true }
                            model.markPowerOptionsEdited()
                        }
                    )) {
                        VStack(alignment: .leading, spacing: 2) {
                            HStack(spacing: 6) {
                                Text("High-Refresh Memory Power Saving (SubVP)")
                                Text("Temporarily Unsupported")
                                    .font(.caption2.weight(.semibold))
                                    .padding(.horizontal, 6)
                                    .padding(.vertical, 1)
                                    .background(Color.orange.opacity(0.18))
                                    .foregroundColor(.orange)
                                    .cornerRadius(4)
                            }
                            Text("Deprecated and temporarily unsupported due to occasional single-frame horizontal white-bar flicker during 4K high-refresh UCLK switches. Still opt-in for testing (requires Display Power Firmware); leave off for daily use.")
                                .font(.caption2).foregroundColor(.secondary)
                        }
                    }

                    Toggle(isOn: Binding(
                        get: { model.powerOptions.acpiS3Sleep },
                        set: { newValue in
                            model.powerOptions.acpiS3Sleep = newValue
                            model.markPowerOptionsEdited()
                        }
                    )) {
                        VStack(alignment: .leading, spacing: 2) {
                            Text("ACPI S3 Deep Sleep (garnet-s3=1)")
                            Text("Opt-in ACPI S3 sleep/wake. Default OFF vetoes S3 and idle sleep to prevent black screens; enable only if testing S3 on your board.")
                                .font(.caption2).foregroundColor(.secondary)
                        }
                    }

                    Toggle(isOn: Binding(
                        get: { model.powerOptions.runtimePM },
                        set: { newValue in
                            model.powerOptions.runtimePM = newValue
                            model.markPowerOptionsEdited()
                        }
                    )) {
                        VStack(alignment: .leading, spacing: 2) {
                            Text("Runtime PM (BAMACO/BACO, garnet-runpm=1)")
                            Text("Opt-in PCIe D3hot power-down for idle headless or secondary GPUs (requires zero active displays, zero BAR0 mmaps, and Func 1 audio in D3).")
                                .font(.caption2).foregroundColor(.secondary)
                        }
                    }

                    HStack(spacing: 10) {
                        Button {
                            applyPowerOptionsToActiveOrPick()
                        } label: {
                            Label(
                                model.activeOpenCoreConfigURL != nil ? "Save Power Settings" : "Save Power Settings…",
                                systemImage: "checkmark.circle.fill"
                            )
                        }
                        .buttonStyle(.borderedProminent)

                        if model.powerOptionsEditedByUser {
                            Text("Unsaved changes — click Save Power Settings, then reboot.")
                                .font(.caption)
                                .foregroundColor(.orange)
                        } else if let res = model.powerOptionsUpdateResult {
                            Text("Saved power boot-args to \(URL(fileURLWithPath: res.configPath).lastPathComponent). Reboot to take effect.")
                                .font(.caption)
                                .foregroundColor(.green)
                        }
                        Spacer()
                    }

                    if let powerErr = model.powerOptionsUpdateError {
                        Text(powerErr)
                            .font(.caption)
                            .foregroundColor(.red)
                    }

                    Text("All power features are off by default. Save Power Settings updates only power-saving boot-args in config.plist (with a timestamped backup) without changing kexts, quirks, or SIP policy. Reboot to apply; uncheck and save again to revert.")
                        .font(.caption)
                        .foregroundColor(.secondary)
                }

                Section("Read-Only config.plist Inspector") {
                    FileDropRow(
                        systemImage: "doc.badge.gearshape",
                        message: "Drop config.plist here for a read-only check",
                        buttonTitle: "Inspect Read-Only…",
                        onPick: pickConfigPlist,
                        onDropURL: { model.validateOpenCoreConfig(at: $0) }
                    )
                }

                Section("Manual Export & Reference") {
                    HStack {
                        Button {
                            chooseAndExportPCIBarCompat()
                        } label: {
                            Label("Export GarnetPCIBarCompat.kext…", systemImage: "folder.badge.plus")
                        }
                        .disabled(model.payloadURL == nil)

                        if !exportStatus.isEmpty {
                            Text(exportStatus)
                                .font(.caption)
                                .foregroundColor(exportFailed ? .red : .green)
                        }

                        Spacer()

                        Button("Copy Snippet") {
                            NSPasteboard.general.clearContents()
                            NSPasteboard.general.setString(
                                OpenCoreValidator.sampleConfigSnippet(
                                    mode: model.selectedOCMode,
                                    amfiMode: model.selectedAMFIMode,
                                    installMode: model.selectedInstallMode
                                ),
                                forType: .string
                            )
                            copiedBanner = "Copied \(model.selectedOCMode.displayName) (\(model.selectedAMFIMode.displayName), \(model.selectedInstallMode.displayName)) snippet"
                        }
                        if let copiedBanner {
                            Text(copiedBanner).font(.caption).foregroundColor(.green)
                        }
                    }

                    ScrollView {
                        Text(
                            OpenCoreValidator.sampleConfigSnippet(
                                mode: model.selectedOCMode,
                                amfiMode: model.selectedAMFIMode,
                                installMode: model.selectedInstallMode
                            )
                        )
                            .font(.system(.caption, design: .monospaced))
                            .textSelection(.enabled)
                            .frame(maxWidth: .infinity, alignment: .leading)
                    }
                    .frame(height: 140)
                    .padding(6)
                    .background(Color(nsColor: .textBackgroundColor))
                    .cornerRadius(6)

                    Text(OpenCoreValidator.emergencyKillSwitchesText())
                        .font(.system(.caption2, design: .monospaced))
                        .textSelection(.enabled)
                        .foregroundColor(.secondary)
                }
            }
            .formStyle(.grouped)
            .onChange(of: model.selectedOCMode) {
                copiedBanner = nil
            }
            .onChange(of: model.selectedAMFIMode) {
                copiedBanner = nil
            }
            .onChange(of: model.selectedInstallMode) {
                copiedBanner = nil
            }
        }
    }

    @ViewBuilder
    private func validationReportView(_ rep: OpenCoreReport) -> some View {
        VStack(alignment: .leading, spacing: 6) {
            HStack {
                Label(
                    rep.valid ? "PASS: Config matches \(rep.mode.displayName) (\(rep.installMode.displayName)) rules" : "INVALID: \(rep.errorCount) error(s), \(rep.warnCount) warning(s)",
                    systemImage: rep.valid ? "checkmark.seal.fill" : "xmark.octagon.fill"
                )
                .foregroundColor(rep.valid ? .green : .red)
                .bold()
                Spacer()
                Text(rep.configPath).font(.caption2).foregroundColor(.secondary)
            }
            ForEach(rep.findings.indices, id: \.self) { idx in
                let f = rep.findings[idx]
                HStack(alignment: .top, spacing: 6) {
                    Text("[\(f.severity.rawValue)]")
                        .font(.system(.caption2, design: .monospaced))
                        .foregroundColor(f.severity == .pass ? .green : (f.severity == .info ? .blue : (f.severity == .warn ? .orange : .red)))
                    Text(f.keyPath).font(.system(.caption2, design: .monospaced)).bold()
                    Text(f.message).font(.caption2).foregroundColor(.secondary)
                }
            }
        }
    }

    private func multiDisplayBadgeColor(_ badge: String) -> Color {
        switch badge {
        case "Active": return .green
        case "Probing", "Sleep", "Unplugged": return .blue
        case "Faulted": return .orange
        default: return .secondary
        }
    }

    private func toggleMultiDisplayOneClick(enabled: Bool) {
        if let active = model.activeOpenCoreConfigURL,
           FileManager.default.fileExists(atPath: active.path) {
            model.setMultiDisplay(enabled, at: active)
        } else {
            let panel = NSOpenPanel()
            panel.canChooseFiles = true
            panel.canChooseDirectories = true
            panel.allowedContentTypes = [UTType.propertyList, UTType.folder]
            panel.prompt = enabled ? "Enable Multi-Display" : "Disable Multi-Display"
            panel.message = "Select your mounted EFI folder, OC folder, or config.plist"
            if panel.runModal() == .OK, let u = panel.url {
                model.setMultiDisplay(enabled, at: u)
            }
        }
    }

    private func applyConfigurationToActiveOrPick() {
        if let active = model.activeOpenCoreConfigURL,
           FileManager.default.fileExists(atPath: active.path) {
            model.configureOpenCore(at: active)
        } else {
            pickAndConfigureOpenCore()
        }
    }

    private func applyPowerOptionsToActiveOrPick() {
        if let active = model.activeOpenCoreConfigURL,
           FileManager.default.fileExists(atPath: active.path) {
            model.applyPowerOptionsOnly(at: active)
        } else {
            let panel = NSOpenPanel()
            panel.canChooseFiles = true
            panel.canChooseDirectories = true
            panel.allowedContentTypes = [UTType.propertyList, UTType.folder]
            panel.prompt = "Save Power Settings"
            panel.message = "Select your mounted EFI folder, OC folder, or config.plist"
            if panel.runModal() == .OK, let u = panel.url {
                model.applyPowerOptionsOnly(at: u)
            }
        }
    }

    private func applyDisplayOptionsToActiveOrPick() {
        if let active = model.activeOpenCoreConfigURL {
            model.applyDisplayOptionsOnly(at: active)
        } else {
            let panel = NSOpenPanel()
            panel.canChooseFiles = true
            panel.canChooseDirectories = true
            panel.allowedContentTypes = [UTType.propertyList, UTType.folder]
            panel.prompt = "Save Display Settings"
            panel.message = "Select your mounted EFI folder, OC folder, or config.plist"
            if panel.runModal() == .OK, let u = panel.url {
                model.applyDisplayOptionsOnly(at: u)
            }
        }
    }

    private func pickAndConfigureOpenCore() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = true
        panel.allowedContentTypes = [UTType.propertyList, UTType.folder]
        panel.prompt = "Configure"
        panel.message = "Select your mounted EFI folder, OC folder, or config.plist"
        if panel.runModal() == .OK, let u = panel.url {
            model.configureOpenCore(at: u)
        }
    }

    private func pickAndRestoreOpenCore() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = true
        panel.allowedContentTypes = [UTType.propertyList, UTType.folder]
        panel.prompt = "Restore"
        panel.message = "Select your mounted EFI folder, OC folder, or config.plist to restore from baseline backup or strip Garnet entries"
        if panel.runModal() == .OK, let u = panel.url {
            model.restoreOpenCore(at: u)
        }
    }

    private func chooseAndExportPCIBarCompat() {
        guard let pURL = model.payloadURL else { return }
        let panel = NSOpenPanel()
        panel.canChooseDirectories = true
        panel.canChooseFiles = false
        panel.canCreateDirectories = true
        panel.prompt = "Export Here"
        panel.message = "Choose destination folder for GarnetPCIBarCompat.kext (e.g. EFI/OC/Kexts)"
        if panel.runModal() == .OK, let dstDir = panel.url {
            do {
                let dst = try SystemDiskInstaller.exportPCIBarCompat(fromPayload: pURL, toDestination: dstDir)
                exportFailed = false
                exportStatus = "Exported to \(dst.path)"
            } catch {
                exportFailed = true
                exportStatus = "Export failed: \(error)"
            }
        }
    }

    private func pickConfigPlist() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.allowedContentTypes = [UTType.propertyList]
        panel.prompt = "Inspect Read-Only"
        if panel.runModal() == .OK, let u = panel.url {
            model.validateOpenCoreConfig(at: u)
        }
    }
}
