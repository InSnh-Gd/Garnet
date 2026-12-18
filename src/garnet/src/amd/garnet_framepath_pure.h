// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_framepath_pure.h: Freestanding, host-testable frame-path pipeline
// latency aggregator consuming rdna4n_trace_record streams from garnet_trace_ring.
// Used strictly by internal CLI test tooling (tools/rdna4/native/garnet-framepath.cpp).

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "garnet_trace_ring_pure.h"

namespace amdgpu::framepath {

constexpr uint32_t kMaxDisplays        = 4u;
constexpr uint32_t kMaxWindowSamples   = 2048u;
constexpr uint32_t kMaxReplayEntries   = 256u;
constexpr uint64_t kVcnMatchWindowNs   = 100000000ull; // 100 ms max VCN retire -> GFX submit correlation
constexpr uint64_t kDefaultBudgetNs    = 16670000ull;  // 16.67 ms (60 Hz fallback when no VBL seen)

struct LatencyQuantiles {
    uint64_t count { 0ull };
    double   avgMs { 0.0 };
    double   p50Ms { 0.0 };
    double   p95Ms { 0.0 };
    double   p99Ms { 0.0 };
    double   maxMs { 0.0 };
};

struct StageAccumulator {
    uint64_t count      { 0ull };
    uint64_t sumNs      { 0ull };
    uint64_t minNs      { UINT64_MAX };
    uint64_t maxNs      { 0ull };
    uint32_t stored     { 0u };
    uint64_t samples[kMaxWindowSamples] {};

    void reset() {
        count  = 0ull;
        sumNs  = 0ull;
        minNs  = UINT64_MAX;
        maxNs  = 0ull;
        stored = 0u;
    }

    void add(uint64_t ns) {
        ++count;
        sumNs += ns;
        if (ns < minNs) minNs = ns;
        if (ns > maxNs) maxNs = ns;
        if (stored < kMaxWindowSamples) {
            samples[stored++] = ns;
        } else {
            // Deterministic stride replacement keeps representative tail without PRNG state.
            const uint32_t idx = static_cast<uint32_t>((count * 2654435761ull) % kMaxWindowSamples);
            samples[idx] = ns;
        }
    }

    LatencyQuantiles summarize() const {
        LatencyQuantiles q {};
        q.count = count;
        if (count == 0ull || stored == 0u) return q;
        q.avgMs = (static_cast<double>(sumNs) / static_cast<double>(count)) / 1e6;
        q.maxMs = static_cast<double>(maxNs) / 1e6;

        uint64_t tmp[kMaxWindowSamples];
        memcpy(tmp, samples, static_cast<size_t>(stored) * sizeof(uint64_t));
        // Iterative heapsort: O(N log N) worst-case, zero recursion/heap allocation.
        const uint32_t n = stored;
        auto siftDown = [&tmp](uint32_t start, uint32_t end) {
            uint32_t root = start;
            while (root * 2u + 1u <= end) {
                uint32_t child = root * 2u + 1u;
                uint32_t swapIdx = root;
                if (tmp[swapIdx] < tmp[child]) swapIdx = child;
                if (child + 1u <= end && tmp[swapIdx] < tmp[child + 1u]) swapIdx = child + 1u;
                if (swapIdx == root) return;
                const uint64_t t = tmp[root];
                tmp[root] = tmp[swapIdx];
                tmp[swapIdx] = t;
                root = swapIdx;
            }
        };
        if (n > 1u) {
            for (uint32_t i = n / 2u; i > 0u; --i) {
                siftDown(i - 1u, n - 1u);
            }
            for (uint32_t end = n - 1u; end > 0u; --end) {
                const uint64_t t = tmp[end];
                tmp[end] = tmp[0];
                tmp[0] = t;
                siftDown(0u, end - 1u);
            }
        }
        auto pick = [&tmp, n](uint32_t pctNum, uint32_t pctDen) -> double {
            const uint64_t idx = (static_cast<uint64_t>(n - 1u) * pctNum) / pctDen;
            return static_cast<double>(tmp[idx]) / 1e6;
        };
        q.p50Ms = pick(50u, 100u);
        q.p95Ms = pick(95u, 100u);
        q.p99Ms = pick(99u, 100u);
        return q;
    }
};

struct DisplayWindowStats {
    bool     seen           { false };
    uint32_t dispIdx        { 0u };
    uint32_t otg            { 0u };
    uint64_t lastPeriodNs   { 0ull };
    uint64_t zeroCopyFlips  { 0ull };
    uint64_t copyFlips      { 0ull };
    uint64_t heldBusyFlips  { 0ull };
    uint64_t pageonFlips    { 0ull };
    uint64_t dccFlips       { 0ull };
    uint64_t otherFlips     { 0ull };
    uint64_t vblCount       { 0ull };
    uint64_t lateVblCount   { 0ull };
    uint64_t swVblCount     { 0ull };

