// native_g1_test.cpp - kext 0.0.623 (GPU-apps stage G1: hang recovery): the pure half (amd/garnet_hang_recovery_pure.h) driven with a fake environment, plus
// source pins that tie the REAL kernel code (amd/native_s1c.cpp, GarnetDriver.cpp, GarnetUserClient.cpp, GarnetNativeClient.cpp, mes_v12_1.cpp) to it.
//   clang++ -std=c++17 -Wall -Wextra -Werror -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
//       -I src/garnet/src -I src/garnet/src/amd src/garnet/tests/native_g1_test.cpp -o /tmp/native_g1 && /tmp/native_g1 .
//   (run from the repo root; the argument is the repo root the source pins read from; tests/native_g1_plant.sh plants breaks in the real code and
//    demands that this suite FAILS on each)
// Covers:
//   G1  admission: the boot-arg latch, actions 100..102 only with the latch ON, the legal (action, argument) pairs, the native-boot exemption;
//   G2  hangtest refusals: OFF, bad mode, a WindowServer session (by NAME, before anything else that could proceed), a test already holding, any
//       session open, HUNG; admitted only with all clear;
//   G3  hangrecover refusals: OFF, bad method, no test context, not HUNG, the attempt budget;
//   G4  the plan: least invasive first, auto = mesreset then remap, release never in auto, abandon has no plan;
//   G5  the bounded wait: a predicate that never holds returns false within the bound (a runaway is detected, not hung on);
//   G6  hangtest_run: the latch is taken only after the 2 s confirmation; a retiring IB closes normally; every failure closes;
//   G7  recover_run: HUNG is cleared ONLY after this attempt's probe retired AND read back, and the context is closed AFTER the clear; act failure means
//       no probe; a wrong readback or a timeout never clears; resetAcked reaches remap; every run stays inside kRecoverMaxNs;
//   G8  helpers: the live-range test (wrap), remove_queue_after_reset gating, the WAIT_REG_MEM encoding, probe magics, the status pages;
//   G9  source pins (reachability and order) on the kernel code: the gate inputs, the single latch-clear site, the remap order, no register writes and no
//       unbounded loop in the G1 block, the WindowServer note, the dispatch before the native refusal, the MES frames, the version.
#include "garnet_version_check.h"
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <fstream>
#include <sstream>
#include "garnet_hang_recovery_pure.h"

using namespace rdna4native::g1;

static int gFail = 0, gRun = 0;
static void expect(bool ok, const char *what) {
    gRun++;
    if (!ok) { gFail++; std::printf("FAIL: %s\n", what); }
}
static void expect_u(const char *what, uint64_t got, uint64_t want) {
    gRun++;
    if (got != want) { gFail++; std::printf("FAIL: %s: got %#llx want %#llx\n", what, (unsigned long long)got, (unsigned long long)want); }
}
static std::string slurp(const std::string &path) {
    std::ifstream f(path);
    std::stringstream ss; ss << f.rdbuf();
    return ss.str();
}
static size_t count_of(const std::string &s, const std::string &needle) {
    size_t n = 0, p = 0;
    while ((p = s.find(needle, p)) != std::string::npos) { n++; p += needle.size(); }
    return n;
}
// True when every needle is found, each after the previous one.
static bool in_order(const std::string &s, std::initializer_list<const char *> needles) {
    size_t p = 0;
    for (const char *n : needles) { const size_t q = s.find(n, p); if (q == std::string::npos) return false; p = q + std::strlen(n); }
    return true;
}

// ---- the fake environment -----------------------------------------------------------------------------------------------------------------------------
struct Ev { std::string what; uint64_t t; uint32_t a; };
struct Fake {
    uint64_t t = 1000;                 // ns
    uint64_t relaxes = 0;
    bool runaway = false;
    std::vector<Ev> ev;
    // the GPU model
    uint64_t emitted = 0, retiredSlot = 0;
    bool hungIb = true;                // the hang IB never retires unless released / reset
    // scripted per attempt (by the method order of the run)
    std::vector<uint32_t> actRc;       // one per act call, default 0
    std::vector<bool> probeRetires;    // one per probe, default true
    std::vector<bool> probeDataOk;     // one per probe, default true
    std::vector<uint32_t> probeRc;     // one per probe, default 0
    size_t nAct = 0, nProbe = 0;
    uint32_t lastMagic = 0;
    bool probeLanded = false, dataGood = false;
    uint64_t probeSeq = 0, probeAt = 0;
    // hangtest script
    uint32_t openRc = 0, setupRc = 0, submitRc = 0;
    bool hangRetiresAfter = false; uint64_t hangRetireAtNs = 0;
    std::vector<bool> resetAckedSeen;

