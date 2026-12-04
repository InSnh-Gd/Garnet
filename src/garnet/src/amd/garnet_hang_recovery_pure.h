// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_hang_recovery_pure.h: Pure G1 hang-injection test harness and
// bounded MES queue recovery state machine.

#pragma once

#include <stdint.h>

#include "garnet_latch_pure.h"

namespace rdna4native { namespace g1 {

using rdna4latch::kLatchUnset;
using rdna4latch::kLatchOff;
using rdna4latch::kLatchOn;

// Action 104 is the unified hangstat/trigger verb (garnettest GARNET_ACT_G1_HANG);
// actions 112..114 stay disjoint from 100 (app allowlist) and 106..111 / 115..116.
constexpr uint32_t kActHangDiag    = 104u;
constexpr uint32_t kActHangTest    = 112u;
constexpr uint32_t kActHangRecover = 113u;
constexpr uint32_t kActHangStat    = 114u;
constexpr uint32_t kOutN           = 13u;
constexpr uint32_t kMaxAttempts    = 8u;
constexpr uint32_t kMesTimeoutRc   = 0xe00002d6u;

constexpr uint64_t kHangConfirmNs  = 2000000000ull;
constexpr uint64_t kVerifyNs       = 1000000000ull;
constexpr uint64_t kRecoverMaxNs   = 5000000000ull;

constexpr uint64_t kTestVa         = 0x200000ull;
constexpr uint64_t kTestBytes      = 0x4000ull;
constexpr uint64_t kHangIbOff      = 0x0000ull;
constexpr uint64_t kProbeIbOff     = 0x0400ull;
constexpr uint64_t kPollOff        = 0x1000ull;
constexpr uint64_t kProbeOff       = 0x1008ull;
constexpr uint32_t kWaitRefNever   = 0xCAFEBABEu;
constexpr uint32_t kWaitPollInterval = 0x10u;

constexpr uint32_t latch_value(bool present, uint32_t val) {
    return (present && val == 1u) ? kLatchOn : kLatchOff;
}

constexpr bool latch_is_on(uint32_t latch) {
    return latch == kLatchOn;
}

constexpr bool is_g1_action(uint32_t action) {
    return action == kActHangDiag || (action >= kActHangTest && action <= kActHangStat);
}

constexpr bool action_admitted(bool latchOn, uint32_t action) {
    return latchOn && is_g1_action(action);
}

constexpr bool args_ok(uint32_t action, uint64_t arg) {
    if (action == kActHangDiag)    return arg <= 2ull;
    if (action == kActHangTest)    return arg == 1ull;
    if (action == kActHangRecover) return arg <= 4ull;
    if (action == kActHangStat)    return arg <= 8ull;
    return false;
}

constexpr bool native_exempt(bool latchOn, uint32_t action, uint64_t arg) {
    return action_admitted(latchOn, action) && args_ok(action, arg);
}

enum Method : uint32_t {
    kMethAuto     = 0u,
    kMethRelease  = 1u,
    kMethMesReset = 2u,
    kMethRemap    = 3u,
    kMethAbandon  = 4u,
};

enum TestDecision : uint32_t {
    kTestOk          = 0u,
    kTestOff         = 1u,
    kTestBadMode     = 2u,
    kTestWsSession   = 3u,
    kTestActive      = 4u,
    kTestSessionOpen = 5u,
    kTestHung        = 6u,
};

enum TestOutcome : uint32_t {
    kTestHeld         = 0u,
    kTestNotHung      = 1u,
    kTestOpenRefused  = 2u,
    kTestSetupFailed  = 3u,
    kTestSubmitFailed = 4u,
};

enum RecoverDecision : uint32_t {
    kRecOk              = 0u,
    kRecOff             = 1u,
    kRecBadMethod       = 2u,
    kRecNoTest          = 3u,
    kRecNotHung         = 4u,
    kRecMesTimedOut     = 5u,
    kRecRemapNeedsReset = 6u,
    kRecTooMany         = 7u,
};

enum RecoverOutcome : uint32_t {
    kRecRecovered = 0u,
    kRecAllFailed = 1u,
};

enum AttemptStatus : uint32_t {
    kAttVerified     = 0u,
    kAttActFailed    = 1u,
    kAttProbeRefused = 2u,
    kAttProbeTimeout = 3u,
    kAttProbeData    = 4u,
};

struct Plan {
    uint32_t n;
    uint32_t m[2];
};

constexpr Plan plan_for(uint32_t method) {
    switch (method) {
    case kMethAuto:     return Plan{ 2u, { kMethMesReset, kMethRemap } };
    case kMethRelease:  return Plan{ 1u, { kMethRelease, 0u } };
    case kMethMesReset: return Plan{ 1u, { kMethMesReset, 0u } };
    case kMethRemap:    return Plan{ 1u, { kMethRemap, 0u } };
    default:            return Plan{ 0u, { 0u, 0u } };
    }
}

constexpr uint32_t invasiveness(uint32_t method) {
    switch (method) {
    case kMethRelease:  return 1u;
    case kMethMesReset: return 2u;
    case kMethRemap:    return 3u;
    default:            return 99u;
    }
}

constexpr uint32_t test_decide(bool latchOn, uint32_t mode, bool holds,
                               bool open, bool ws, bool hung) {
    if (!latchOn)   return kTestOff;
    if (mode != 1u) return kTestBadMode;
    if (ws)         return kTestWsSession;
    if (holds)      return kTestActive;
    if (open)       return kTestSessionOpen;
    if (hung)       return kTestHung;
    return kTestOk;
}

constexpr uint32_t recover_decide(bool latchOn, uint32_t method, bool holds, bool hung,
                                  uint32_t attemptsMade, uint32_t plannedSteps,
                                  bool mesTimedOut, bool resetAcked) {
    if (!latchOn)     return kRecOff;
    if (method > 4u)  return kRecBadMethod;
    if (!holds)       return kRecNoTest;
    if (!hung)        return kRecNotHung;
    if (method == kMethAbandon) return kRecOk;
    if (mesTimedOut && (method == kMethAuto || method == kMethMesReset || method == kMethRemap)) {
        return kRecMesTimedOut;
    }
    if (method == kMethRemap && !resetAcked) return kRecRemapNeedsReset;
    if (attemptsMade + plannedSteps > kMaxAttempts) return kRecTooMany;
    return kRecOk;
}

constexpr uint32_t attempt_status(bool actOk, bool probeOk, bool retired, bool dataOk) {
    if (!actOk)   return kAttActFailed;
    if (!probeOk) return kAttProbeRefused;
    if (!retired) return kAttProbeTimeout;
    if (!dataOk)  return kAttProbeData;
    return kAttVerified;
}

constexpr bool may_clear(uint32_t status, bool retired, bool dataOk) {
    return status == kAttVerified && retired && dataOk;
}

constexpr bool in_live_range(uint32_t idx, uint64_t startWc, uint64_t endWc, uint32_t mask) {
    if (startWc >= endWc) return false;
    const uint32_t s = static_cast<uint32_t>(startWc) & mask;
    const uint32_t e = static_cast<uint32_t>(endWc) & mask;
    if (s == e) return true;
    return s < e ? (idx >= s && idx < e) : (idx >= s || idx < e);
}

constexpr bool unmap_after_reset(bool resetAcked, uint32_t schedVersion) {
    return resetAcked && ((schedVersion & 0xFFFFu) >= 0x5au);
}

constexpr uint32_t probe_magic(uint32_t attemptIdx) {
    return 0x67315000u ^ ((attemptIdx + 1u) * 0x10101u);
}

inline uint32_t emit_wait_never(uint32_t *ib, uint64_t pollGpuVa) {
    ib[0] = 0xC0053C00u; // PACKET3_WAIT_REG_MEM, count=5 (7 dwords)
    ib[1] = 0x00000013u; // function=EQUAL(3) | mem_space=MEMORY(1<<4) | engine=ME(0)
    ib[2] = static_cast<uint32_t>(pollGpuVa & 0xFFFFFFFFull);
    ib[3] = static_cast<uint32_t>(pollGpuVa >> 32);
    ib[4] = kWaitRefNever;
    ib[5] = 0xFFFFFFFFu;
    ib[6] = kWaitPollInterval;
    return 7u;
}

struct ProbeSub {
    uint32_t rc;
    uint64_t seq;
    uint32_t magic;
};

struct TestRep {
    uint32_t outcome;
    uint32_t rc;
    uint64_t seq;
};

struct Attempt {
    uint32_t status;
    uint32_t method;
    uint32_t actRc;
    uint32_t probeRc;
    uint64_t actNs;
    uint64_t verifyNs;
    uint64_t probeSeq;
    bool     retired;
    bool     dataOk;
};

struct RecoverRep {
    uint32_t outcome;
    bool     cleared;
    uint32_t n;
    Attempt  a[2];
};

template <class Env, class Pred>
inline bool wait_until(Env &e, Pred &&pred, uint64_t boundNs) {
    if (pred()) return true;
    if (boundNs == 0ull) return false;
    const uint64_t t0 = e.now_ns();
    for (;;) {
        const uint64_t now = e.now_ns();
        const uint64_t el = now >= t0 ? (now - t0) : 0ull;
        if (el >= boundNs) return pred();
        e.relax(el);
        if (pred()) return true;
    }
}

template <class Env>
inline TestRep hangtest_run(Env &e) {
    TestRep r { kTestHeld, 0u, 0ull };
    r.rc = e.open_test();
    if (r.rc != 0u) { r.outcome = kTestOpenRefused; return r; }
    r.rc = e.setup_bo();
    if (r.rc != 0u) { e.close_test("g1 hangtest: setup failed"); r.outcome = kTestSetupFailed; return r; }
    const ProbeSub ps = e.submit_hang();
    if (ps.rc != 0u) { r.rc = ps.rc; e.close_test("g1 hangtest: submit failed"); r.outcome = kTestSubmitFailed; return r; }
    r.seq = ps.seq;
    if (wait_until(e, [&]() { return e.retired() >= ps.seq; }, kHangConfirmNs)) {
        e.close_test("g1 hangtest: IB retired");
        r.outcome = kTestNotHung;
        return r;
    }
    e.latch_hang();
    r.outcome = kTestHeld;
    return r;
}

template <class Env>
inline RecoverRep recover_run(Env &e, uint32_t method, uint32_t attemptsBefore) {
    RecoverRep rep { kRecAllFailed, false, 0u, {} };
    const Plan plan = plan_for(method);
    if (plan.n == 0u) return rep;
    bool resetAcked = false;
    for (uint32_t i = 0u; i < plan.n; ++i) {
        Attempt a {};
        a.method = plan.m[i];
        const uint64_t tAct0 = e.now_ns();
        a.actRc = e.act(a.method, resetAcked);
        const uint64_t tAct1 = e.now_ns();
        a.actNs = tAct1 >= tAct0 ? (tAct1 - tAct0) : 0ull;
        if (a.actRc != 0u) {
            a.status = attempt_status(false, false, false, false);
            rep.a[rep.n++] = a;
            e.note(a);
            if ((method == kMethAuto && a.method == kMethMesReset) || a.actRc == kMesTimeoutRc) break;
            continue;
        }
        if (a.method == kMethMesReset) resetAcked = true;
        const ProbeSub ps = e.submit_probe(attemptsBefore + i);
        a.probeRc  = ps.rc;
        a.probeSeq = ps.seq;
        if (ps.rc != 0u) {
            a.status = attempt_status(true, false, false, false);
            rep.a[rep.n++] = a;
            e.note(a);
            continue;
        }
        const uint64_t tVer0 = e.now_ns();
        a.retired = wait_until(e, [&]() { return e.retired() >= ps.seq; }, kVerifyNs);
        const uint64_t tVer1 = e.now_ns();
        a.verifyNs = tVer1 >= tVer0 ? (tVer1 - tVer0) : 0ull;
        a.dataOk = a.retired && e.probe_data() == ps.magic;
        a.status = attempt_status(true, true, a.retired, a.dataOk);
        rep.a[rep.n++] = a;
        e.note(a);
        if (may_clear(a.status, a.retired, a.dataOk)) {
            e.clear_latch();
            e.close_test("g1 hangrecover: recovered");
            rep.cleared = true;
            rep.outcome = kRecRecovered;
            return rep;
        }
    }
    return rep;
}

struct Summary {
    uint32_t status;
    uint32_t latch;
    bool     holds;
    bool     hung;
    uint64_t emitted;
    uint64_t retired;
    uint32_t attempts;
    uint32_t schedVer;
    uint32_t lastMethod;
    uint32_t lastStatus;
    uint32_t rptr;
    uint32_t wptr;
    uint32_t resetAcked;
};

inline void summary_out(const Summary &s, uint64_t o[kOutN]) {
    o[0]  = s.status;
    o[1]  = s.latch;
    o[2]  = s.holds ? 1ull : 0ull;
    o[3]  = s.hung ? 1ull : 0ull;
    o[4]  = s.emitted;
    o[5]  = s.retired;
    o[6]  = s.attempts;
    o[7]  = s.schedVer;
    o[8]  = s.lastMethod;
    o[9]  = s.lastStatus;
    o[10] = s.rptr;
    o[11] = s.wptr;
    o[12] = s.resetAcked;
}

inline void attempt_out(const Attempt &a, uint32_t grbm, uint32_t faultLo, uint64_t o[kOutN]) {
    o[0]  = a.status;
    o[1]  = a.method;
    o[2]  = a.actRc;
    o[3]  = a.actNs / 1000ull;
    o[4]  = a.probeRc;
    o[5]  = a.probeSeq;
    o[6]  = a.retired ? 1ull : 0ull;
    o[7]  = a.dataOk ? 1ull : 0ull;
    o[8]  = a.verifyNs / 1000ull;
    o[9]  = grbm;
    o[10] = faultLo;
    o[11] = 0ull;
    o[12] = 0ull;
}

} } // namespace rdna4native::g1