    void reset(uint32_t idx) {
        seen          = false;
        dispIdx       = idx;
        otg           = 0u;
        lastPeriodNs  = 0ull;
        zeroCopyFlips = 0ull;
        copyFlips     = 0ull;
        heldBusyFlips = 0ull;
        pageonFlips   = 0ull;
        dccFlips      = 0ull;
        otherFlips    = 0ull;
        vblCount      = 0ull;
        lateVblCount  = 0ull;
        swVblCount    = 0ull;
    }

    uint64_t confirmedFlips() const { return zeroCopyFlips + copyFlips; }
};

struct LatestHeadTrace {
    bool     valid         { false };
    bool     isWs          { false };
    uint32_t pid           { 0u };
    uint64_t seqno         { 0ull };
    uint64_t submitHostNs  { 0ull };
    uint64_t acceptNs      { 0ull };
    bool     hasRetire     { false };
    uint64_t gpuRetireNs   { 0ull };
    bool     hasCopy       { false };
    uint64_t copyNs        { 0ull };
    bool     hasFlip       { false };
    uint64_t flipDeltaNs   { 0ull };
};

enum class ReplayKind : uint8_t {
    GfxSubmit = 0u,
    GfxRetire = 1u,
    KcqRetire = 2u,
    SdmaCopy  = 3u,
    VcnRetire = 4u,
    OtgFlip   = 5u,
    OtgVbl    = 6u,
};

struct ReplayEntry {
    ReplayKind kind        { ReplayKind::GfxSubmit };
    uint64_t   hostNs      { 0ull };
    uint64_t   seqno       { 0ull };
    uint64_t   durationNs  { 0ull };
    uint32_t   engineId    { 0u };
    uint32_t   pid         { 0u };
    uint32_t   flags       { 0u };
};

struct WindowSummary {
    double             windowSec         { 1.0 };
    uint64_t           budgetNs          { kDefaultBudgetNs };
    LatencyQuantiles   vcnToSubmit       {};
    LatencyQuantiles   vcnDecode         {};
    LatencyQuantiles   queueAccept       {};
    LatencyQuantiles   wsQueueAccept     {};
    LatencyQuantiles   gpuComplete       {};
    LatencyQuantiles   wsGpuComplete     {};
    LatencyQuantiles   gpuCopy           {};
    LatencyQuantiles   zeroCopyFlip      {};
    uint64_t           gpuOverBudget     { 0ull };
    uint64_t           gpuTimeouts       { 0ull };
    uint64_t           staleHeldFlips    { 0ull };
    uint64_t           droppedDelta      { 0ull };
    uint64_t           recordsProcessed  { 0ull };
    LatestHeadTrace    latestHead        {};
    DisplayWindowStats displays[kMaxDisplays] {};
};

class Analyzer {
public:
    explicit Analyzer(uint64_t overrideBudgetNs = 0ull, bool wsOnly = false)
        : overrideBudgetNs_(overrideBudgetNs), wsOnly_(wsOnly) {
        resetWindow(0ull);
    }

    void setOverrideBudgetNs(uint64_t ns) { overrideBudgetNs_ = ns; }
    void setWsOnly(bool wsOnly) { wsOnly_ = wsOnly; }

