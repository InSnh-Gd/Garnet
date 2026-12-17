// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import SwiftUI
import AppKit
import UniformTypeIdentifiers
#if canImport(GarnetCore)
import GarnetCore
#endif

struct BootKCMigrationSectionView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var showResetConfirm: Bool = false
    @State private var showRollbackDetails: Bool = false

    var body: some View {
        Section("Pure BootKC Guided Migration") {
            Text("Safely migrate from legacy AuxKC to Full SIP Pure BootKC in three reboot-verified steps. Every step verifies SHA-256 digests, ESP rollback protection, and live driver state before mutating OpenCore or SIP.")
                .font(.caption)
                .foregroundColor(.secondary)

            if let st = model.bootKCMigrationStatus {
                HStack(spacing: 8) {
                    Text(migrationStateLabel(st.state))
                        .font(.caption).bold()
                        .padding(.horizontal, 8)
                        .padding(.vertical, 3)
                        .background(migrationStateColor(st.state).opacity(0.16))
                        .foregroundColor(migrationStateColor(st.state))
                        .cornerRadius(5)

                    Text(st.macOSLabel ?? "Darwin \(st.darwinRelease)")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    Spacer()

                    Button {
                        model.refreshBootKCMigrationStatus()
                    } label: {
                        Label("Refresh", systemImage: "arrow.clockwise")
                    }
                    .controlSize(.small)
                    .disabled(model.isBusy)
                }

                if let err = st.stateLoadError {
                    Label("Migration state file error: \(err)", systemImage: "xmark.octagon.fill")
                        .font(.caption)
                        .foregroundColor(.red)
                }

                if let d24Warn = st.darwin24Warning {
                    VStack(alignment: .leading, spacing: 4) {
                        Label("Darwin 24 / macOS 15 Notice", systemImage: "exclamationmark.triangle.fill")
                            .font(.caption).bold()
                            .foregroundColor(.orange)
                        Text(d24Warn)
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }
                    .padding(8)
                    .background(Color.orange.opacity(0.10))
                    .cornerRadius(6)
                }

                Grid(alignment: .leading, horizontalSpacing: 16, verticalSpacing: 6) {
                    GridRow {
                        Text("Next Action:").bold()
                        Text(st.nextActionSummary)
                            .foregroundColor(nextActionColor(st.nextAction))
                            .gridCellColumns(3)
                    }
                    GridRow {
                        Text("BootKC Late-Bind:").bold()
                        Text(st.liveVerification.bootKCLateBindStatus)
                            .font(.system(.caption, design: .monospaced))
                            .foregroundColor(st.liveVerification.isBootKCArmed ? .green : .secondary)
                        Text("GarnetAccel:").bold()
                        Text(st.liveVerification.accelVerdict)
                            .font(.system(.caption, design: .monospaced))
                            .foregroundColor(st.liveVerification.isAccelArmed ? .green : .secondary)
                    }
                    GridRow {
                        Text("Garnet Tier:").bold()
                        Text(st.liveVerification.garnetTier)
                            .font(.system(.caption, design: .monospaced))
                            .foregroundColor(st.liveVerification.isTierFull ? .green : .secondary)
                        Text("Legacy AuxKC:").bold()
                        Text(
                            st.liveVerification.legacyAuxKCPresent
                                ? "Present (\(st.legacyAuxKCPathsPresent.count) path\(st.legacyAuxKCPathsPresent.count == 1 ? "" : "s"))"
                                : "Clean"
                        )
                        .foregroundColor(st.liveVerification.legacyAuxKCPresent ? .orange : .green)
                    }
                    GridRow {
                        Text("Live SIP:").bold()
                        Text(sipSummary(st))
                            .font(.system(.caption, design: .monospaced))
                        Text("ESP Recovery:").bold()
                        Text(espRecoveryLabel(st.espRecovery))
                            .foregroundColor(espRecoveryColor(st.espRecovery))
                    }
                }
                .font(.caption)

                let canPreviewStage = (st.state == .notStarted) && (model.payloadURL != nil)
                let canExecuteStage = canPreviewStage
                let canPreviewPurge = (st.state == .bootKCStagedPendingReboot)
                let canExecutePurge = canPreviewPurge
                    && st.liveVerification.isBootKCArmed
                    && st.liveVerification.isAccelArmed
                    && st.fsProtectionsDisabled
                let canPreviewTighten = (st.state == .legacyPurgedPendingReboot)
                let canExecuteTighten = canPreviewTighten
                    && st.liveVerification.isBootKCArmed
                    && st.liveVerification.isAccelArmed
                    && st.liveVerification.isTierFull
                    && !st.liveVerification.legacyAuxKCPresent

                VStack(alignment: .leading, spacing: 8) {
                    HStack(spacing: 8) {
                        Text("Step 1: Stage BootKC kexts & ESP rollback backup")
                            .font(.caption).bold()
                        Spacer()
                        Button("Preview") {
                            pickConfigOrUseActive(prompt: "Preview Step 1") { url in
                                model.runBootKCMigrationStage(configURL: url, dryRun: true)
                            }
                        }
                        .controlSize(.small)
                        .disabled(model.isBusy || !canPreviewStage)

                        if st.nextAction == .stageBootKC {
                            Button("Run Step 1") {
                                pickConfigOrUseActive(prompt: "Stage BootKC") { url in
                                    model.runBootKCMigrationStage(configURL: url, dryRun: false)
                                }
                            }
                            .buttonStyle(.borderedProminent)
                            .controlSize(.small)
                            .disabled(model.isBusy || !canExecuteStage)
                        } else {
                            Button("Run Step 1") {
                                pickConfigOrUseActive(prompt: "Stage BootKC") { url in
                                    model.runBootKCMigrationStage(configURL: url, dryRun: false)
                                }
                            }
                            .controlSize(.small)
                            .disabled(model.isBusy || !canExecuteStage)
                        }
                    }

                    HStack(spacing: 8) {
                        Text("Step 2: Verify BootKC armed & purge legacy AuxKC")
                            .font(.caption).bold()
                        Spacer()
                        Button("Preview") {
                            model.runBootKCMigrationPurgeLegacy(dryRun: true)
                        }
                        .controlSize(.small)
                        .disabled(model.isBusy || !canPreviewPurge)

                        if st.nextAction == .verifyAndPurgeLegacy {
                            Button("Run Step 2") {
                                model.runBootKCMigrationPurgeLegacy(dryRun: false)
                            }
                            .buttonStyle(.borderedProminent)
                            .controlSize(.small)
                            .disabled(model.isBusy || !canExecutePurge)
                        } else {
                            Button("Run Step 2") {
                                model.runBootKCMigrationPurgeLegacy(dryRun: false)
                            }
                            .controlSize(.small)
                            .disabled(model.isBusy || !canExecutePurge)
                        }
                    }

                    HStack(spacing: 8) {
                        Text("Step 3: Tighten Full SIP (0x00000000)")
                            .font(.caption).bold()
                        Spacer()
                        Button("Preview") {
                            pickConfigOrUseActive(prompt: "Preview Step 3") { url in
                                model.runBootKCMigrationTightenSip(configURL: url, dryRun: true)
                            }
                        }
                        .controlSize(.small)
                        .disabled(model.isBusy || !canPreviewTighten)

                        if st.nextAction == .tightenFullSIP {
                            Button("Run Step 3") {
                                pickConfigOrUseActive(prompt: "Tighten Full SIP") { url in
                                    model.runBootKCMigrationTightenSip(configURL: url, dryRun: false)
                                }
                            }
                            .buttonStyle(.borderedProminent)
                            .controlSize(.small)
                            .disabled(model.isBusy || !canExecuteTighten)
                        } else {
                            Button("Run Step 3") {
                                pickConfigOrUseActive(prompt: "Tighten Full SIP") { url in
                                    model.runBootKCMigrationTightenSip(configURL: url, dryRun: false)
                                }
                            }
                            .controlSize(.small)
                            .disabled(model.isBusy || !canExecuteTighten)
                        }
                    }
                }
                .padding(.top, 2)

                if st.state != .notStarted {
                    HStack {
                        Button("Reset Migration State…", role: .destructive) {
                            showResetConfirm = true
                        }
                        .controlSize(.small)
                        .disabled(model.isBusy)
                        Spacer()
                    }
                }

                DisclosureGroup("Rollback & Migration Details", isExpanded: $showRollbackDetails) {
                    VStack(alignment: .leading, spacing: 4) {
                        Text(st.rollbackGuidance)
                        Text("State file: \(st.stateFilePath)")
                            .font(.system(.caption, design: .monospaced))
                        Text("Target config: \(st.configPath ?? "Not mounted (you will be prompted to pick config.plist)")")
                            .font(.system(.caption, design: .monospaced))
                    }
                    .font(.caption)
                    .foregroundColor(.secondary)
                    .textSelection(.enabled)
                    .padding(.top, 4)
                }
                .font(.caption)
            } else {
                HStack(spacing: 8) {
                    Text("BootKC migration status unavailable.")
                        .font(.caption)
                        .foregroundColor(.secondary)
                    Button("Refresh") {
                        model.refreshBootKCMigrationStatus()
                    }
                    .controlSize(.small)
                    .disabled(model.isBusy)
                    Spacer()
                }
            }

            if !model.bootKCMigrationMessage.isEmpty {
                Text(model.bootKCMigrationMessage)
                    .font(.caption)
                    .foregroundColor(model.bootKCMigrationFailed ? .red : .green)
                    .textSelection(.enabled)
            }
        }
        .confirmationDialog(
            "Reset persisted BootKC migration state?",
            isPresented: $showResetConfirm,
            titleVisibility: .visible
        ) {
            Button("Reset Migration State", role: .destructive) {
                model.resetBootKCMigrationState()
            }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text("Clears the saved migration step checkpoint so you can restart the guided migration cleanly. Your OpenCore EFI and installed kexts are not modified.")
        }
    }

    private func pickConfigOrUseActive(prompt: String, action: (URL) -> Void) {
        if let active = model.activeOpenCoreConfigURL,
           FileManager.default.fileExists(atPath: active.path) {
            action(active)
            return
        }
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = true
        panel.allowedContentTypes = [UTType.propertyList, UTType.folder]
        panel.prompt = prompt
        panel.message = "Select your mounted EFI folder, OC folder, or config.plist"
        if panel.runModal() == .OK, let url = panel.url {
            action(url)
        }
    }

    private func migrationStateLabel(_ state: BootKCMigrationStepState) -> String {
        switch state {
        case .notStarted: return "Not Started"
        case .bootKCStagedPendingReboot: return "Step 1 Done (Reboot Pending)"
        case .legacyPurgedPendingReboot: return "Step 2 Done (Reboot Pending)"
        case .completed: return "Pure BootKC Complete"
        }
    }

    private func migrationStateColor(_ state: BootKCMigrationStepState) -> Color {
        switch state {
        case .notStarted: return .secondary
        case .bootKCStagedPendingReboot: return .orange
        case .legacyPurgedPendingReboot: return .blue
        case .completed: return .green
        }
    }

    private func nextActionColor(_ action: BootKCMigrationAction) -> Color {
        switch action {
        case .completed: return .green
        case .blocked: return .orange
        case .stageBootKC, .verifyAndPurgeLegacy, .tightenFullSIP: return .primary
        }
    }

    private func sipSummary(_ st: BootKCMigrationHostStatus) -> String {
        let hex = st.currentCSRHex ?? "Unknown"
        return st.fsProtectionsDisabled ? "\(hex) (FS unlocked)" : "\(hex) (FS locked)"
    }

    private func espRecoveryLabel(_ rec: BootKCESPRecoveryState?) -> String {
        guard let rec else { return "Mount EFI to inspect" }
        if rec.recoverEFIPresent && rec.dualSlotRollbackBackupPresent {
            return "Ready (GarnetRecover + rollback slot)"
        }
        if rec.recoverEFIPresent {
            return "GarnetRecover present (backup created on Step 1)"
        }
        return "Prepared automatically on Step 1"
    }

    private func espRecoveryColor(_ rec: BootKCESPRecoveryState?) -> Color {
        guard let rec else { return .secondary }
        return (rec.recoverEFIPresent && rec.dualSlotRollbackBackupPresent) ? .green : .secondary
    }
}