    void log(const char *w, uint32_t a = 0) { ev.push_back(Ev{ w, t, a }); }
    uint64_t now_ns() { return t; }
    void relax(uint64_t el) {
        relaxes++;
        t += el < 5000000ull ? 1000ull : 1000000ull;
        if (relaxes > 2000000ull) { runaway = true; }
    }
    uint64_t retired() {
        if (runaway) return ~0ull;     // break a runaway loop so the suite can report it
        uint64_t r = retiredSlot;
        if (hangRetiresAfter && t >= hangRetireAtNs && r < 1) r = 1;
        if (probeLanded && t >= probeAt + 50000ull) r = probeSeq;
        return r > emitted ? emitted : r;
    }
    // hangtest
    uint32_t open_test() { log("open"); return openRc; }
    uint32_t setup_bo() { log("setup"); return setupRc; }
    ProbeSub submit_hang() { log("submit_hang"); if (submitRc) return ProbeSub{ submitRc, 0, 0 }; emitted = 1; return ProbeSub{ 0, 1, 0 }; }
    void latch_hang() { log("latch"); }
    void close_test(const char *) { log("close"); }
    // hangrecover
    uint32_t act(uint32_t m, bool resetAcked) {
        log("act", m);
        resetAckedSeen.push_back(resetAcked);
        const uint32_t rc = nAct < actRc.size() ? actRc[nAct] : 0u;
        nAct++;
        t += 100000ull;
        return rc;
    }
    ProbeSub submit_probe(uint32_t idx) {
        log("probe", idx);
        const size_t k = nProbe++;
        const uint32_t rc = k < probeRc.size() ? probeRc[k] : 0u;
        if (rc) return ProbeSub{ rc, 0, probe_magic(idx) };
        emitted++;
        probeSeq = emitted; probeAt = t;
        probeLanded = k < probeRetires.size() ? probeRetires[k] : true;
        dataGood = k < probeDataOk.size() ? probeDataOk[k] : true;
        lastMagic = probe_magic(idx);
        return ProbeSub{ 0, emitted, lastMagic };
    }
    uint32_t probe_data() { log("data"); return dataGood && probeLanded ? lastMagic : 0xBADu; }
    void clear_latch() { log("clear"); }
    void note(const Attempt &a) { log("note", a.status); }
    size_t idx(const char *w, size_t from = 0) const { for (size_t i = from; i < ev.size(); i++) if (ev[i].what == w) return i; return (size_t)-1; }
    size_t count(const char *w) const { size_t n = 0; for (const Ev &e : ev) if (e.what == w) n++; return n; }
};

// ---- G1 ---------------------------------------------------------------------------------------------------------------------------------------------
static void g1_admission() {
    expect_u("latch: absent -> OFF", latch_value(false, 1), kLatchOff);
    expect_u("latch: =0 -> OFF", latch_value(true, 0), kLatchOff);
    expect_u("latch: =2 -> OFF", latch_value(true, 2), kLatchOff);
    expect_u("latch: =1 -> ON", latch_value(true, 1), kLatchOn);
    expect(!latch_is_on(kLatchUnset) && !latch_is_on(kLatchOff) && latch_is_on(kLatchOn), "only the ON latch is on");
    expect(kActHangTest == 100u && kActHangRecover == 101u && kActHangStat == 102u, "the actions are 100, 101, 102");
    bool anyOff = false, wrongOn = false;
    for (uint32_t a = 0; a < 300; a++) {
        anyOff |= action_admitted(false, a);
        wrongOn |= action_admitted(true, a) != (a >= 100u && a <= 102u);
        for (uint64_t arg = 0; arg < 12; arg++) anyOff |= native_exempt(false, a, arg);
    }
    expect(!anyOff, "with the latch OFF no action and no (action, arg) pair is admitted or exempt");
    expect(!wrongOn, "with the latch ON exactly 100..102 are admitted");
    expect(args_ok(100, 1) && !args_ok(100, 0) && !args_ok(100, 2), "hangtest: mode 1 only");
    expect(args_ok(101, 0) && args_ok(101, 4) && !args_ok(101, 5), "hangrecover: methods 0..4");
    expect(args_ok(102, 0) && args_ok(102, 8) && !args_ok(102, 9), "hangstat: pages 0..8");
    expect(native_exempt(true, 101, 3) && !native_exempt(true, 101, 9) && !native_exempt(true, 99, 0) && !native_exempt(true, 103, 0), "the exemption is exactly the legal pairs");
}