    void resetWindow(uint64_t prevDropped) {
        vcnToSubmit_.reset();
        vcnDecode_.reset();
        queueAccept_.reset();
        wsQueueAccept_.reset();
        gpuComplete_.reset();
        wsGpuComplete_.reset();
        gpuCopy_.reset();
        zeroCopyFlip_.reset();
        for (uint32_t i = 0u; i < kMaxDisplays; ++i) {
            const uint64_t savedPeriod = displays_[i].lastPeriodNs;
            const uint32_t savedOtg    = displays_[i].otg;
            const bool     savedSeen   = displays_[i].seen;
            displays_[i].reset(i);
            displays_[i].lastPeriodNs  = savedPeriod;
            displays_[i].otg           = savedOtg;
            displays_[i].seen          = savedSeen;
        }
        gpuOverBudget_    = 0ull;
        gpuTimeouts_      = 0ull;
        staleHeldFlips_   = 0ull;
        recordsProcessed_ = 0ull;
        windowBaseDrop_   = prevDropped;
        lastDropped_      = prevDropped;
    }

    void noteDroppedTotal(uint64_t totalDropped) {
        if (totalDropped > lastDropped_) lastDropped_ = totalDropped;
    }

    uint64_t activeBudgetNs() const {
        if (overrideBudgetNs_ > 0ull) return overrideBudgetNs_;
        uint64_t best = 0ull;
        for (uint32_t i = 0u; i < kMaxDisplays; ++i) {
            if (displays_[i].seen && displays_[i].lastPeriodNs > 0ull) {
                if (best == 0ull || displays_[i].lastPeriodNs < best) {
                    best = displays_[i].lastPeriodNs;
                }
            }
        }
        return (best > 0ull) ? best : kDefaultBudgetNs;
    }

