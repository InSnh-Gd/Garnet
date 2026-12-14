// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#pragma once

#include <stdint.h>

namespace rdna4scan {

// IOKit return codes mirrored for pure host/kernel policy functions.
constexpr uint32_t kOk = 0u;
constexpr uint32_t kNoResources = 0xE00002BEu;
constexpr uint32_t kNoDevice = 0xE00002C0u;
constexpr uint32_t kBadArg = 0xE00002C2u;
constexpr uint32_t kUnsupported = 0xE00002C7u;
constexpr uint32_t kBusy = 0xE00002D5u;
constexpr uint32_t kNotReady = 0xE00002D8u;
constexpr uint32_t kNotPermitted = 0xE00002E2u;
constexpr uint32_t kNotFound = 0xE00002F0u;

// Scanout slot, alignment, watchdog, and hardware counter limits.
constexpr uint32_t kMaxSlots = 3u;
constexpr uint32_t kNoSlot = 0xFFFFFFFFu;
constexpr uint64_t kBufAlign = 65536ULL;
constexpr uint64_t kIdleNs = 5000000000ULL;
constexpr uint32_t kStormLimit = 1000u;
constexpr uint64_t kStormWindowNs = 1000000000ULL;
constexpr uint32_t kFcMask = 0x00FFFFFFu;
constexpr uint32_t kFmtArgb8888 = 8u;
constexpr uint32_t kFmtArgb2101010 = 10u;
constexpr uint32_t kMaxDim = 8192u;
constexpr uint32_t kMaxPitchPx = 16384u;

constexpr uint32_t kRestorePolls = 200u;
constexpr uint32_t kRestoreAttempts = 2u;

// Strict lock acquisition rank ordering: client lock precedes scanout lock.
constexpr uint32_t kRankCliLock = 1u;
constexpr uint32_t kRankScanLock = 2u;

enum GeomWhy : uint32_t {
    kGeomOk = 0u,
    kGeomDims = 1u,
    kGeomFormat = 2u,
    kGeomTiling = 3u,
    kGeomDcc = 4u,
    kGeomPitch = 5u,
};

enum RestoreAct : uint32_t {
    kActProgram = 1u,
    kActPoll = 2u,
    kActDone = 3u,
};

struct Fb {
    uint64_t lo;
    uint64_t hi;
    uint64_t consoleMc;
    uint64_t consoleBytes;
};

struct BoRef {
    bool vis;
    uint64_t mc;
    uint64_t size;
    bool dcc;