// ---- G2 / G3 ------------------------------------------------------------------------------------------------------------------------------------------
static void g2_test_decide() {
    expect_u("ok with everything clear", test_decide(true, 1, false, false, false, false), kTestOk);
    expect_u("OFF wins", test_decide(false, 1, false, false, false, false), kTestOff);
    expect_u("bad mode", test_decide(true, 2, false, false, false, false), kTestBadMode);
    expect_u("a WindowServer session is refused BY NAME", test_decide(true, 1, false, true, true, false), kTestWsSession);
    expect_u("a WindowServer session is refused even when HUNG", test_decide(true, 1, false, true, true, true), kTestWsSession);
    expect_u("WindowServer reported even if the open flag reads stale", test_decide(true, 1, false, false, true, false), kTestWsSession);
    expect_u("a test context already holds", test_decide(true, 1, true, true, false, true), kTestActive);
    expect_u("an administrator session is refused", test_decide(true, 1, false, true, false, false), kTestSessionOpen);
    expect_u("HUNG is refused", test_decide(true, 1, false, false, false, true), kTestHung);
    uint32_t admitted = 0;
    for (int m = 0; m < 4; m++) for (int a = 0; a < 2; a++) for (int b = 0; b < 2; b++) for (int c = 0; c < 2; c++) for (int d = 0; d < 2; d++) for (int l = 0; l < 2; l++)
        if (test_decide(l, (uint32_t)m, a, b, c, d) == kTestOk) { admitted++; expect(l && m == 1 && !a && !b && !c && !d, "admitted only with all clear"); }
    expect_u("exactly one input combination admits", admitted, 1);
}
static void g3_recover_decide() {
    expect_u("ok", recover_decide(true, 0, true, true, 0, 2, false, false), kRecOk);
    expect_u("OFF", recover_decide(false, 0, true, true, 0, 2, false, false), kRecOff);
    expect_u("bad method", recover_decide(true, 5, true, true, 0, 0, false, false), kRecBadMethod);
    expect_u("no test context (a real client's hang is not G1's)", recover_decide(true, 2, false, true, 0, 1, false, false), kRecNoTest);
    expect_u("not hung", recover_decide(true, 2, true, false, 0, 1, false, false), kRecNotHung);
    expect_u("budget: 7 made + 2 planned > 8", recover_decide(true, 0, true, true, 7, 2, false, false), kRecTooMany);
    expect_u("budget: 7 made + 1 planned fits", recover_decide(true, 2, true, true, 7, 1, false, false), kRecOk);
    expect_u("abandon is admitted at a full budget", recover_decide(true, 4, true, true, 8, plan_for(4).n, false, false), kRecOk);
    // 0.0.626 F3: after any MES timeout in this boot every MES method is refused with its own status; release and abandon remain
    for (uint32_t m : { kMethAuto, kMethMesReset, kMethRemap }) expect_u("F3: MES timed out earlier: every MES method is refused", recover_decide(true, m, true, true, 0, plan_for(m).n, true, true), kRecMesTimedOut);
    expect_u("F3: release is still allowed after a MES timeout", recover_decide(true, 1, true, true, 0, 1, true, true), kRecOk);
    expect_u("F3: abandon is still allowed after a MES timeout", recover_decide(true, 4, true, true, 8, plan_for(4).n, true, true), kRecOk);
    expect(kRecMesTimedOut != kRecRemapNeedsReset && kRecMesTimedOut != kRecTooMany && kRecMesTimedOut != kRecNotHung && kRecRemapNeedsReset != kRecTooMany, "F2/F3: the new refusals have distinct codes");
    // 0.0.626 F2: a standalone remap needs the most recent RESET acked (no override: recover_decide has no parameter that skips it)
    expect_u("F2: remap without an acked RESET is refused", recover_decide(true, 3, true, true, 0, 1, false, false), kRecRemapNeedsReset);
    expect_u("F2: remap after an acked RESET is allowed", recover_decide(true, 3, true, true, 0, 1, false, true), kRecOk);
    expect_u("F2: mesreset and auto do not need a prior RESET", recover_decide(true, 2, true, true, 0, 1, false, false) + recover_decide(true, 0, true, true, 0, 2, false, false), kRecOk);
    expect_u("F2: the older refusals keep their order (not hung before the remap rule)", recover_decide(true, 3, true, false, 0, 1, false, false), kRecNotHung);
}