    void ingest(const rdna4n_trace_record &r) {
        ++recordsProcessed_;
        const bool isWs = (r.flags & trace_ring::kTraceFlagSubmitWs) != 0u;

        switch (r.event_type) {
        case RDNA4N_TRACE_EV_VCN_RETIRE: {
            if ((r.flags & trace_ring::kTraceFlagRetireTimeout) != 0u) {
                ++gpuTimeouts_;
            } else {
                vcnDecode_.add(r.arg0);
                pendingVcnRetireNs_  = r.host_abs_ns;
                pendingVcnRetirePid_ = r.pid;
                hasPendingVcnRetire_ = true;
            }
            pushReplay(ReplayKind::VcnRetire, r.host_abs_ns, r.seqno, r.arg0, r.engine_id, r.pid, r.flags);
            break;
        }
        case RDNA4N_TRACE_EV_GFX_SUBMIT: {
            // Skip kernel-internal GL2 inv / clear submits from user queue-accept latency.
            if ((r.flags & (trace_ring::kTraceFlagGfxGl2Inv | trace_ring::kTraceFlagGfxKernClear)) != 0u) {
                break;
            }
            if (wsOnly_ && !isWs) break;

            // Correlate most recent VCN decode completion -> GFX submit (P010 bind -> submit).
            if (hasPendingVcnRetire_ && r.host_abs_ns >= pendingVcnRetireNs_) {
                const uint64_t gap = r.host_abs_ns - pendingVcnRetireNs_;
                if (gap <= kVcnMatchWindowNs && (isWs || r.pid == pendingVcnRetirePid_ || pendingVcnRetirePid_ == 0u)) {
                    vcnToSubmit_.add(gap);
                    hasPendingVcnRetire_ = false;
                } else if (gap > kVcnMatchWindowNs) {
                    hasPendingVcnRetire_ = false;
                }
            }

            queueAccept_.add(r.arg1);
            if (isWs) wsQueueAccept_.add(r.arg1);

            latestHead_              = LatestHeadTrace{};
            latestHead_.valid        = true;
            latestHead_.isWs         = isWs;
            latestHead_.pid          = r.pid;
            latestHead_.seqno        = r.seqno;
            latestHead_.submitHostNs = r.host_abs_ns;
            latestHead_.acceptNs     = r.arg1;
            pushReplay(ReplayKind::GfxSubmit, r.host_abs_ns, r.seqno, r.arg1, r.engine_id, r.pid, r.flags);
            break;
        }
        case RDNA4N_TRACE_EV_KCQ_SUBMIT: {
            if (wsOnly_ && !isWs) break;
            queueAccept_.add(r.arg1);
            if (isWs) wsQueueAccept_.add(r.arg1);
            break;
        }
        case RDNA4N_TRACE_EV_GFX_RETIRE: {
            if ((r.flags & trace_ring::kTraceFlagRetireTimeout) != 0u) {
                ++gpuTimeouts_;
                pushReplay(ReplayKind::GfxRetire, r.host_abs_ns, r.seqno, r.arg0, r.engine_id, r.pid, r.flags);
                break;
            }
            if (wsOnly_ && !isWs) break;
            gpuComplete_.add(r.arg0);
            if (isWs) wsGpuComplete_.add(r.arg0);
            if (r.arg0 >= activeBudgetNs()) ++gpuOverBudget_;
            if (latestHead_.valid && r.seqno == latestHead_.seqno) {
                latestHead_.hasRetire   = true;
                latestHead_.gpuRetireNs = r.arg0;
            }
            pushReplay(ReplayKind::GfxRetire, r.host_abs_ns, r.seqno, r.arg0, r.engine_id, r.pid, r.flags);
            break;
        }
        case RDNA4N_TRACE_EV_KCQ_RETIRE: {
            if ((r.flags & trace_ring::kTraceFlagRetireTimeout) != 0u) {
                ++gpuTimeouts_;
                pushReplay(ReplayKind::KcqRetire, r.host_abs_ns, r.seqno, r.arg0, r.engine_id, r.pid, r.flags);
                break;
            }
            if (wsOnly_ && !isWs) break;
            gpuComplete_.add(r.arg0);
            if (isWs) wsGpuComplete_.add(r.arg0);
            if (r.arg0 >= activeBudgetNs()) ++gpuOverBudget_;
            pushReplay(ReplayKind::KcqRetire, r.host_abs_ns, r.seqno, r.arg0, r.engine_id, r.pid, r.flags);
            break;
        }
        case RDNA4N_TRACE_EV_SDMA_RETIRE: {
            gpuCopy_.add(r.arg0);
            if (latestHead_.valid && !latestHead_.hasCopy && r.host_abs_ns >= latestHead_.submitHostNs) {
                latestHead_.hasCopy = true;
                latestHead_.copyNs  = r.arg0;
            }
            pushReplay(ReplayKind::SdmaCopy, r.host_abs_ns, r.seqno, r.arg0, r.engine_id, r.pid, r.flags);
            break;
        }
        case RDNA4N_TRACE_EV_OTG_VBLANK: {
            const uint32_t dispIdx = (r.session_id < kMaxDisplays) ? r.session_id : 0u;
            DisplayWindowStats &d = displays_[dispIdx];
            d.seen    = true;
            d.dispIdx = dispIdx;
            d.otg     = r.engine_id;
            if (r.arg0 > 0ull) d.lastPeriodNs = r.arg0;
            ++d.vblCount;
            if ((r.flags & trace_ring::kTraceFlagVblLate) != 0u) ++d.lateVblCount;
            if ((r.flags & trace_ring::kTraceFlagVblSwFallback) != 0u) ++d.swVblCount;
            pushReplay(ReplayKind::OtgVbl, r.host_abs_ns, r.seqno, r.arg1, dispIdx, 0u, r.flags);
            break;
        }
        case RDNA4N_TRACE_EV_OTG_FLIP: {
            const uint32_t dispIdx = (r.engine_id < kMaxDisplays) ? r.engine_id : 0u;
            DisplayWindowStats &d = displays_[dispIdx];
            d.seen    = true;
            d.dispIdx = dispIdx;
            d.otg     = r.session_id;
            if ((r.flags & trace_ring::kTraceFlagFlipZeroCopy) != 0u) {
                ++d.zeroCopyFlips;
                zeroCopyFlip_.add(r.arg1);
            } else if ((r.flags & trace_ring::kTraceFlagFlipCopied) != 0u) {
                ++d.copyFlips;
                gpuCopy_.add(r.arg1);
            } else if ((r.flags & trace_ring::kTraceFlagFlipHeldBusy) != 0u) {
                ++d.heldBusyFlips;
                ++staleHeldFlips_;
            } else {
                ++d.otherFlips;
            }
            if ((r.flags & trace_ring::kTraceFlagFlipPageon) != 0u) ++d.pageonFlips;
            if ((r.flags & trace_ring::kTraceFlagFlipDcc) != 0u)    ++d.dccFlips;

            if (latestHead_.valid && !latestHead_.hasFlip &&
                ((r.flags & (trace_ring::kTraceFlagFlipZeroCopy | trace_ring::kTraceFlagFlipCopied)) != 0u) &&
                r.host_abs_ns >= latestHead_.submitHostNs) {
                latestHead_.hasFlip     = true;
                latestHead_.flipDeltaNs = r.host_abs_ns - latestHead_.submitHostNs;
            }
            pushReplay(ReplayKind::OtgFlip, r.host_abs_ns, r.seqno, r.arg1, dispIdx, 0u, r.flags);
            break;
        }
        default:
            break;
        }
    }

