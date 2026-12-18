// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet-framepath.cpp: Standalone internal Frame-Path pipeline latency CLI
// test tool (tools/rdna4/native; intentionally NOT embedded in Garnet.app UI).
// Consumes the on-demand kernel garnet_trace_ring (selectors 57/58) with zero
// hot-path IORegistry reads and zero overhead when inactive.

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <unistd.h>
#include <mach/mach_time.h>

#include "GarnetNativeABI.h"
#include "amd/garnet_framepath_pure.h"

namespace {

volatile sig_atomic_t gStopRequested = 0;

void handle_signal(int) {
    gStopRequested = 1;
}

uint64_t host_now_ns() {
    static mach_timebase_info_data_t tb { 0u, 0u };
    if (tb.denom == 0u) mach_timebase_info(&tb);
    const uint64_t t = mach_absolute_time();
    return (t / tb.denom) * tb.numer + ((t % tb.denom) * tb.numer) / tb.denom;
}

struct DisplayMeta {
    bool     present { false };
    char     transport[16] { "DISP" };
    uint32_t otg { 0u };
};

void read_cf_string_prop(io_registry_entry_t entry, CFStringRef key, char *out, size_t outCap) {
    CFTypeRef ref = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
    if (ref && CFGetTypeID(ref) == CFStringGetTypeID()) {
        CFStringGetCString(static_cast<CFStringRef>(ref), out, static_cast<CFIndex>(outCap), kCFStringEncodingUTF8);
    }
    if (ref) CFRelease(ref);
}

bool read_cf_u32_prop(io_registry_entry_t entry, CFStringRef key, uint32_t *out) {
    bool ok = false;
    CFTypeRef ref = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
    if (ref && CFGetTypeID(ref) == CFNumberGetTypeID()) {
        int64_t v = 0;
        if (CFNumberGetValue(static_cast<CFNumberRef>(ref), kCFNumberSInt64Type, &v) && v >= 0) {
            *out = static_cast<uint32_t>(v);
            ok = true;
        }
    }
    if (ref) CFRelease(ref);
    return ok;
}

bool read_cf_bool_prop(io_registry_entry_t entry, CFStringRef key, bool defVal) {
    bool out = defVal;
    CFTypeRef ref = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
    if (ref && CFGetTypeID(ref) == CFBooleanGetTypeID()) {
        out = CFBooleanGetValue(static_cast<CFBooleanRef>(ref));
    }
    if (ref) CFRelease(ref);
    return out;
}

void query_displays_once(DisplayMeta out[amdgpu::framepath::kMaxDisplays]) {
    io_service_t pri = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching("AMDGarnetPrimaryFramebuffer"));
    if (pri != IO_OBJECT_NULL) {
        out[0].present = true;
        std::snprintf(out[0].transport, sizeof(out[0].transport), "DP/Primary");
        char hdcp[128] {};
        read_cf_string_prop(pri, CFSTR("Garnet,HdcpState"), hdcp, sizeof(hdcp));
        if (std::strstr(hdcp, "link=dp")) {
            std::snprintf(out[0].transport, sizeof(out[0].transport), "DP");
        } else if (std::strstr(hdcp, "link=hdmi")) {
            std::snprintf(out[0].transport, sizeof(out[0].transport), "HDMI");
        }
        IOObjectRelease(pri);
    }

    io_iterator_t it = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("GarnetDisplayNub"), &it) == KERN_SUCCESS) {
        io_service_t svc = IO_OBJECT_NULL;
        uint32_t nextIdx = 1u;
        while ((svc = IOIteratorNext(it)) != IO_OBJECT_NULL) {
            const bool online = read_cf_bool_prop(svc, CFSTR("Garnet,Online"), false);
            if (online && nextIdx < amdgpu::framepath::kMaxDisplays) {
                out[nextIdx].present = true;
                read_cf_string_prop(svc, CFSTR("Garnet,DisplayTransport"),
                                    out[nextIdx].transport, sizeof(out[nextIdx].transport));
                (void)read_cf_u32_prop(svc, CFSTR("Garnet,DisplayOTG"), &out[nextIdx].otg);
                ++nextIdx;
            }
            IOObjectRelease(svc);
        }
        IOObjectRelease(it);
    }
}

kern_return_t trace_ctrl(io_connect_t conn, uint32_t op, rdna4n_trace_ctrl_out *out) {
    rdna4n_trace_ctrl_in in { op, 0u };
    size_t outSz = sizeof(*out);
    std::memset(out, 0, sizeof(*out));
    return IOConnectCallStructMethod(conn, RDNA4N_SEL_TRACE_CTRL, &in, sizeof(in), out, &outSz);
}