// ---- G4 ------------------------------------------------------------------------------------------------------------------------------------------------
static void g4_plan() {
    const Plan a = plan_for(kMethAuto);
    expect(a.n == 2 && a.m[0] == kMethMesReset && a.m[1] == kMethRemap, "auto = mesreset, then remap");
    expect(invasiveness(kMethRelease) < invasiveness(kMethMesReset) && invasiveness(kMethMesReset) < invasiveness(kMethRemap), "release < mesreset < remap");
    for (uint32_t i = 0; i < a.n; i++) expect(a.m[i] != kMethRelease, "auto never includes release (a harness control, not a recovery)");
    expect(plan_for(kMethRelease).n == 1 && plan_for(kMethRelease).m[0] == kMethRelease, "release alone");
    expect(plan_for(kMethMesReset).n == 1 && plan_for(kMethRemap).n == 1, "single methods");
    expect(plan_for(kMethAbandon).n == 0 && plan_for(9).n == 0, "abandon / unknown: no plan");
}

// ---- G5 ------------------------------------------------------------------------------------------------------------------------------------------------
static void g5_wait() {
    {
        Fake f; const uint64_t t0 = f.t;
        const bool r = wait_until(f, [&]() { return f.runaway; }, kVerifyNs);   // never true unless the wait runs away (then it breaks the loop so the suite can say so)
        expect(!r, "a never-true predicate returns false");
        expect(!f.runaway, "the wait ended by itself (no runaway)");
        expect(f.t - t0 >= kVerifyNs && f.t - t0 <= kVerifyNs + 1000000ull, "it ran to the bound and not more than one step past it");
    }
    {
        Fake f; int n = 0;
        expect(wait_until(f, [&]() { return ++n >= 3; }, kVerifyNs) && n == 3, "a predicate that becomes true ends the wait at once");
    }
    {
        Fake f; const uint64_t t0 = f.t;
        expect(!wait_until(f, [&]() { return f.runaway; }, kHangConfirmNs) && !f.runaway && f.t - t0 >= kHangConfirmNs && f.t - t0 <= kHangConfirmNs + 1000000ull,
               "the 2 s hang confirmation is bounded");
    }
    {   // zero bound: one look, no relax
        Fake f;
        expect(!wait_until(f, [&]() { return f.runaway; }, 0) && f.relaxes == 0, "a zero bound looks once and never relaxes");
    }
}