    constexpr BoRef(bool isVisible, uint64_t mcAddr, uint64_t byteSize, bool isCompressed)
        : vis(isVisible), mc(mcAddr), size(byteSize), dcc(isCompressed) {}
};

struct FcExt {
    uint64_t v;
    bool init;
};

struct Slot {
    bool used;
    uint64_t mc;
    uint64_t bytes;
    uint64_t latchedFrame;
    uint32_t presents;
    uint32_t latches;
};

struct Table {
    Slot s[kMaxSlots];
    uint64_t consoleMc;
    uint64_t consoleBytes;
    bool pendActive;
    uint32_t pendSlot;
    uint64_t pendMc;
    uint64_t pendId;
    uint64_t pendTarget;
    uint32_t front;
    uint64_t presents;
    uint64_t latched;
    uint64_t replaced;
    uint64_t repeats;
    uint64_t firstLatchFrame;
    uint64_t lastLatchFrame;
};

struct RestoreSm {
    uint32_t attempts;
    uint32_t polls;
    uint64_t consoleMc;
    bool verified;
};

struct UnpinPlan {
    uint8_t dropMask;
    bool fullRelease;
};

struct Storm {
    uint64_t winStart;
    uint32_t n;
    bool tripped;
};

struct StatusReport {
    uint32_t acquired;
    uint32_t flags;
};

constexpr bool acquire_transition_busy(bool leaseHeld, bool displayTransition) {
    return !leaseHeld || displayTransition;
}

// Compute LIT/GEOM_OK query flags; suppress both while the primary display is
// DPMS-blanked (OTG timing stays running across DPMS sleep, so hardware OTG_MASTER_EN
// alone would mislead clients into re-acquiring scanout against a blanked link).
constexpr uint32_t query_lit_flags(bool pipeLit,
                                   bool dpmsBlanked,
                                   bool geomOk,
                                   uint32_t flagLit,
                                   uint32_t flagGeomOk) {
    if (!pipeLit || dpmsBlanked) return 0u;
    return flagLit | (geomOk ? flagGeomOk : 0u);
}

// Compute userspace-visible scanStatus acquired/flags state.
// A clean mode-change restore reports MODE_CHANGE (without RESTORING) both while
// in flight and once verified, so clients rebind instead of failing closed;
// storms, fault-queued restores, and non-mode-change restores stay fail-closed.
constexpr StatusReport status_report_state(bool acquired,
                                           bool restoring,
                                           bool modeChangeRestoring,
                                           bool modeChangeRelease,
                                           bool stormTripped,
                                           bool wantRestore,
                                           uint32_t flagRestoring,
                                           uint32_t flagStorm,
                                           uint32_t flagWantRestore,
                                           uint32_t flagModeChange) {
    if (restoring && modeChangeRestoring && !stormTripped && !wantRestore) {
        return StatusReport{ 0u, flagModeChange };
    }
    uint32_t flags = 0u;
    if (restoring) flags |= flagRestoring;
    if (stormTripped) flags |= flagStorm;
    if (wantRestore) flags |= flagWantRestore;
    if (!acquired && modeChangeRelease) flags |= flagModeChange;
    return StatusReport{ acquired ? 1u : 0u, flags };
}

constexpr bool lock_order_ok(uint32_t heldRank, uint32_t nextRank) {
    return nextRank > heldRank;
}

// Resolve primary HUBP index feeding `otg` from ODM<otg>_OPTC_DATA_SOURCE_SELECT.
// Returns `otg` (1:1 fallback) when register is unprogrammed (0) or unreadable (0xFFFFFFFF);
// returns 0xFFFFFFFFu when explicitly disconnected (0xF) or out of range.
constexpr uint32_t resolve_hubp_from_optc_src_sel(uint32_t otg, uint32_t srcSel, uint32_t numPipes = 4u) {
    if (otg >= numPipes) return 0xFFFFFFFFu;
    if (srcSel == 0u || srcSel == 0xFFFFFFFFu) return otg;
    const uint32_t seg0 = (srcSel >> 16) & 0x0Fu;
    if (seg0 == 0x0Fu || seg0 >= numPipes) return 0xFFFFFFFFu;
    return seg0;
}

// Resolve all unique HUBP/CNVC pipe indices feeding `otg` (1:1, cross-mapped, or ODM combine).
inline uint32_t resolve_hubps_from_optc_src_sel(uint32_t otg, uint32_t srcSel,
                                                uint32_t pipesOut[4], uint32_t numPipes = 4u) {
    if (!pipesOut || otg >= numPipes || numPipes > 4u) return 0u;
    if (srcSel == 0u || srcSel == 0xFFFFFFFFu) {
        pipesOut[0] = otg;
        return 1u;
    }
    const uint32_t segCountMinus1 = srcSel & 3u;
    uint32_t count = 0u;
    for (uint32_t s = 0u; s <= segCountMinus1; ++s) {
        const uint32_t p = (srcSel >> (16u + s * 4u)) & 0x0Fu;
        if (p == 0x0Fu || p >= numPipes) continue;
        bool seen = false;
        for (uint32_t k = 0u; k < count; ++k) {
            if (pipesOut[k] == p) {
                seen = true;
                break;
            }
        }
        if (!seen && count < 4u) pipesOut[count++] = p;
    }
    return count;
}

// Require HUBP_DCSURF_SURFACE_CONFIG and CNVC_CFG0_CNVC_SURFACE_PIXEL_FORMAT to agree.
// Returns 0 (fail-closed) when either register is unreadable, zero, or mismatched.
constexpr uint32_t resolve_pipe_plane_format(uint32_t hubpSurfCfg, uint32_t cnvcPixFmt) {
    if (hubpSurfCfg == 0xFFFFFFFFu || cnvcPixFmt == 0xFFFFFFFFu) return 0u;
    const uint32_t hubpFmt = hubpSurfCfg & 0x7Fu;
    const uint32_t cnvcFmt = cnvcPixFmt & 0x17Fu;
    if (hubpFmt == 0u) return 0u;
    if (hubpFmt == cnvcFmt) return hubpFmt;
    // DCN 4.01 ABGR16161616F programs HUBP=24 (64-bit FP16 + HUBPRET R/B crossbar)
    // paired with CNVC=25 (ABGR16161616F).
    if (hubpFmt == 24u && cnvcFmt == 25u) return 25u;
    return 0u;
}

// Require every active pipe feeding an OTG (including ODM combine partners) to agree on
// HUBP/CNVC pixel format; returns 0 (fail-closed) on any mismatch.
inline uint32_t resolve_otg_plane_format(const uint32_t *hubpSurfCfgs,
                                         const uint32_t *cnvcPixFmts,
                                         uint32_t pipeCount) {
    if (!hubpSurfCfgs || !cnvcPixFmts || pipeCount == 0u || pipeCount > 4u) return 0u;
    const uint32_t fmt0 = resolve_pipe_plane_format(hubpSurfCfgs[0], cnvcPixFmts[0]);
    if (fmt0 == 0u) return 0u;
    for (uint32_t i = 1u; i < pipeCount; ++i) {
        if (resolve_pipe_plane_format(hubpSurfCfgs[i], cnvcPixFmts[i]) != fmt0) return 0u;
    }
    return fmt0;
}

// Enforce scanout session ownership whenever caller supplies a non-zero sessionId.
// sessionId == 0u is reserved for internal kernel paths and legacy unwired callers.
constexpr bool scan_session_authorized(uint32_t ownerSessionId, uint32_t callerSessionId) {
    return (callerSessionId == 0u) || (ownerSessionId == 0u) || (callerSessionId == ownerSessionId);
}

constexpr bool idle_expired(uint64_t curNs, uint64_t lastTouchNs) {
    return (curNs >= lastTouchNs) && ((curNs - lastTouchNs) >= kIdleNs);
}

constexpr bool fmt_supported(uint32_t pixFmt) {
    return (pixFmt == kFmtArgb8888) || (pixFmt == kFmtArgb2101010);
}

constexpr bool accel_exempt(uint32_t verbId, uint64_t verbArg) {
    if (verbArg != 0ULL) {
        return false;
    }
    return (verbId == 74u) || (verbId == 76u) || (verbId == 77u);
}

constexpr uint64_t refresh_mhz(uint64_t pixelClkHz, uint32_t hTotalPx, uint32_t vTotalPx) {
    if (pixelClkHz == 0ULL || hTotalPx == 0u || vTotalPx == 0u) {
        return 0ULL;
    }
    const uint64_t pixelsPerFrame = static_cast<uint64_t>(hTotalPx) * static_cast<uint64_t>(vTotalPx);
    return (pixelClkHz * 1000ULL) / pixelsPerFrame;
}

constexpr uint32_t geom_check(uint32_t widthPx,
                              uint32_t heightPx,
                              uint32_t pitchPixels,
                              uint32_t pixFmt,
                              uint32_t tilingMode,
                              bool compressed) {
    if (widthPx == 0u || heightPx == 0u || widthPx > kMaxDim || heightPx > kMaxDim) {
        return kGeomDims;
    }
    if (pitchPixels < widthPx || pitchPixels > kMaxPitchPx) {
        return kGeomPitch;
    }
    if (!fmt_supported(pixFmt)) {
        return kGeomFormat;
    }
    if (tilingMode != 0u) {
        return kGeomTiling;
    }
    if (compressed) {
        return kGeomDcc;
    }
    return kGeomOk;
}

constexpr bool geom_matches_acquired(uint32_t widthPx,
                                     uint32_t heightPx,
                                     uint32_t pitchPixels,
                                     uint32_t pixFmt,
                                     uint32_t tilingMode,
                                     bool compressed,
                                     uint32_t expectW,
                                     uint32_t expectH,
                                     uint32_t expectPitch,
                                     uint32_t expectFmt) {
    if (geom_check(widthPx, heightPx, pitchPixels, pixFmt, tilingMode, compressed) != kGeomOk) {
        return false;
    }
    return (widthPx == expectW) && (heightPx == expectH) &&
           (pitchPixels == expectPitch) && (pixFmt == expectFmt);
}

// True when an active secondary display has identical width and height to Display 0,
// preventing userspace from distinguishing Display 0 vs Display 1 IOSurfaces by geometry.
constexpr bool dual_same_geom(uint32_t priW,
                              uint32_t priH,
                              bool secActive,
                              uint32_t secW,
                              uint32_t secH) {
    return secActive && priW != 0u && priH != 0u &&
           secW == priW && secH == priH;
}

constexpr bool restore_exact(uint32_t vmidVal, bool tmzEnabled, uint32_t flipMode, uint32_t vpOrigin) {
    return (vmidVal == 0u) && !tmzEnabled && (flipMode == 0u) && (vpOrigin == 0u);
}

inline bool ranges_overlap(uint64_t baseA, uint64_t lenA, uint64_t baseB, uint64_t lenB) {
    return (baseA < (baseB + lenB)) && (baseB < (baseA + lenA));
}

inline uint32_t reg_bounds(const BoRef &buf,
                           uint64_t byteOff,
                           uint32_t strideBytes,
                           uint32_t heightPx,
                           uint32_t expectStrideBytes,
                           uint32_t expectHeightPx,
                           const Fb &window,
                           uint64_t *mcOut,
                           uint64_t *lenOut) {
    if (!buf.vis) {
        return kBadArg;
    }
    if (buf.dcc) {
        return kUnsupported;
    }
    if (heightPx == 0u || strideBytes == 0u || (strideBytes & 3u) != 0u) {
        return kBadArg;
    }
    if (strideBytes != expectStrideBytes || heightPx != expectHeightPx) {
        return kBadArg;
    }

    const uint64_t surfBytes = static_cast<uint64_t>(strideBytes) * static_cast<uint64_t>(heightPx);
    if (byteOff > buf.size || surfBytes > (buf.size - byteOff)) {
        return kBadArg;
    }
    if (buf.mc > (~0ULL - byteOff)) {
        return kBadArg;
    }

    const uint64_t startMc = buf.mc + byteOff;
    if ((startMc & (kBufAlign - 1ULL)) != 0ULL) {
        return kBadArg;
    }
    if (startMc > (~0ULL - surfBytes)) {
        return kBadArg;
    }
    const uint64_t endMc = startMc + surfBytes;

    if (window.hi == 0ULL || startMc < window.lo || endMc > window.hi) {
        return kBadArg;
    }
    // Keep high 32-bit address word identical to the console plane across flips.
    const uint64_t consoleHi = window.consoleMc >> 32;
    if ((startMc >> 32) != consoleHi || ((endMc - 1ULL) >> 32) != consoleHi) {
        return kBadArg;
    }
    if (window.consoleBytes != 0ULL && ranges_overlap(startMc, surfBytes, window.consoleMc, window.consoleBytes)) {
        return kBadArg;
    }

    *mcOut = startMc;
    *lenOut = surfBytes;
    return kOk;
}

inline uint64_t fc_extend(FcExt &ext, uint32_t hwCounter) {
    const uint32_t masked = hwCounter & kFcMask;
    if (!ext.init) {
        ext.v = masked;
        ext.init = true;
        return ext.v;
    }
    const uint32_t prevLow = static_cast<uint32_t>(ext.v & kFcMask);
    const uint32_t delta = (masked - prevLow) & kFcMask;
    const uint32_t halfWrap = (kFcMask + 1u) >> 1;
    if (delta >= halfWrap) {
        return ext.v;
    }
    ext.v += delta;
    return ext.v;
}

inline void table_init(Table &tbl, uint64_t consoleMcAddr, uint64_t consoleLenBytes) {
    for (uint32_t idx = 0u; idx < kMaxSlots; ++idx) {
        tbl.s[idx] = Slot{ false, 0ULL, 0ULL, 0ULL, 0u, 0u };
    }
    tbl.consoleMc = consoleMcAddr;
    tbl.consoleBytes = consoleLenBytes;
    tbl.pendActive = false;
    tbl.pendSlot = kNoSlot;
    tbl.pendMc = 0ULL;
    tbl.pendId = 0ULL;
    tbl.pendTarget = 0ULL;
    tbl.front = kNoSlot;
    tbl.presents = 0ULL;
    tbl.latched = 0ULL;
    tbl.replaced = 0ULL;
    tbl.repeats = 0ULL;
    tbl.firstLatchFrame = 0ULL;
    tbl.lastLatchFrame = 0ULL;
}

inline uint32_t slot_register(Table &tbl, uint64_t mcAddr, uint64_t byteLen, uint32_t *slotIdxOut) {
    if (mcAddr == 0ULL || byteLen == 0ULL) {
        return kBadArg;
    }
    const uint64_t guardConsoleLen = (tbl.consoleBytes != 0ULL) ? tbl.consoleBytes : 1ULL;
    if (ranges_overlap(mcAddr, byteLen, tbl.consoleMc, guardConsoleLen)) {
        return kBadArg;
    }

    uint32_t firstFree = kNoSlot;
    for (uint32_t idx = 0u; idx < kMaxSlots; ++idx) {
        if (!tbl.s[idx].used) {
            if (firstFree == kNoSlot) {
                firstFree = idx;
            }
            continue;
        }
        if (ranges_overlap(mcAddr, byteLen, tbl.s[idx].mc, tbl.s[idx].bytes)) {
            return kBadArg;
        }
    }

    if (firstFree == kNoSlot) {
        return kNoResources;
    }
    tbl.s[firstFree] = Slot{ true, mcAddr, byteLen, 0ULL, 0u, 0u };
    *slotIdxOut = firstFree;
    return kOk;
}

constexpr bool slot_reusable(const Table &tbl, uint32_t slotIdx, uint64_t earliestMc, bool earliestOk) {
    if (slotIdx >= kMaxSlots) {
        return false;
    }
    if (!tbl.s[slotIdx].used) {
        return true;
    }
    if (!earliestOk) {
        return false;
    }
    const bool isEarliest = (earliestMc == tbl.s[slotIdx].mc);
    const bool isFront = (tbl.front == slotIdx);
    const bool isPending = tbl.pendActive && (tbl.pendSlot == slotIdx);
    return !isEarliest && !isFront && !isPending;
}

constexpr bool present_target_reusable(const Table &tbl,
                                       uint32_t slotIdx,
                                       uint64_t primaryMc,
                                       uint64_t earliestMc,
                                       bool primaryOk,
                                       bool earliestOk) {
    if (!primaryOk || primaryMc == 0ULL || slotIdx >= kMaxSlots || !tbl.s[slotIdx].used) {
        return false;
    }
    if (primaryMc == tbl.s[slotIdx].mc) {
        return false;
    }
    return slot_reusable(tbl, slotIdx, earliestMc, earliestOk);
}

inline bool slot_unregister(Table &tbl, uint32_t slotIdx, uint64_t earliestMc, bool earliestOk) {
    if (slotIdx >= kMaxSlots || !tbl.s[slotIdx].used) {
        return true;
    }
    if (!slot_reusable(tbl, slotIdx, earliestMc, earliestOk)) {
        return false;
    }
    if (tbl.front == slotIdx) {
        tbl.front = kNoSlot;
    }
    tbl.s[slotIdx] = Slot{ false, 0ULL, 0ULL, 0ULL, 0u, 0u };
    return true;
}

inline bool flip_target_ok(const Table &tbl, uint64_t mcAddr) {
    if (mcAddr == 0ULL) {
        return false;
    }
    if (mcAddr == tbl.consoleMc) {
        return true;
    }
    for (uint32_t idx = 0u; idx < kMaxSlots; ++idx) {
        if (tbl.s[idx].used && tbl.s[idx].mc == mcAddr) {
            return true;
        }
    }
    return false;
}

inline uint64_t present_begin(Table &tbl, uint32_t slotIdx, uint64_t presentId, uint64_t targetFrame) {
    if (slotIdx >= kMaxSlots || !tbl.s[slotIdx].used) {
        return 0ULL;
    }
    if (tbl.pendActive) {
        tbl.replaced += 1ULL;
    }
    const uint64_t mcAddr = tbl.s[slotIdx].mc;
    tbl.pendActive = true;
    tbl.pendSlot = slotIdx;
    tbl.pendMc = mcAddr;
    tbl.pendId = presentId;
    tbl.pendTarget = targetFrame;
    tbl.s[slotIdx].presents += 1u;
    tbl.presents += 1ULL;
    return mcAddr;
}

inline bool latch_observe(Table &tbl, bool hwFlipPending, uint64_t curFrame) {
    if (!tbl.pendActive || hwFlipPending) {
        return false;
    }
    Slot &entry = tbl.s[tbl.pendSlot];
    entry.latchedFrame = curFrame;
    entry.latches += 1u;
    if (tbl.latched == 0ULL) {
        tbl.firstLatchFrame = curFrame;
    }
    tbl.lastLatchFrame = curFrame;
    tbl.latched += 1ULL;
    tbl.front = tbl.pendSlot;
    tbl.pendActive = false;
    return true;
}

inline void note_vupdate_no_latch(Table &tbl) {
    if (tbl.front != kNoSlot) {
        tbl.repeats += 1ULL;
    }
}

constexpr bool restore_verified(uint64_t primaryMc, uint64_t earliestMc, bool hwPending, uint64_t consoleMcAddr) {
    return (consoleMcAddr != 0ULL) && (primaryMc == consoleMcAddr) &&
           (earliestMc == consoleMcAddr) && !hwPending;
}

inline void restore_begin(RestoreSm &sm, uint64_t consoleMcAddr) {
    sm.attempts = 0u;
    sm.polls = 0u;
    sm.consoleMc = consoleMcAddr;
    sm.verified = false;
}

inline RestoreAct restore_next(RestoreSm &sm,
                               bool hasObservation,
                               uint64_t primaryMc,
                               uint64_t earliestMc,
                               bool hwPending) {
    if (sm.attempts == 0u) {
        sm.attempts = 1u;
        sm.polls = 0u;
        return kActProgram;
    }
    if (hasObservation && restore_verified(primaryMc, earliestMc, hwPending, sm.consoleMc)) {
        sm.verified = true;
        return kActDone;
    }
    sm.polls += 1u;
    if (sm.polls < kRestorePolls) {
        return kActPoll;
    }
    if (sm.attempts < kRestoreAttempts) {
        sm.attempts += 1u;
        sm.polls = 0u;
        return kActProgram;
    }
    return kActDone;
}

inline UnpinPlan unpin_plan(const Table &tbl,
                            uint8_t pinMask,
                            bool forceFull,
                            uint64_t earliestMc,
                            bool earliestOk) {
    if (forceFull) {
        return UnpinPlan{ 0u, true };
    }
    uint8_t droppable = 0u;
    for (uint32_t idx = 0u; idx < kMaxSlots; ++idx) {
        if ((pinMask & static_cast<uint8_t>(1u << idx)) == 0u) {
            continue;
        }
        if (!slot_reusable(tbl, idx, earliestMc, earliestOk)) {
            return UnpinPlan{ 0u, true };
        }
        droppable = static_cast<uint8_t>(droppable | (1u << idx));
    }
    return UnpinPlan{ droppable, false };
}

inline bool storm_note(Storm &guard, uint64_t curNs) {
    const bool newWindow = (guard.n == 0u) || (curNs < guard.winStart) ||
                           ((curNs - guard.winStart) >= kStormWindowNs);
    if (newWindow) {
        guard.winStart = curNs;
        guard.n = 0u;
    }
    if (guard.n < 0xFFFFFFFFu) {
        guard.n += 1u;
    }
    if (!guard.tripped && guard.n > kStormLimit) {
        guard.tripped = true;
        return true;
    }
    return false;
}

} // namespace rdna4scan
