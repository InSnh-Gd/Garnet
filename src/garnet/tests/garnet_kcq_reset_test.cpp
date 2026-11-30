#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "amdgpu_mes.h"
#include "garnet_hang_recovery_pure.h"
#include "garnet_multisession_pure.h"

namespace {

int gRun = 0;
int gFail = 0;

void expect(bool ok, const char *what) {
    ++gRun;
    if (!ok) {
        ++gFail;
        std::printf("FAIL: %s\n", what);
    }
}

void expect_u(const char *what, uint64_t got, uint64_t want) {
    ++gRun;
    if (got != want) {
        ++gFail;
        std::printf("FAIL: %s: got %#llx want %#llx\n",
                    what, (unsigned long long)got, (unsigned long long)want);
    }
}

void test_mes_compute_reset_wire_layout() {
    using namespace amdgpu;
    expect_u("sizeof(MES_ResetQueue)", sizeof(MES_ResetQueue), 256u);
    expect_u("kResetFlag_reset_queue_only", kResetFlag_reset_queue_only, 1u << 0);
    expect_u("kResetFlag_reset_legacy_gfx", kResetFlag_reset_legacy_gfx, 1u << 3);
    expect_u("kMESQueueType_COMPUTE", kMESQueueType_COMPUTE, 1u);

    MES_ResetQueue pkt;
    std::memset(&pkt, 0xA5, sizeof(pkt));
    constexpr uint32_t kDoorbell = 0x1E0u;
    mes_build_reset_legacy_compute_queue_pkt(pkt, kDoorbell);

    uint32_t words[64] {};
    std::memcpy(words, &pkt, sizeof(words));

    const uint32_t wantHdr = mes_api_header(kMES_API_TYPE_SCHEDULER, MESSchOp::RESET, kMES_API_FRAME_DWORDS);
    expect_u("wire dw0 header", words[0], wantHdr);
    expect_u("wire dw1 flags (reset_queue_only)", words[1], kResetFlag_reset_queue_only);
    expect_u("wire dw2 gang_context_addr lo", words[2], 0u);
    expect_u("wire dw3 gang_context_addr hi", words[3], 0u);
    expect_u("wire dw4 doorbell_offset", words[4], kDoorbell);
    expect_u("wire dw8 queue_type (COMPUTE)", words[8], kMESQueueType_COMPUTE);
    expect_u("legacy gfx pipe_id_lp zeroed", pkt.pipe_id_lp, 0u);
    expect_u("legacy gfx doorbell_offset_lp zeroed", pkt.doorbell_offset_lp, 0u);
    expect_u("legacy gfx mqd_mc_addr_lp zeroed", pkt.mqd_mc_addr_lp, 0u);
    expect_u("legacy gfx wptr_addr_lp zeroed", pkt.wptr_addr_lp, 0u);

    for (size_t i = 0; i < 64; ++i) {
        if (i == 0 || i == 1 || i == 4 || i == 8) continue;
        expect_u("unused reset dword zeroed", words[i], 0u);
    }

    // remove_queue_after_reset requires an acked reset and MES sched version >= 0x5a.
    expect_u("unmap flags sched 0x59",
             mes_remove_after_reset_flags(true, 0x59u),
             kRemoveQueueFlag_unmap_legacy_queue);
    expect_u("unmap flags sched 0x5a",
             mes_remove_after_reset_flags(true, 0x5au),
             kRemoveQueueFlag_unmap_legacy_queue | kRemoveQueueFlag_remove_after_reset);
    expect_u("unmap flags sched 0x1005a masked",
             mes_remove_after_reset_flags(true, 0x1005au),
             kRemoveQueueFlag_unmap_legacy_queue | kRemoveQueueFlag_remove_after_reset);
    expect_u("unmap flags sched 0x10059 masked",
             mes_remove_after_reset_flags(true, 0x10059u),
             kRemoveQueueFlag_unmap_legacy_queue);
    expect_u("unmap flags without acked reset",
             mes_remove_after_reset_flags(false, 0x8bu),
             kRemoveQueueFlag_unmap_legacy_queue);
}

void test_kcq_stall_decision() {
    using namespace rdna4native::g2;
    expect_u("mapped non-WS user session recovers",
             kcq_stall_action_budgeted(true, true, 1u, true, false, false, false, 0u), kStallRecover);
    expect_u("third attempt still recovers",
             kcq_stall_action_budgeted(true, true, 0u, true, false, false, false, 2u), kStallRecover);
    expect_u("fourth attempt exhausts budget -> latch",
             kcq_stall_action_budgeted(true, true, 0u, true, false, false, false, 3u), kStallLatch);
    expect_u("unmapped KCQ -> latch",
             kcq_stall_action_budgeted(false, true, 1u, true, false, false, false, 0u), kStallLatch);
    expect_u("unknown owner -> latch",
             kcq_stall_action_budgeted(true, false, 1u, true, false, false, false, 0u), kStallLatch);
    expect_u("kernel probe owner -> latch",
             kcq_stall_action_budgeted(true, true, kOwnerKernel, true, false, false, false, 0u), kStallLatch);
    expect_u("non-user session -> latch",
             kcq_stall_action_budgeted(true, true, 1u, false, false, false, false, 0u), kStallLatch);
    expect_u("WindowServer session -> latch",
             kcq_stall_action_budgeted(true, true, 0u, true, true, false, false, 0u), kStallLatch);
    expect_u("prior MES timeout -> latch",
             kcq_stall_action_budgeted(true, true, 1u, true, false, true, false, 0u), kStallLatch);
    expect_u("G1 test holding GPU -> latch",
             kcq_stall_action_budgeted(true, true, 1u, true, false, false, true, 0u), kStallLatch);
}

struct FakeKcqEnv {
    bool gfxOffOk = true;
    bool resetOk = true;
    bool mqdOk = true;
    bool remapOk = true;
    bool probeEmitOk = true;
    bool probeRetireOk = true;