kern_return_t trace_read(io_connect_t conn, rdna4n_trace_read_out *out) {
    size_t outSz = sizeof(*out);
    std::memset(out, 0, sizeof(*out));
    return IOConnectCallStructMethod(conn, RDNA4N_SEL_TRACE_READ, nullptr, 0u, out, &outSz);
}

void print_stage_line(const char *label, const amdgpu::framepath::LatencyQuantiles &q, const char *emptyText) {
    if (q.count == 0ull) {
        std::printf("  %-22s %s\n", label, emptyText);
        return;
    }
    std::printf("  %-22s avg=%6.3f ms  p50=%6.3f  p95=%6.3f  p99=%6.3f  max=%6.3f  (x%llu)\n",
                label, q.avgMs, q.p50Ms, q.p95Ms, q.p99Ms, q.maxMs,
                static_cast<unsigned long long>(q.count));
}

void print_window_text(uint32_t winIdx, const amdgpu::framepath::WindowSummary &s,
                       const DisplayMeta meta[amdgpu::framepath::kMaxDisplays], bool wsOnly) {
    std::time_t nowT = std::time(nullptr);
    struct tm tmBuf {};
    localtime_r(&nowT, &tmBuf);
    char ts[32] {};
    std::strftime(ts, sizeof(ts), "%H:%M:%S", &tmBuf);

    const double budgetMs = static_cast<double>(s.budgetNs) / 1e6;
    std::printf("\n[FramePath #%u | %s | %.2fs | %s | recs=%llu]\n",
                winIdx, ts, s.windowSec, wsOnly ? "WindowServer-only" : "All-clients",
                static_cast<unsigned long long>(s.recordsProcessed));
    std::printf("  Pipeline: GarnetMetal -> GarnetAccel -> GarnetFB/DCN\n");
    print_stage_line("VCN/P010 -> Submit", s.vcnToSubmit, "not captured (no VCN activity)");
    if (s.vcnDecode.count > 0ull) {
        print_stage_line("VCN HW Decode", s.vcnDecode, "-");
    }
    print_stage_line("Queue Accept", s.queueAccept, "no submits");
    if (!wsOnly && s.wsQueueAccept.count > 0ull) {
        print_stage_line("  (WindowServer)", s.wsQueueAccept, "-");
    }
    print_stage_line("GPU Confirm", s.gpuComplete, "no retires");
    if (!wsOnly && s.wsGpuComplete.count > 0ull) {
        print_stage_line("  (WindowServer)", s.wsGpuComplete, "-");
    }
    print_stage_line("GPU Copy / SDMA", s.gpuCopy, "0 (pure zero-copy)");
    print_stage_line("Zero-Copy Flip", s.zeroCopyFlip, "no flips");

    if (s.latestHead.valid) {
        std::printf("  Latest Head (seq=%llu pid=%u%s): accept=%.3f ms",
                    static_cast<unsigned long long>(s.latestHead.seqno),
                    s.latestHead.pid,
                    s.latestHead.isWs ? " WS" : "",
                    static_cast<double>(s.latestHead.acceptNs) / 1e6);
        if (s.latestHead.hasRetire) {
            std::printf("  gpu_confirm=%.3f ms", static_cast<double>(s.latestHead.gpuRetireNs) / 1e6);
        }
        if (s.latestHead.hasCopy) {
            std::printf("  copy=%.3f ms", static_cast<double>(s.latestHead.copyNs) / 1e6);
        }
        if (s.latestHead.hasFlip) {
            std::printf("  flip_delta=%.3f ms", static_cast<double>(s.latestHead.flipDeltaNs) / 1e6);
        }
        std::printf("\n");
    }

    std::printf("  Displays:\n");
    bool anyDisp = false;
    for (uint32_t i = 0u; i < amdgpu::framepath::kMaxDisplays; ++i) {
        const auto &d = s.displays[i];
        if (!d.seen && !meta[i].present) continue;
        anyDisp = true;
        const double hz = (d.lastPeriodNs > 0ull) ? (1e9 / static_cast<double>(d.lastPeriodNs)) : 0.0;
        const double zcRate = static_cast<double>(d.zeroCopyFlips) / s.windowSec;
        const double cpRate = static_cast<double>(d.copyFlips) / s.windowSec;
        const double flRate = static_cast<double>(d.confirmedFlips()) / s.windowSec;
        const double vblRate = static_cast<double>(d.vblCount) / s.windowSec;
        const uint32_t otg = d.seen ? d.otg : meta[i].otg;
        std::printf("    H%u (%-10s OTG%u %5.1f Hz): zero_copy=%5.1f/s copy=%4.1f/s flip=%5.1f/s vbl=%5.1f/s | late_vbl=%llu held_retry=%llu dcc=%llu pageon=%llu\n",
                    i, meta[i].transport, otg, hz, zcRate, cpRate, flRate, vblRate,
                    static_cast<unsigned long long>(d.lateVblCount),
                    static_cast<unsigned long long>(d.heldBusyFlips),
                    static_cast<unsigned long long>(d.dccFlips),
                    static_cast<unsigned long long>(d.pageonFlips));
    }
    if (!anyDisp) {
        std::printf("    (no active display events captured)\n");
    }

    std::printf("  Anomalies: GPU>=%.2fms=+%llu  GPU_timeout=+%llu  held_or_stale=+%llu  ring_drop=+%llu\n",
                budgetMs,
                static_cast<unsigned long long>(s.gpuOverBudget),
                static_cast<unsigned long long>(s.gpuTimeouts),
                static_cast<unsigned long long>(s.staleHeldFlips),
                static_cast<unsigned long long>(s.droppedDelta));
    std::fflush(stdout);
}