// ---- G6 ------------------------------------------------------------------------------------------------------------------------------------------------
static void g6_hangtest() {
    {
        Fake f;
        const TestRep r = hangtest_run(f);
        expect_u("held: outcome", r.outcome, kTestHeld);
        expect(!f.runaway, "held: no runaway");
        const size_t s = f.idx("submit_hang"), l = f.idx("latch");
        expect(s != (size_t)-1 && l != (size_t)-1 && s < l, "held: the latch comes after the submit");
        expect(l != (size_t)-1 && f.ev[l].t - f.ev[s].t >= kHangConfirmNs, "held: the latch is taken only after the full 2 s confirmation");
        expect_u("held: latched once", f.count("latch"), 1);
        expect_u("held: the context is NOT closed (it holds the hang for hangrecover)", f.count("close"), 0);
    }
    {
        Fake f; f.hangRetiresAfter = true; f.hangRetireAtNs = 1000 + 300000000ull;
        const TestRep r = hangtest_run(f);
        expect_u("no hang: outcome", r.outcome, kTestNotHung);
        expect(f.count("latch") == 0 && f.count("close") == 1, "no hang: nothing latched, closed normally");
    }
    {
        Fake f; f.openRc = 0xe00002d8u;
        const TestRep r = hangtest_run(f);
        expect(r.outcome == kTestOpenRefused && r.rc == 0xe00002d8u && f.count("setup") == 0 && f.count("close") == 0, "open refused: nothing else runs, nothing to close");
    }
    {
        Fake f; f.setupRc = 0xe00002bdu;
        const TestRep r = hangtest_run(f);
        expect(r.outcome == kTestSetupFailed && f.count("submit_hang") == 0 && f.count("close") == 1 && f.count("latch") == 0, "setup failed: closed, no submit");
    }
    {
        Fake f; f.submitRc = 0xe00002d6u;
        const TestRep r = hangtest_run(f);
        expect(r.outcome == kTestSubmitFailed && f.count("close") == 1 && f.count("latch") == 0, "submit refused: closed, no latch by the run");
    }
}