    bool locked = false;
    bool poisonedGuilty = false;
    bool ringCleared = false;
    std::vector<std::string> trace;

    bool wake_gfxoff() { trace.push_back("gfxoff"); return gfxOffOk; }
    void lock_kcq() { expect(!locked, "lock not double-acquired"); locked = true; trace.push_back("lock"); }
    void unlock_kcq() { expect(locked, "unlock matches lock"); locked = false; trace.push_back("unlock"); }
    void scrub_and_poison_guilty() {
        expect(locked, "poison under kcq lock");
        poisonedGuilty = true;
        trace.push_back("scrub_poison");
    }
    bool reset_and_unmap() {
        expect(poisonedGuilty, "guilty poisoned BEFORE MES RESET");
        trace.push_back("reset_unmap");
        return resetOk;
    }
    void clear_ring_state() {
        ringCleared = true;
        trace.push_back("clear_ring");
    }
    bool init_mqd() {
        expect(ringCleared, "ring cleared BEFORE MQD init");
        trace.push_back("init_mqd");
        return mqdOk;
    }
    bool remap_queue() { trace.push_back("remap"); return remapOk; }
    bool emit_probe() { trace.push_back("emit_probe"); return probeEmitOk; }
    bool wait_probe() { trace.push_back("wait_probe"); return probeRetireOk; }
};

void test_kcq_recover_state_machine() {
    using namespace rdna4native::g2;
    {
        FakeKcqEnv e;
        const uint32_t out = kcq_recovery_exec(e);
        expect_u("happy path outcome", out, kKcqRecOk);
        expect(!e.locked, "happy path releases lock");
        const std::vector<std::string> want = {
            "gfxoff", "lock", "scrub_poison", "reset_unmap",
            "clear_ring", "init_mqd", "remap", "emit_probe", "wait_probe", "unlock"
        };
        expect(e.trace == want, "happy path executes exact ordered sequence");
    }
    {
        FakeKcqEnv e;
        e.gfxOffOk = false;
        expect_u("gfxoff failure", kcq_recovery_exec(e), kKcqRecGfxOffFailed);
        expect(!e.locked && e.trace.size() == 1 && e.trace[0] == "gfxoff",
               "gfxoff failure stops before lock or MES reset");
    }
    {
        FakeKcqEnv e;
        e.resetOk = false;
        expect_u("MES reset/unmap failure", kcq_recovery_exec(e), kKcqRecResetFailed);
        expect(!e.locked && !e.ringCleared && e.trace.back() == "unlock",
               "reset failure never wipes ring or remaps queue and releases lock");
    }
    {
        FakeKcqEnv e;
        e.mqdOk = false;
        expect_u("MQD init failure", kcq_recovery_exec(e), kKcqRecMqdInitFailed);
        expect(!e.locked && e.trace.size() == 7 && e.trace[5] == "init_mqd" && e.trace[6] == "unlock",
               "MQD init failure never calls ADD_QUEUE remap");
    }
    {
        FakeKcqEnv e;
        e.remapOk = false;
        expect_u("ADD_QUEUE remap failure", kcq_recovery_exec(e), kKcqRecRemapFailed);
        expect(!e.locked && e.trace.size() == 8 && e.trace[6] == "remap" && e.trace[7] == "unlock",
               "remap failure never emits probe");
    }
    {
        FakeKcqEnv e;
        e.probeEmitOk = false;
        expect_u("probe emit failure", kcq_recovery_exec(e), kKcqRecProbeEmitFailed);
        expect(!e.locked && e.trace.size() == 9 && e.trace[7] == "emit_probe" && e.trace[8] == "unlock",
               "probe emit failure never waits");
    }
    {
        FakeKcqEnv e;
        e.probeRetireOk = false;
        expect_u("probe timeout -> fail closed", kcq_recovery_exec(e), kKcqRecProbeTimeout);
        expect(!e.locked && e.trace.size() == 10 && e.trace[8] == "wait_probe" && e.trace[9] == "unlock",
               "probe timeout returns timeout and unlocks");
    }
    expect(kcq_recovery_ok(true, true, true, true, true), "kcq_recovery_ok all true");
    expect(!kcq_recovery_ok(false, true, true, true, true), "kcq_recovery_ok requires reset+unmap");
    expect(!kcq_recovery_ok(true, false, true, true, true), "kcq_recovery_ok requires mqd init");
    expect(!kcq_recovery_ok(true, true, false, true, true), "kcq_recovery_ok requires remap");
    expect(!kcq_recovery_ok(true, true, true, false, true), "kcq_recovery_ok requires probe emit");
    expect(!kcq_recovery_ok(true, true, true, true, false), "kcq_recovery_ok requires probe retire");
}

struct KcqSession {
    bool open = false;
    bool hello = false;
    bool ws = false;
    bool poisoned = false;
    uint32_t id = 0;
    uint64_t emittedKcq = 0;
};

struct KcqModel {
    KcqSession sess[rdna4native::g2::kMaxSessions] {};
    rdna4native::g2::OwnerLog kcqOwners {};
    uint64_t kcqEmitted = 0;
    uint64_t kcqRetired = 0;
    uint64_t gfxEmitted = 0;
    uint64_t gfxRetired = 0;
    uint64_t attempts = 0;
    uint64_t collateralTotal = 0;
    bool kcqMapped = true;
    bool mesTimedOut = false;
    bool g1Holds = false;
    bool globalHung = false;

