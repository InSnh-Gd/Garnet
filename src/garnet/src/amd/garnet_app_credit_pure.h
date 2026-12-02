// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_app_credit_pure.h: Pure G5 WindowServer-priority application credit
// scheduler — bounds app submissions in flight ahead of WindowServer, reserves
// a quarter of the GFX ring for WindowServer, and preserves FIFO fairness.

#pragma once

#include <stdint.h>

#include "garnet_multisession_pure.h"

namespace rdna4native { namespace g5 {

using g2::kMaxSessions;

constexpr uint32_t kStatPage       = 9u;
constexpr uint32_t kReserveDw      = 1024u;           // 1/4 of 4096-dword GFX ring
constexpr uint64_t kWsWindowNs     = 100000000ull;    // 100 ms WindowServer activity window
constexpr uint64_t kRecoverBoundNs = 6000000000ull;   // 6 s post-stall recovery bound
constexpr uint64_t kG5WaitBoundNs  = 8000000000ull;   // 8 s hard wait bound
constexpr uint64_t kSinceStaleNs   = kG5WaitBoundNs + 1000000000ull; // 9 s self-healing stale bound

enum Verdict : uint32_t {
    kAdmit = 0u,
    kWait  = 1u,
};

enum WaitStep : uint32_t {
    kKeepWaiting = 0u,
    kStallNow    = 1u,
    kGiveUp      = 2u,
};

constexpr uint32_t latch_value(bool present, uint32_t val) {
    return (present && val == 1u) ? g2::kLatchOn : g2::kLatchOff;
}

constexpr bool on_effective(bool g5On, bool multiOn) {
    return g5On && multiOn;
}

constexpr uint32_t credit_value(bool present, uint32_t val) {
    return (present && val >= 1u && val <= 4u) ? val : 1u;
}

constexpr bool args_ok(bool g5On, uint32_t action, uint64_t page) {
    return g5On && action == g2::kActSessStat && page == kStatPage;
}

constexpr bool ws_active(bool wsOpen, uint64_t lastWsNs, uint64_t nowNs, uint64_t windowNs = kWsWindowNs) {
    if (!wsOpen || lastWsNs == 0ull || nowNs < lastWsNs) return false;
    return (nowNs - lastWsNs) < windowNs;
}

inline uint32_t app_in_flight(const g2::OwnerLog &log, uint64_t retired, uint64_t emitted,
                              uint32_t wsSessId, uint32_t cap) {
    if (cap == 0u || retired >= emitted) return 0u;
    const uint64_t depth = emitted - retired;
    if (depth > g2::kOwnerN) return cap; // Fail closed when owner log wrapped
    uint32_t count = 0u;
    for (uint64_t seq = retired + 1ull; seq <= emitted; ++seq) {
        const g2::OwnerEnt &e = log.e[seq % g2::kOwnerN];
        if (e.seq != seq) {
            if (++count >= cap) return cap;
            continue;
        }
        if (e.slot == g2::kOwnerKernel) continue;
        if (wsSessId != 0u && e.sessId == wsSessId) continue;
        if (++count >= cap) return cap;
    }
    return count;
}

inline uint32_t ws_outstanding(const g2::OwnerLog &log, uint64_t retired, uint64_t emitted,
                               uint32_t wsSessId) {
    if (wsSessId == 0u || retired >= emitted) return 0u;
    const uint64_t depth = emitted - retired;
    if (depth > g2::kOwnerN) return g2::kOwnerN;
    uint32_t count = 0u;
    for (uint64_t seq = retired + 1ull; seq <= emitted; ++seq) {
        const g2::OwnerEnt &e = log.e[seq % g2::kOwnerN];
        if (e.seq == seq && e.slot != g2::kOwnerKernel && e.sessId == wsSessId) {
            ++count;
        }
    }
    return count;
}

inline void since_mark(uint64_t since[kMaxSessions], uint32_t slot, uint64_t nowNs) {
    if (slot < kMaxSessions && since[slot] == 0ull) since[slot] = nowNs;
}

inline void since_clear(uint64_t since[kMaxSessions], uint32_t slot) {
    if (slot < kMaxSessions) since[slot] = 0ull;
}

inline bool older_waiter(const uint64_t since[kMaxSessions], uint32_t mySlot,
                         uint64_t nowNs, uint64_t staleNs = kSinceStaleNs) {
    const uint64_t mySince = (mySlot < kMaxSessions) ? since[mySlot] : 0ull;
    const bool myValid = mySince != 0ull && mySince <= nowNs && (nowNs - mySince) <= staleNs;
    for (uint32_t i = 0u; i < kMaxSessions; ++i) {
        if (i == mySlot) continue;
        const uint64_t s = since[i];
        if (s == 0ull || s > nowNs || (nowNs - s) > staleNs) continue;
        if (!myValid) return true;
        if (s < mySince || (s == mySince && i < mySlot)) return true;
    }
    return false;
}

constexpr uint32_t admit(bool on, bool isWs, bool isWsActive, uint32_t K,
                         uint32_t inFlight, uint32_t freeDw, uint32_t needDw,
                         uint32_t reserveDw, bool hasOlderWaiter) {
    if (!on || isWs) return kAdmit;
    if (needDw == 0u || reserveDw > 0xFFFFu || needDw > (0xFFFFu - reserveDw)) return kWait;
    if (!s1c::ring_has_space(freeDw, needDw + reserveDw)) return kWait;
    if (isWsActive && inFlight >= K) return kWait;
    if (hasOlderWaiter) return kWait;
    return kAdmit;
}

struct AdmitIn {
    bool            on;
    bool            isWs;
    bool            wsOpen;
    uint64_t        lastWsNs;
    uint64_t        nowNs;
    uint32_t        K;
    uint64_t        retired;
    uint64_t        emitted;
    uint32_t        wsSessId;
    uint32_t        freeDw;
    uint32_t        needDw;
    const uint64_t *since;
    uint32_t        slot;
};

inline uint32_t admission(const g2::OwnerLog &log, const AdmitIn &in) {
    if (!in.on || in.isWs) return kAdmit;
    const bool active = ws_active(in.wsOpen, in.lastWsNs, in.nowNs);
    const uint32_t inUse = active ? app_in_flight(log, in.retired, in.emitted, in.wsSessId, in.K) : 0u;
    const bool older = (in.since != nullptr) ? older_waiter(in.since, in.slot, in.nowNs) : false;
    return admit(in.on, in.isWs, active, in.K, inUse, in.freeDw, in.needDw, kReserveDw, older);
}

constexpr uint32_t wait_step(uint64_t elapsedNs, bool stallRan) {
    if (elapsedNs >= kG5WaitBoundNs) return kGiveUp;
    if (!stallRan && elapsedNs >= s1c::kWaitCapNs) return kStallNow;
    return kKeepWaiting;
}

struct Stat {
    uint64_t admitted;
    uint64_t delayed;
    uint64_t delayNsTotal;
    uint64_t delayNsMax;
    uint64_t timeouts;
};

inline void stat_admit(Stat &s, uint64_t delayNs) {
    ++s.admitted;
    if (delayNs > 0ull) {
        ++s.delayed;
        s.delayNsTotal += delayNs;
        if (delayNs > s.delayNsMax) s.delayNsMax = delayNs;
    }
}

inline void stat_timeout(Stat &s) {
    ++s.timeouts;
}

constexpr uint64_t stat_flags(bool wsActiveFlag, bool wsOpenFlag) {
    return 1ull | (wsActiveFlag ? 2ull : 0ull) | (wsOpenFlag ? 4ull : 0ull);
}

struct StatView {
    bool     wsActive;
    bool     wsOpen;
    uint32_t K;
    uint32_t appInFlight;
    uint32_t wsOutstanding;
    Stat     st;
    uint64_t sinceWsMs;
};

inline void stat_out(const StatView &v, uint64_t o[g2::kOutN]) {
    o[0]  = g2::kStatOk;
    o[1]  = kStatPage;
    o[2]  = stat_flags(v.wsActive, v.wsOpen);
    o[3]  = v.K;
    o[4]  = v.appInFlight;
    o[5]  = v.wsOutstanding;
    o[6]  = v.st.delayed;
    o[7]  = v.st.delayNsTotal / 1000000ull;
    o[8]  = v.st.delayNsMax / 1000000ull;
    o[9]  = v.st.timeouts;
    o[10] = v.st.admitted;
    o[11] = v.sinceWsMs;
    o[12] = kReserveDw;
}

} } // namespace rdna4native::g5