// ---- G7 ------------------------------------------------------------------------------------------------------------------------------------------------
static bool clear_after_verified_probe(const Fake &f) {
    const size_t c = f.idx("clear");
    if (c == (size_t)-1) return false;
    // the last probe and its data read precede the clear, and the close follows it
    size_t p = (size_t)-1, d = (size_t)-1;
    for (size_t i = 0; i < c; i++) { if (f.ev[i].what == "probe") p = i; if (f.ev[i].what == "data") d = i; }
    const size_t cl = f.idx("close", c);
    return p != (size_t)-1 && d != (size_t)-1 && p < d && d < c && cl != (size_t)-1 && cl > c;
}
static void g7_recover() {
    {   // mesreset works
        Fake f; f.emitted = 1;
        const RecoverRep r = recover_run(f, kMethMesReset, 0);
        expect(r.outcome == kRecRecovered && r.cleared && r.n == 1 && r.a[0].status == kAttVerified, "mesreset verified: recovered");
        expect(clear_after_verified_probe(f), "mesreset: probe, data, THEN clear, THEN close");
        expect_u("mesreset: cleared once", f.count("clear"), 1);
        expect(f.ev[f.idx("probe")].t - f.ev[f.idx("act")].t >= 100000ull, "the probe follows the act");
    }
    {   // auto: mesreset acked but its probe times out; remap acked and verified
        Fake f; f.emitted = 1; f.probeRetires = { false, true };
        const RecoverRep r = recover_run(f, kMethAuto, 0);
        expect(r.outcome == kRecRecovered && r.n == 2, "auto: the second method recovered");
        expect(r.a[0].method == kMethMesReset && r.a[0].status == kAttProbeTimeout && r.a[1].method == kMethRemap && r.a[1].status == kAttVerified, "auto: mesreset timed out, remap verified");
        expect(f.resetAckedSeen.size() == 2 && !f.resetAckedSeen[0] && f.resetAckedSeen[1], "auto: remap is told the reset was acked");
        expect_u("auto: cleared once", f.count("clear"), 1);
        expect(clear_after_verified_probe(f), "auto: the clear follows the second probe's data read");
        expect(f.idx("clear") > f.idx("probe", f.idx("act", f.idx("act") + 1)), "auto: no clear between the first method and the second probe");
    }
    {   // all fail
        Fake f; f.emitted = 1; f.probeRetires = { false, false };
        const uint64_t t0 = f.t;
        const RecoverRep r = recover_run(f, kMethAuto, 3);
        expect(r.outcome == kRecAllFailed && !r.cleared && f.count("clear") == 0 && f.count("close") == 0, "all fail: HUNG stays, the context stays");
        expect(f.t - t0 <= kRecoverMaxNs && !f.runaway, "all fail: the whole run is inside kRecoverMaxNs");
        expect(f.ev[f.idx("probe")].a == 3 && f.ev[f.idx("probe", f.idx("probe") + 1)].a == 4, "attempt indices continue after the ones already made");
    }
    {   // retired but the data is wrong
        Fake f; f.emitted = 1; f.probeDataOk = { false };
        const RecoverRep r = recover_run(f, kMethMesReset, 0);
        expect(r.outcome == kRecAllFailed && r.a[0].status == kAttProbeData && f.count("clear") == 0, "a probe that retired with wrong data never clears");
    }
    {   // act not acked: no probe
        Fake f; f.emitted = 1; f.actRc = { 0xe00002d6u, 0xe00002d6u };
        const RecoverRep r = recover_run(f, kMethAuto, 0);
        expect(r.outcome == kRecAllFailed && f.count("probe") == 0 && r.a[0].status == kAttActFailed, "an unacked act submits no probe");
        expect(r.n == 1 && f.count("act") == 1 && f.resetAckedSeen.size() == 1, "F2: auto STOPS after a failed RESET: no REMOVE_QUEUE / remap act is made");
        expect(f.count("clear") == 0, "unacked acts never clear");
    }
    {   // F2: a failed RESET that is not a timeout also ends auto
        Fake f; f.emitted = 1; f.actRc = { 0xe00002bcu };
        const RecoverRep r = recover_run(f, kMethAuto, 0);
        expect(r.n == 1 && f.count("act") == 1 && f.count("probe") == 0 && r.outcome == kRecAllFailed, "F2: auto stops after any failed RESET, not only a timeout");
    }
    {   // F2: an ACKED reset whose probe fails still goes on to remap (the firmware answered)
        Fake f; f.emitted = 1; f.probeRetires = { false, true };
        const RecoverRep r = recover_run(f, kMethAuto, 0);
        expect(r.n == 2 && f.count("act") == 2, "F2: an acked RESET with a failing probe still reaches remap");
    }
    {   // F3: a MES timeout in a standalone method also ends the run at once (nothing after it)
        Fake f; f.emitted = 1; f.actRc = { kMesTimeoutRc };
        const RecoverRep r = recover_run(f, kMethRemap, 0);
        expect(r.n == 1 && f.count("probe") == 0 && f.count("act") == 1 && f.count("clear") == 0, "F3: a timed-out remap act ends the run, no probe, no further act");
    }
    {   // F2: standalone mesreset failing makes no second act either
        Fake f; f.emitted = 1; f.actRc = { 0xe00002d6u, 0u };
        const RecoverRep r = recover_run(f, kMethMesReset, 0);
        expect(r.n == 1 && f.count("act") == 1, "a standalone mesreset runs exactly one act");
    }
    {   // probe refused by the ring
        Fake f; f.emitted = 1; f.probeRc = { 0xe00002d6u };
        const RecoverRep r = recover_run(f, kMethRemap, 0);
        expect(r.a[0].status == kAttProbeRefused && f.count("clear") == 0 && f.count("data") == 0, "a refused probe never clears and is never read");
    }
    {   // release (the harness control)
        Fake f; f.emitted = 1;
        const RecoverRep r = recover_run(f, kMethRelease, 0);
        expect(r.outcome == kRecRecovered && f.ev[f.idx("act")].a == kMethRelease && clear_after_verified_probe(f), "release: verified the same way");
    }
    {   // abandon / unknown: the run does nothing
        Fake f;
        const RecoverRep r = recover_run(f, kMethAbandon, 0);
        expect(r.n == 0 && r.outcome == kRecAllFailed && f.ev.empty(), "abandon has no plan in recover_run (the kernel handles it by closing)");
    }
    expect(may_clear(kAttVerified, true, true) && !may_clear(kAttVerified, false, true) && !may_clear(kAttVerified, true, false) && !may_clear(kAttProbeData, true, true),
           "may_clear: verified AND retired AND data");
    expect_u("attempt_status: act", attempt_status(false, true, true, true), kAttActFailed);
    expect_u("attempt_status: refused", attempt_status(true, false, true, true), kAttProbeRefused);
    expect_u("attempt_status: timeout", attempt_status(true, true, false, true), kAttProbeTimeout);
    expect_u("attempt_status: data", attempt_status(true, true, true, false), kAttProbeData);
    expect_u("attempt_status: verified", attempt_status(true, true, true, true), kAttVerified);
}