void print_window_json(uint32_t winIdx, const amdgpu::framepath::WindowSummary &s) {
    auto emitQ = [](const char *k, const amdgpu::framepath::LatencyQuantiles &q, bool comma) {
        std::printf("\"%s\":{\"count\":%llu,\"avg_ms\":%.4f,\"p50_ms\":%.4f,\"p95_ms\":%.4f,\"p99_ms\":%.4f,\"max_ms\":%.4f}%s",
                    k, static_cast<unsigned long long>(q.count), q.avgMs, q.p50Ms, q.p95Ms, q.p99Ms, q.maxMs,
                    comma ? "," : "");
    };
    std::printf("{\"window\":%u,\"window_sec\":%.4f,\"budget_ms\":%.3f,\"records\":%llu,",
                winIdx, s.windowSec, static_cast<double>(s.budgetNs) / 1e6,
                static_cast<unsigned long long>(s.recordsProcessed));
    emitQ("vcn_to_submit", s.vcnToSubmit, true);
    emitQ("vcn_decode", s.vcnDecode, true);
    emitQ("queue_accept", s.queueAccept, true);
    emitQ("gpu_confirm", s.gpuComplete, true);
    emitQ("gpu_copy", s.gpuCopy, true);
    emitQ("zero_copy_flip", s.zeroCopyFlip, true);
    std::printf("\"anomalies\":{\"gpu_over_budget\":%llu,\"gpu_timeouts\":%llu,\"held_or_stale\":%llu,\"ring_drops\":%llu},\"displays\":[",
                static_cast<unsigned long long>(s.gpuOverBudget),
                static_cast<unsigned long long>(s.gpuTimeouts),
                static_cast<unsigned long long>(s.staleHeldFlips),
                static_cast<unsigned long long>(s.droppedDelta));
    bool first = true;
    for (uint32_t i = 0u; i < amdgpu::framepath::kMaxDisplays; ++i) {
        const auto &d = s.displays[i];
        if (!d.seen) continue;
        if (!first) std::printf(",");
        first = false;
        std::printf("{\"head\":%u,\"otg\":%u,\"period_ns\":%llu,\"zero_copy\":%llu,\"copy\":%llu,\"held_retry\":%llu,\"vbl\":%llu,\"late_vbl\":%llu,\"dcc\":%llu,\"pageon\":%llu}",
                    i, d.otg,
                    static_cast<unsigned long long>(d.lastPeriodNs),
                    static_cast<unsigned long long>(d.zeroCopyFlips),
                    static_cast<unsigned long long>(d.copyFlips),
                    static_cast<unsigned long long>(d.heldBusyFlips),
                    static_cast<unsigned long long>(d.vblCount),
                    static_cast<unsigned long long>(d.lateVblCount),
                    static_cast<unsigned long long>(d.dccFlips),
                    static_cast<unsigned long long>(d.pageonFlips));
    }
    std::printf("]}\n");
    std::fflush(stdout);
}

