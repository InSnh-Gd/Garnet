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
        Section("Shader & Pipeline Cache Management") {
            Text("Manages only user-owned Garnet caches in ~/Library/Caches/org.garnet, the per-user Darwin cache directory, and /private/var/tmp/garnet-pipecache.bin. Sandboxed app containers are never scanned, avoiding macOS privacy prompts and administrator privileges.")
                .font(.caption)
                .foregroundColor(.secondary)

            if let st = model.cacheStatus {
                Grid(alignment: .leading, horizontalSpacing: 16, verticalSpacing: 6) {
                    GridRow {
                        Text("Current Size:").bold()
                        Text(CacheJanitor.formatByteCount(st.totalBytes))
                            .font(.system(.caption, design: .monospaced))
                        Text("Budget:").bold()
                        Text("\(CacheJanitor.formatByteCount(st.effectiveBudgetBytes)) (\(st.ttlDays)d TTL)")
                            .font(.system(.caption, design: .monospaced))
                    }
                    GridRow {
                        Text("Reclaimable:").bold()
                        Text(CacheJanitor.formatByteCount(st.reclaimableBytes))
                            .font(.system(.caption, design: .monospaced))
                            .foregroundColor(st.reclaimableBytes > 0 ? .orange : .secondary)
                        Text("Free Disk Space:").bold()
                        if let free = st.freeDiskBytes {
                            Text(st.lowDiskPressure
                                 ? "\(CacheJanitor.formatByteCount(free)) (Low Disk: N-1 grace off)"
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
                        Text("24h Janitor Agent:").bold()
                        Text(janitorStatusLabel(st.janitor))
                            .foregroundColor(janitorStatusColor(st.janitor))
                            .gridCellColumns(3)
                    }
                }
                .font(.caption)

                Toggle(
                    "Run 24h Background Cache Janitor (low-priority I/O, no GPU wakeup)",
                    isOn: Binding(
                        get: { st.janitor.installed },
                        set: { enabled in
                            model.setCacheJanitorEnabled(enabled)
                        }
                    )
                )
                .disabled(model.isRunningCacheAction)

                HStack(spacing: 12) {
                    Button {
                        model.pruneOldCaches()
                    } label: {
                        Label("Prune Old Versions", systemImage: "scissors")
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
                    Text("Scanning user shader and pipeline caches...")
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
            "Clear active Garnet shader and pipeline caches?",
            isPresented: $showClearCacheConfirm,
            titleVisibility: .visible
        ) {
            Button("Clear Active Cache", role: .destructive) {
                model.clearActiveCaches()
            }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text("Moves active cache directories aside atomically before deleting them so running apps remain safe. Apps will rebuild shaders on next launch. Sandboxed app containers are untouched.")
        }
    }

    private func janitorStatusLabel(_ st: CacheJanitorAgentStatus) -> String {
        if st.isSymlink {
            return "Blocked (plist path is a symbolic link)"
        }
        if st.installed && st.loaded {
            return "Installed & Loaded (every 24h, Background / LowPriorityIO)"
        }
        if st.installed {
            return "Installed (not currently loaded in launchd)"
        }
        return "Not Installed"
    }

    private func janitorStatusColor(_ st: CacheJanitorAgentStatus) -> Color {
        if st.isSymlink { return .red }
        if st.installed && st.loaded { return .green }
        if st.installed { return .orange }
        return .secondary
    }
}