    WindowSummary summarizeWindow(double windowSec) const {
        WindowSummary s {};
        s.windowSec        = (windowSec > 0.001) ? windowSec : 1.0;
        s.budgetNs         = activeBudgetNs();
        s.vcnToSubmit      = vcnToSubmit_.summarize();
        s.vcnDecode        = vcnDecode_.summarize();
        s.queueAccept      = queueAccept_.summarize();
        s.wsQueueAccept    = wsQueueAccept_.summarize();
        s.gpuComplete      = gpuComplete_.summarize();
        s.wsGpuComplete    = wsGpuComplete_.summarize();
        s.gpuCopy          = gpuCopy_.summarize();
        s.zeroCopyFlip     = zeroCopyFlip_.summarize();
        s.gpuOverBudget    = gpuOverBudget_;
        s.gpuTimeouts      = gpuTimeouts_;
        s.staleHeldFlips   = staleHeldFlips_;
        s.droppedDelta     = (lastDropped_ >= windowBaseDrop_) ? (lastDropped_ - windowBaseDrop_) : 0ull;
        s.recordsProcessed = recordsProcessed_;
        s.latestHead       = latestHead_;
        for (uint32_t i = 0u; i < kMaxDisplays; ++i) {
            s.displays[i] = displays_[i];
        }
        return s;
    }

    uint32_t copyReplay(ReplayEntry *out, uint32_t maxOut) const {
        if (!out || maxOut == 0u || replayCount_ == 0u) return 0u;
        const uint32_t avail = (replayCount_ < kMaxReplayEntries) ? replayCount_ : kMaxReplayEntries;
        const uint32_t take  = (avail < maxOut) ? avail : maxOut;
        const uint32_t start = (replayWrite_ + kMaxReplayEntries - take) % kMaxReplayEntries;
        for (uint32_t i = 0u; i < take; ++i) {
            out[i] = replay_[(start + i) % kMaxReplayEntries];
        }
        return take;
    }

private:
    void pushReplay(ReplayKind kind, uint64_t hostNs, uint64_t seqno, uint64_t durationNs,
                    uint32_t engineId, uint32_t pid, uint32_t flags) {
        replay_[replayWrite_] = ReplayEntry { kind, hostNs, seqno, durationNs, engineId, pid, flags };
        replayWrite_ = (replayWrite_ + 1u) % kMaxReplayEntries;
        if (replayCount_ < kMaxReplayEntries) ++replayCount_;
    }

    uint64_t           overrideBudgetNs_     { 0ull };
    bool               wsOnly_               { false };
    StageAccumulator   vcnToSubmit_          {};
    StageAccumulator   vcnDecode_            {};
    StageAccumulator   queueAccept_          {};
    StageAccumulator   wsQueueAccept_        {};
    StageAccumulator   gpuComplete_          {};
    StageAccumulator   wsGpuComplete_        {};
    StageAccumulator   gpuCopy_              {};
    StageAccumulator   zeroCopyFlip_         {};
    DisplayWindowStats displays_[kMaxDisplays] {};
    uint64_t           gpuOverBudget_        { 0ull };
    uint64_t           gpuTimeouts_          { 0ull };
    uint64_t           staleHeldFlips_       { 0ull };
    uint64_t           recordsProcessed_     { 0ull };
    uint64_t           windowBaseDrop_       { 0ull };
    uint64_t           lastDropped_          { 0ull };
    bool               hasPendingVcnRetire_  { false };
    uint64_t           pendingVcnRetireNs_   { 0ull };
    uint32_t           pendingVcnRetirePid_  { 0u };
    LatestHeadTrace    latestHead_           {};
    ReplayEntry        replay_[kMaxReplayEntries] {};
    uint32_t           replayWrite_          { 0u };
    uint32_t           replayCount_          { 0u };
};

} // namespace amdgpu::framepath