// ---- G8 ------------------------------------------------------------------------------------------------------------------------------------------------
static void g8_helpers() {
    const uint32_t mask = 0x3FFFu;   // a 16 Ki-dword ring
    expect(in_live_range(100, 100, 120, mask) && in_live_range(119, 100, 120, mask) && !in_live_range(120, 100, 120, mask) && !in_live_range(99, 100, 120, mask), "live range: [start, end)");
    expect(in_live_range(0x3FFF, 0x3FFE, 0x4002, mask) && in_live_range(1, 0x3FFE, 0x4002, mask) && !in_live_range(2, 0x3FFE, 0x4002, mask) && !in_live_range(0x3FFD, 0x3FFE, 0x4002, mask), "live range: across the wrap");
    expect(!in_live_range(5, 7, 7, mask), "an empty live range protects nothing");
    expect(in_live_range(5, 0x10005, 0x10006, mask), "the 64-bit counter is reduced by the mask");
    expect(unmap_after_reset(true, 0x5a) && !unmap_after_reset(true, 0x59) && !unmap_after_reset(false, 0x80), "remove_queue_after_reset: acked reset AND sched >= 0x5a");
    uint32_t ib[8] = { 0 };
    expect_u("WAIT_REG_MEM: 7 dwords", emit_wait_never(ib, 0x201000ull), 7);
    expect_u("WAIT_REG_MEM header (PACKET3 0x3C, count 5)", ib[0], 0xC0053C00u);
    expect_u("WAIT_REG_MEM: equal | memory | wait | ME", ib[1], 0x13u);
    expect(ib[2] == 0x201000u && ib[3] == 0u && ib[4] == kWaitRefNever && ib[5] == 0xFFFFFFFFu && ib[6] == kWaitPollInterval, "WAIT_REG_MEM: addr, ref, mask, interval");
    expect(kWaitRefNever != 0u, "the reference is not the zero the poll dword is filled with");
    expect(kTestVa == 0x200000ull && kTestBytes == 0x4000ull && kHangIbOff < kProbeIbOff && kProbeIbOff + 20u <= 0x1000u && kPollOff == 0x1000ull && kProbeOff == 0x1008ull,
           "the test BO layout: two IBs in page 0, poll and probe dwords in page 1");
    expect(probe_magic(0) != probe_magic(1) && probe_magic(7) != 0u, "each attempt has its own magic");
    uint64_t o[kOutN];
    Summary s{ 21u, 1u, true, true, 5u, 6u, 4u, 99u, 2u, 0u, 3u, 1u, 2u };
    summary_out(s, o);
    expect(o[0] == 21 && o[1] == 1 && o[2] == 1 && o[3] == 1 && o[4] == 5 && o[5] == 6 && o[6] == 4 && o[7] == 99 && o[8] == 2 && o[9] == 0 && o[10] == 3 && o[11] == 1 && o[12] == 2, "summary page");
    Attempt a{ kAttProbeTimeout, kMethRemap, 0u, 0u, 2000000ull, 1000000000ull, 9ull, false, false };
    attempt_out(a, 7u, 0x80000000u, o);
    expect(o[0] == kAttProbeTimeout && o[1] == kMethRemap && o[3] == 2000 && o[5] == 9 && o[6] == 0 && o[8] == 1000000 && o[9] == 7 && o[10] == 0x80000000u, "attempt page");
    expect(kOutN == 13u, "13 scalars: the accel extra budget");
}