const char *replay_kind_name(amdgpu::framepath::ReplayKind k) {
    using amdgpu::framepath::ReplayKind;
    switch (k) {
    case ReplayKind::GfxSubmit: return "GFX_SUBMIT";
    case ReplayKind::GfxRetire: return "GFX_RETIRE";
    case ReplayKind::KcqRetire: return "KCQ_RETIRE";
    case ReplayKind::SdmaCopy:  return "SDMA_COPY";
    case ReplayKind::VcnRetire: return "VCN_RETIRE";
    case ReplayKind::OtgFlip:   return "OTG_FLIP";
    case ReplayKind::OtgVbl:    return "OTG_VBL";
    }
    return "EVENT";
}

void print_replay(const amdgpu::framepath::Analyzer &az) {
    amdgpu::framepath::ReplayEntry entries[amdgpu::framepath::kMaxReplayEntries];
    const uint32_t n = az.copyReplay(entries, amdgpu::framepath::kMaxReplayEntries);
    std::printf("\n=== Frame-Path Replay (latest %u events) ===\n", n);
    if (n == 0u) return;
    const uint64_t t0 = entries[0].hostNs;
    for (uint32_t i = 0u; i < n; ++i) {
        const auto &e = entries[i];
        const double relMs = (e.hostNs >= t0) ? (static_cast<double>(e.hostNs - t0) / 1e6) : 0.0;
        const double durMs = static_cast<double>(e.durationNs) / 1e6;
        std::printf("  +%8.3f ms  %-10s  eng=%u  seq=%-8llu  dur=%7.3f ms  pid=%-5u  flags=0x%x\n",
                    relMs, replay_kind_name(e.kind), e.engineId,
                    static_cast<unsigned long long>(e.seqno), durMs, e.pid, e.flags);
    }
}

void print_usage(const char *argv0) {
    std::fprintf(stderr,
        "Usage: sudo %s [options]\n"
        "  --interval <sec>     Sampling window seconds (default: 1.0)\n"
        "  --count <N>          Number of windows before exit (0 = until Ctrl-C, default: 5)\n"
        "  --budget-ms <ms>     Override GPU frame-budget threshold in ms (0 = auto from display Hz)\n"
        "  --ws-only            Filter GFX/KCQ submit & retire stats to WindowServer sessions only\n"
        "  --replay             Print chronological per-event replay table at exit\n"
        "  --json               Emit one JSON object per window\n"
        "  --perfetto <file>    Write raw trace records as a Perfetto .pftrace file\n",
        argv0);
}

} // namespace