    void open(uint32_t slot, uint32_t id, bool ws) {
        sess[slot] = KcqSession{ true, true, ws, false, id, 0ull };
    }

    uint64_t submit_kcq(uint32_t slot) {
        if (globalHung || sess[slot].poisoned) return 0ull;
        const uint64_t seq = ++kcqEmitted;
        rdna4native::g2::owner_note(kcqOwners, seq, static_cast<uint8_t>(slot), sess[slot].id, seq * 12u, 9u);
        sess[slot].emittedKcq = seq;
        return seq;
    }

    uint32_t stall(bool resetOk = true, bool probeRetires = true) {
        using namespace rdna4native::g2;
        const Guilty g = guilty_of(kcqOwners, kcqRetired, kcqEmitted);
        const bool user = g.known && g.slot < kMaxSessions && sess[g.slot].open &&
                          sess[g.slot].id == g.sessId && sess[g.slot].hello;
        const bool ws = user && sess[g.slot].ws;
        const uint32_t act = kcq_stall_action_budgeted(kcqMapped, g.known, g.slot, user, ws,
                                                       mesTimedOut, g1Holds, attempts);
        if (act == kStallRecover) {
            FakeKcqEnv env;
            env.resetOk = resetOk;
            env.probeRetireOk = probeRetires;
            sess[g.slot].poisoned = true;
            ++attempts;
            const uint64_t emAt = kcqEmitted;
            if (kcq_recovery_exec(env) == kKcqRecOk) {
                collateralTotal += collateral(g.seq, emAt);
                const uint64_t probe = emAt + 1ull;
                kcqEmitted = probe;
                owner_note(kcqOwners, probe, kOwnerKernel, 0u, 0u, 0u);
                kcqRetired = probe;
                return kStallRecover;
            }
            if (!resetOk) kcqMapped = false;
        }
        globalHung = true;
        return kStallLatch;
    }
};

void test_kcq_isolation_and_budget() {
    using namespace rdna4native::g2;
    // Guilty compute session poisoned while WindowServer (GFX) and healthy compute session continue.
    {
        KcqModel m;
        m.open(0, 1, true);   // WindowServer
        m.open(1, 2, false);  // compute offender
        m.open(2, 3, false);  // healthy compute peer
        m.gfxEmitted = 10; m.gfxRetired = 10;

        const uint64_t badSeq = m.submit_kcq(1);
        const uint64_t peerSeq = m.submit_kcq(2);
        expect(badSeq == 1 && peerSeq == 2, "two interleaved KCQ submits");

        expect_u("stall recovers hung compute session", m.stall(true, true), kStallRecover);
        expect(!m.globalHung, "global GPU HUNG stays clear");
        expect(m.sess[1].poisoned, "guilty compute session is poisoned");
        expect(!m.sess[0].poisoned && !m.sess[2].poisoned, "WindowServer and healthy peer stay unpoisoned");
        expect_u("poisoned session gate returns Aborted", poison_rc(m.sess[1].poisoned), kAborted);
        expect_u("poisoned session QUERY_STATE2 reports RESET|GUILTY",
                 ctx_state2(m.globalHung, m.sess[1].poisoned),
                 static_cast<uint64_t>(RDNA4N_CTX_QUERY2_RESET | RDNA4N_CTX_QUERY2_GUILTY));
        expect_u("healthy session QUERY_STATE2 stays clear",
                 ctx_state2(m.globalHung, m.sess[2].poisoned), 0ull);
        expect_u("collateral submission counted", m.collateralTotal, 1ull);
        expect(m.submit_kcq(1) == 0ull, "poisoned session refused new KCQ submit");
        expect(m.submit_kcq(2) == 4ull, "healthy session continues submitting on KCQ after recovery");
    }

    // Budget exhaustion: 3 KCQ recoveries succeed, 4th latches global GPU HUNG fail-closed.
    {
        KcqModel m;
        m.open(0, 1, true);
        uint32_t recovered = 0;
        for (uint32_t i = 1; i <= 4; ++i) {
            m.open(i, 100u + i, false);
            const uint64_t seq = m.submit_kcq(i);
            m.kcqRetired = seq - 1u;
            if (m.stall(true, true) == kStallRecover) ++recovered;
        }
        expect_u("3 recoveries succeed before budget cap", recovered, 3u);
        expect_u("attempts tracked at 3", m.attempts, 3u);
        expect(m.globalHung, "4th KCQ hang latches global GPU HUNG");
    }

    // Fail-closed fallback when MES reset fails or post-reset probe times out.
    {
        KcqModel m;
        m.open(1, 2, false);
        (void)m.submit_kcq(1);
        expect_u("MES reset failure latches global GPU HUNG", m.stall(false, true), kStallLatch);
        expect(m.globalHung, "global GPU HUNG latched on reset failure");
    }
    {
        KcqModel m;
        m.open(1, 2, false);
        (void)m.submit_kcq(1);
        expect_u("probe timeout latches global GPU HUNG", m.stall(true, false), kStallLatch);
        expect(m.globalHung, "global GPU HUNG latched on probe timeout");
    }
}

} // namespace

int main() {
    test_mes_compute_reset_wire_layout();
    test_kcq_stall_decision();
    test_kcq_recover_state_machine();
    test_kcq_isolation_and_budget();
    std::printf("garnet_kcq_reset: %d checks, %d failed\n", gRun, gFail);
    return gFail == 0 ? 0 : 1;
}
