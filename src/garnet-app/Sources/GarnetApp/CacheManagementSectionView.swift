// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import SwiftUI
#if canImport(GarnetCore)
import GarnetCore
#endif

struct CacheManagementSectionView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var showClearCacheConfirm: Bool = false

    var body: some View {
        Section("Shader Cache") {
            Text("Manages Garnet's user shader caches only. Sandboxed app containers are never touched.")
                .font(.caption)
                .foregroundColor(.secondary)

            if let st = model.cacheStatus {
                Grid(alignment: .leading, horizontalSpacing: 16, verticalSpacing: 6) {
                    GridRow {
                        Text("Cache Size:").bold()
                        Text(CacheJanitor.formatByteCount(st.totalBytes))
                            .font(.system(.caption, design: .monospaced))
                        Text("Budget:").bold()
                        Text("\(CacheJanitor.formatByteCount(st.effectiveBudgetBytes)) (\(st.ttlDays)-day limit)")
                            .font(.system(.caption, design: .monospaced))
                    }
                    GridRow {
                        Text("Reclaimable:").bold()
                        Text(CacheJanitor.formatByteCount(st.reclaimableBytes))
                            .font(.system(.caption, design: .monospaced))
                            .foregroundColor(st.reclaimableBytes > 0 ? .orange : .secondary)
                        Text("Free Disk:").bold()
                        if let free = st.freeDiskBytes {
                            Text(st.lowDiskPressure
                                 ? "\(CacheJanitor.formatByteCount(free)) (Low Disk)"
                                 : CacheJanitor.formatByteCount(free))
                                .font(.system(.caption, design: .monospaced))
                                .foregroundColor(st.lowDiskPressure ? .orange : .secondary)
                        } else {
                            Text("Unavailable")
                                .font(.caption)
                                .foregroundColor(.secondary)
                        }
                    }
                    GridRow {
                        Text("Auto Cleanup:").bold()
                        Text(janitorStatusLabel(st.janitor))
                            .foregroundColor(janitorStatusColor(st.janitor))
                            .gridCellColumns(3)
                    }
                }
                .font(.caption)

                VStack(alignment: .leading, spacing: 2) {
                    Toggle(
                        "Clean old caches automatically",
                        isOn: Binding(
                            get: { st.janitor.installed },
                            set: { enabled in
                                model.setCacheJanitorEnabled(enabled)
                            }
                        )
                    )
                    .disabled(model.isRunningCacheAction)
                    Text("Runs once a day in the background with low disk priority.")
                        .font(.caption)
                        .foregroundColor(.secondary)
                }

                HStack(spacing: 12) {
                    Button {
                        model.pruneOldCaches()
                    } label: {
                        Label("Remove Old Caches", systemImage: "scissors")
                    }
                    .disabled(model.isRunningCacheAction)

                    Button(role: .destructive) {
                        showClearCacheConfirm = true
                    } label: {
                        Label("Clear Active Cache…", systemImage: "trash")
                    }
                    .disabled(model.isRunningCacheAction)

                    Button("Refresh") {
                        model.refreshCacheStatus()
                    }
                    .disabled(model.isRunningCacheAction)

                    if model.isRunningCacheAction {
                        ProgressView().controlSize(.small)
                    }
                    Spacer()
                }
            } else if model.isLoadingCacheStatus {
                HStack(spacing: 8) {
                    ProgressView().controlSize(.small)
                    Text("Checking shader caches...")
                        .font(.caption)
                        .foregroundColor(.secondary)
                }
            } else {
                HStack(spacing: 12) {
                    Text("Cache status unavailable.")
                        .font(.caption)
                        .foregroundColor(.secondary)
                    Button("Retry") {
                        model.refreshCacheStatus()
                    }
                    .disabled(model.isRunningCacheAction)
                    Spacer()
                }
            }

            if !model.cacheActionMessage.isEmpty {
                Text(model.cacheActionMessage)
                    .font(.caption)
                    .foregroundColor(model.cacheActionFailed ? .red : .green)
                    .textSelection(.enabled)
            }
        }
        .confirmationDialog(
            "Clear active Garnet shader caches?",
            isPresented: $showClearCacheConfirm,
            titleVisibility: .visible
        ) {
            Button("Clear Active Cache", role: .destructive) {
                model.clearActiveCaches()
            }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text("Running apps stay safe and rebuild shaders the next time they open. Sandboxed app containers are not affected.")
        }
    }

    private func janitorStatusLabel(_ st: CacheJanitorAgentStatus) -> String {
        if st.isSymlink {
            return "Blocked (agent file is a symlink)"
        }
        if st.installed && st.loaded {
            return "Active (runs every 24 hours)"
        }
        if st.installed {
            return "Installed (not running)"
        }
        return "Off"
    }

    private func janitorStatusColor(_ st: CacheJanitorAgentStatus) -> Color {
        if st.isSymlink { return .red }
        if st.installed && st.loaded { return .green }
        if st.installed { return .orange }
        return .secondary
    }
}