int main(int argc, char **argv) {
    double intervalSec = 1.0;
    uint32_t maxWindows = 5u;
    double budgetMsOverride = 0.0;
    bool wsOnly = false;
    bool showReplay = false;
    bool jsonOut = false;
    const char *perfettoPath = nullptr;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--interval") == 0 && i + 1 < argc) {
            intervalSec = std::atof(argv[++i]);
            if (intervalSec < 0.1 || intervalSec > 60.0) {
                std::fprintf(stderr, "garnet-framepath: --interval must be in [0.1, 60.0]\n");
                return 2;
            }
        } else if (std::strcmp(argv[i], "--count") == 0 && i + 1 < argc) {
            maxWindows = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (std::strcmp(argv[i], "--budget-ms") == 0 && i + 1 < argc) {
            budgetMsOverride = std::atof(argv[++i]);
        } else if (std::strcmp(argv[i], "--ws-only") == 0) {
            wsOnly = true;
        } else if (std::strcmp(argv[i], "--replay") == 0) {
            showReplay = true;
        } else if (std::strcmp(argv[i], "--json") == 0) {
            jsonOut = true;
        } else if (std::strcmp(argv[i], "--perfetto") == 0 && i + 1 < argc) {
            perfettoPath = argv[++i];
        } else if (std::strcmp(argv[i], "-h") == 0 || std::strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            std::fprintf(stderr, "garnet-framepath: unknown option: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("GarnetDriver"));
    if (svc == IO_OBJECT_NULL) {
        std::fprintf(stderr, "garnet-framepath: GarnetDriver not found in IORegistry\n");
        return 1;
    }
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), RDNA4N_UC_TYPE, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL) {
        std::fprintf(stderr, "garnet-framepath: IOServiceOpen(type=%u) failed kr=0x%x (run with sudo)\n",
                     RDNA4N_UC_TYPE, kr);
        return 1;
    }

    const uint64_t helloIn[2] = { RDNA4N_ABI_VERSION, RDNA4N_HELLO_F_MINOR };
    uint64_t helloOut[4] {};
    uint32_t helloOutCnt = 4u;
    kr = IOConnectCallScalarMethod(conn, RDNA4N_SEL_HELLO, helloIn, 2u, helloOut, &helloOutCnt);
    if (kr != KERN_SUCCESS) {
        std::fprintf(stderr, "garnet-framepath: RDNA4N_SEL_HELLO failed kr=0x%x\n", kr);
        IOServiceClose(conn);
        return 1;
    }

    FILE *pfOut = nullptr;
    if (perfettoPath) {
        pfOut = std::fopen(perfettoPath, "wb");
        if (!pfOut) {
            std::fprintf(stderr, "garnet-framepath: failed to open %s for writing\n", perfettoPath);
            IOServiceClose(conn);
            return 1;
        }
    }

    DisplayMeta meta[amdgpu::framepath::kMaxDisplays] {};
    query_displays_once(meta);

    rdna4n_trace_ctrl_out ctrl {};
    kr = trace_ctrl(conn, RDNA4N_TRACE_OP_ENABLE, &ctrl);
    if (kr != KERN_SUCCESS || ctrl.enabled == 0u) {
        std::fprintf(stderr, "garnet-framepath: TRACE_CTRL(ENABLE) failed kr=0x%x (need root / no concurrent tracer)\n", kr);
        if (pfOut) std::fclose(pfOut);
        IOServiceClose(conn);
        return 1;
    }

    const uint64_t budgetNs = (budgetMsOverride > 0.0) ? static_cast<uint64_t>(budgetMsOverride * 1e6) : 0ull;
    amdgpu::framepath::Analyzer az(budgetNs, wsOnly);
    az.resetWindow(ctrl.dropped_count);

    amdgpu::trace_ring::DualClockAnchor anchor {};
    anchor.gpuTscTicks = ctrl.anchor_gpu_tsc;
    anchor.hostAbsNs   = ctrl.anchor_host_ns;
    anchor.tscHz       = ctrl.tsc_hz ? ctrl.tsc_hz : RDNA4N_TRACE_TSC_HZ;

    const uint64_t intervalNs = static_cast<uint64_t>(intervalSec * 1e9);
    uint64_t winStartNs = host_now_ns();
    uint32_t winCount = 0u;
    uint64_t lastPerfettoDrops = ctrl.dropped_count;

    rdna4n_trace_read_out batch {};
    while (!gStopRequested) {
        // Drain all available records in tight non-sleeping batches, then sleep 25 ms.
        for (uint32_t burst = 0u; burst < 64u; ++burst) {
            kr = trace_read(conn, &batch);
            if (kr != KERN_SUCCESS) break;
            if (batch.anchor_gpu_tsc != 0ull) {
                anchor.gpuTscTicks = batch.anchor_gpu_tsc;
                anchor.hostAbsNs   = batch.anchor_host_ns;
            }
            az.noteDroppedTotal(batch.dropped_count);
            for (uint32_t i = 0u; i < batch.count; ++i) {
                az.ingest(batch.records[i]);
                if (pfOut) {
                    const bool hadDrop = (batch.dropped_count > lastPerfettoDrops);
                    lastPerfettoDrops = batch.dropped_count;
                    uint8_t wire[256];
                    const size_t n = amdgpu::trace_ring::encode_perfetto_record(
                        anchor, batch.records[i], hadDrop, wire, sizeof(wire));
                    if (n > 0u) std::fwrite(wire, 1u, n, pfOut);
                }
            }
            if (batch.count < RDNA4N_TRACE_READ_MAX_RECS) break;
        }

        const uint64_t nowNs = host_now_ns();
        if (nowNs >= winStartNs && (nowNs - winStartNs) >= intervalNs) {
            const double actualSec = static_cast<double>(nowNs - winStartNs) / 1e9;
            ++winCount;
            const auto summary = az.summarizeWindow(actualSec);
            if (jsonOut) {
                print_window_json(winCount, summary);
            } else {
                print_window_text(winCount, summary, meta, wsOnly);
            }
            az.resetWindow(batch.dropped_count);
            winStartNs = nowNs;
            if (maxWindows > 0u && winCount >= maxWindows) break;
        } else {
            usleep(25000);
        }
    }

    if (showReplay && !jsonOut) {
        print_replay(az);
    }

    rdna4n_trace_ctrl_out disOut {};
    (void)trace_ctrl(conn, RDNA4N_TRACE_OP_DISABLE, &disOut);
    if (pfOut) std::fclose(pfOut);
    IOServiceClose(conn);
    return 0;
}