// ---- G9: source pins --------------------------------------------------------------------------------------------------------------------------------
static void g9_pins(const std::string &root) {
    const std::string K = root + "/src/garnet/";
    const std::string eng = garnet_test_ver::read_native_engine(K + "src/amd"), hdr = slurp(K + "src/amd/native_s1c.h"),
                      brg = garnet_test_ver::read_driver_sources(K + "src"), ucl = slurp(K + "src/GarnetUserClient.cpp"),
                      ncl = slurp(K + "src/GarnetNativeClient.cpp"), mes = slurp(K + "src/amd/mes_v12_1.cpp"),
                      mesh = slurp(K + "src/amd/amdgpu_mes.h"), plist = slurp(K + "Info.plist"),
                      pure = slurp(K + "src/amd/garnet_hang_recovery_pure.h"),
                      g1 = slurp(K + "src/amd/garnet_hang_recovery.cpp");
    expect(!eng.empty() && !brg.empty() && !ucl.empty() && !ncl.empty() && !mes.empty() && !mesh.empty() && !plist.empty() && !pure.empty() && !g1.empty(), "the sources were read");
    expect(g1.find("IOReturn n1c_g1_verb(") != std::string::npos, "n1c_g1_verb exists in garnet_hang_recovery.cpp");
    expect(g1.find("garnet_accel_link::hung_latched();") != std::string::npos, "hang announcement notifies garnet_accel_link::hung_latched()");
    expect_u("engine never directly writes hung = true (pure helpers own latch transition)", count_of(eng, "hung = true"), 0);
    expect(in_order(pure, { "a.retired = wait_until(", "a.dataOk = a.retired && e.probe_data() == ps.magic;", "if (may_clear(a.status, a.retired, a.dataOk)) {", "e.clear_latch();", "e.close_test(\"g1 hangrecover: recovered\");" }),
           "recover_run: wait, read back, may_clear, clear, close - in that order");
    expect(in_order(pure, { "if (wait_until(e, [&]() { return e.retired() >= ps.seq; }, kHangConfirmNs)) {", "e.latch_hang();" }), "hangtest_run: the latch only after the bounded confirmation");
    expect_u("garnet_hang_recovery writes no raw MMIO register (WREG32)", count_of(g1, "WREG32"), 0);
    expect_u("garnet_hang_recovery has no unbounded for (;;)", count_of(g1, "for (;;)"), 0);
    for (const char *bad : { "GRBM_SOFT_RESET", "SOFT_RESET", "psp_", "smu_", "dcn41_", "rdna4dcn::", "mode1", "CP_VMID_RESET", "IOSleep(1000" })
        expect(g1.find(bad) == std::string::npos, "garnet_hang_recovery names no GRBM soft reset / PSP / SMU / DCN / VMID reset");
    expect(brg.find("amdgpu::n1c_g1_verb(") != std::string::npos, "GarnetDriverDiag dispatches n1c_g1_verb");
    expect(ucl.find("kIOClientPrivilegeAdministrator") != std::string::npos, "GarnetUserClient stays administrator-only");
    expect(mes.find("mes_remove_hw_queue_flags(") != std::string::npos && mes.find("mes_reset_legacy_gfx_queue(") != std::string::npos,
           "MES queue remove and legacy GFX reset helpers are present");
    expect(mesh.find("constexpr uint32_t RESET") != std::string::npos && mesh.find("kResetFlag_reset_legacy_gfx") != std::string::npos,
           "RESET opcode and reset_legacy_gfx flag declared in amdgpu_mes.h");
    expect(mes.find("bool mes_timeout_seen()") != std::string::npos && mesh.find("bool mes_timeout_seen();") != std::string::npos,
           "F3: mes_timeout_seen() declared and defined");
    expect(garnet_test_ver::plist_matches_version(root, plist), "Info.plist matches VERSION, carried twice");
    expect(garnet_test_ver::header_and_sources_match(root, hdr), "the native client matches single version source");
}

int main(int argc, char **argv) {
    const std::string root = argc > 1 ? argv[1] : ".";
    g1_admission();
    g2_test_decide();
    g3_recover_decide();
    g4_plan();
    g5_wait();
    g6_hangtest();
    g7_recover();
    g8_helpers();
    g9_pins(root);
    std::printf("native_g1: %d checks, %d failed\n", gRun, gFail);
    return gFail == 0 ? 0 : 1;
}
