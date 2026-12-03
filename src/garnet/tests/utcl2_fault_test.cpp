// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#include "amd/utcl2_fault_pure.h"
#include "amd/rdna4_vmid_pool.h"

#include <cstdint>
#include <cstdio>

namespace {

int gChecks = 0;
int gFail   = 0;

void expect(bool cond, const char *msg) {
    ++gChecks;
    if (!cond) {
        ++gFail;
        std::printf("FAIL: %s\n", msg);
    }
}

void make_raw_iv(uint32_t dw[8],
                 uint32_t clientId,
                 uint32_t srcId,
                 uint32_t ringId,
                 uint32_t vmid,
                 uint32_t vmidSrc,
                 uint64_t ts,
                 uint32_t pasid,
                 uint32_t nodeId,
                 uint64_t faultAddr,
                 bool retry,
                 bool rw,
                 uint8_t prot,
                 uint8_t subClient,
                 bool fed) {
    dw[0] = (clientId & 0xFFu) |
            ((srcId & 0xFFu) << 8) |
            ((ringId & 0xFFu) << 16) |
            ((vmid & 0x0Fu) << 24) |
            ((vmidSrc & 0x01u) << 31);
    dw[1] = static_cast<uint32_t>(ts & 0xFFFFFFFFull);
    dw[2] = static_cast<uint32_t>((ts >> 32) & 0xFFFFull);
    dw[3] = (pasid & 0xFFFFu) | ((nodeId & 0xFFu) << 16);
    dw[4] = static_cast<uint32_t>((faultAddr >> 12) & 0xFFFFFFFFull);
    dw[5] = static_cast<uint32_t>((faultAddr >> 44) & 0x0Fu) |
            (retry ? (1u << 4) : 0u) |
            (rw ? (1u << 5) : 0u) |
            (static_cast<uint32_t>(prot) << 8) |
            (static_cast<uint32_t>(subClient) << 16) |
            (fed ? (1u << 24) : 0u);
    dw[6] = 0u;
    dw[7] = 0u;
}

void test_packet_decode_and_reject() {
    uint32_t dw[8] {};
    const uint64_t va = 0x0000ABC123456000ull;
    const uint64_t ts = 0x0000123456789ABCull;
    make_raw_iv(dw, rdna4utcl2::kIhClientUtcl2, rdna4utcl2::kIhSrcVmFault,
                2u, 11u, rdna4utcl2::kVmidSrcGfxHub, ts, 0x4210u, 3u,
                va, true, true, 0x29u, 0x0Eu, false);

    rdna4utcl2::Utcl2FaultPacket pkt {};
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "valid UTCL2 IH packet decodes");
    expect(pkt.valid, "decoded packet marked valid");
    expect(pkt.clientId == rdna4utcl2::kIhClientUtcl2, "client_id decoded");
    expect(pkt.srcId == rdna4utcl2::kIhSrcVmFault, "src_id decoded");
    expect(pkt.ringId == 2u, "ring_id decoded");
    expect(pkt.vmid == 11u, "vmid decoded");
    expect(pkt.vmidSrc == rdna4utcl2::kVmidSrcGfxHub, "vmid_src decoded");
    expect(pkt.timestamp == ts, "48-bit timestamp decoded");
    expect(pkt.pasid == 0x4210u, "pasid decoded");
    expect(pkt.nodeId == 3u, "node_id decoded");
    expect(pkt.addr == va, "48-bit page-aligned fault VA decoded");
    expect(pkt.retry && pkt.rw && !pkt.fed, "retry/rw/fed flags decoded");
    expect(pkt.prot == 0x29u && pkt.subClientId == 0x0Eu, "prot and subClientId decoded");

    // Non-zero src_id or non-VM client must fail closed.
    make_raw_iv(dw, rdna4utcl2::kIhClientUtcl2, 181u, 0u, 9u, 0u, 0ull, 0u, 0u, va, false, false, 0u, 0u, false);
    expect(!rdna4utcl2::decode_ih_fault_raw(dw, &pkt) && !pkt.valid, "non-fault src_id rejected");

    make_raw_iv(dw, 0x14u, 0u, 0u, 9u, 0u, 0ull, 0u, 0u, va, false, false, 0u, 0u, false);
    expect(!rdna4utcl2::decode_ih_fault_raw(dw, &pkt) && !pkt.valid, "DCE client rejected");

    expect(!rdna4utcl2::decode_ih_fault_raw(nullptr, &pkt), "null raw packet rejected");
    expect(!rdna4utcl2::decode_ih_fault_raw(dw, nullptr), "null output rejected");
}

void test_single_vmid_quarantine_vs_vmid0_escalation() {
    uint32_t dw[8] {};
    rdna4utcl2::Utcl2FaultPacket pkt {};

    // 1. User VMID 10 page fault with healthy rings -> quarantine ONLY VMID 10 (no reset, no full hang).
    make_raw_iv(dw, rdna4utcl2::kIhClientGfx, 0u, 0u, 10u, 0u, 100ull, 77u, 0u,
                0x0000001000004000ull, false, true, 0x05u, 0x01u, false);
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "user VMID 10 packet decodes");

    rdna4utcl2::FaultContext ctx {};
    ctx.ownerFound   = true;
    ctx.mesAvailable = true;
    auto d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::QuarantineVmidOnly, "healthy rings isolate single VMID without reset");
    expect(d.parkVmidRoot && d.markSessionFaulted && d.clearVmFaultRegs, "quarantine parks root, faults session, clears regs");

    // Duplicate fault on already-quarantined VMID with healthy rings is ignored after clearing regs.
    ctx.alreadyQuarantined = true;
    d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::Ignore && d.clearVmFaultRegs, "duplicate fault on quarantined VMID ignored");

    // 2. Stalled GFX ring on user VMID 10 -> targeted KGQ reset.
    ctx.alreadyQuarantined = false;
    ctx.gfxRingStalled = true;
    d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::QuarantineAndResetGfx, "stalled GFX ring triggers targeted KGQ reset");

    // 3. Stalled KCQ ring on user VMID 10 -> targeted KCQ reset.
    ctx.gfxRingStalled = false;
    ctx.kcqRingStalled = true;
    d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::QuarantineAndResetKcq, "stalled KCQ ring triggers targeted KCQ reset");

    // 4. Exhausted recovery budget fails closed to full hang.
    ctx.kcqRecoveryAttempts = 3ull;
    ctx.maxRecoveries = 3ull;
    d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::EscalateFullHang &&
               d.escalationReason == rdna4utcl2::EscalationReason::RecoveryBudgetExhausted,
           "exhausted recovery budget escalates fail-closed");

    // 5. WindowServer stalled on VMID 8 fails closed.
    ctx.kcqRecoveryAttempts = 0ull;
    ctx.ownerIsWs = true;
    d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::EscalateFullHang &&
               d.escalationReason == rdna4utcl2::EscalationReason::WindowServerStalled,
           "stalled WindowServer fails closed");

    // 6. VMID 0 (kernel fault) ALWAYS escalates immediately, even if rings are not stalled.
    make_raw_iv(dw, rdna4utcl2::kIhClientUtcl2, 0u, 0u, 0u, 0u, 200ull, 0u, 0u,
                0x0000000000200000ull, false, false, 0x01u, 0x00u, false);
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "VMID 0 fault packet decodes");
    ctx = rdna4utcl2::FaultContext{};
    ctx.mesAvailable = true;
    d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::EscalateFullHang &&
               d.escalationReason == rdna4utcl2::EscalationReason::KernelVmid0,
           "VMID 0 kernel fault always escalates to full recovery");

    // 7. MES-reserved VMID 3 fails closed.
    make_raw_iv(dw, rdna4utcl2::kIhClientVmc, 0u, 0u, 3u, 1u, 300ull, 0u, 0u,
                0x0000000000400000ull, false, false, 0x02u, 0x00u, false);
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "reserved VMID 3 packet decodes");
    d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::EscalateFullHang &&
               d.escalationReason == rdna4utcl2::EscalationReason::ReservedMesVmid,
           "MES-reserved VMID escalates fail-closed");

    // 8. Fatal error detected (FED) on any user VMID fails closed.
    make_raw_iv(dw, rdna4utcl2::kIhClientUtcl2, 0u, 0u, 12u, 0u, 400ull, 5u, 0u,
                0x0000000000800000ull, false, true, 0xFFu, 0x00u, true);
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "FED packet decodes");
    d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::EscalateFullHang &&
               d.escalationReason == rdna4utcl2::EscalationReason::FatalErrorDetected,
           "FED fatal hardware error escalates fail-closed");
}

struct MockFenceEnv {
    uint64_t retired[rdna4vmid::kMaxDomains] {};
};

bool mock_fence_reached(void *ctx, uint32_t domain, uint64_t seq) {
    const auto *env = static_cast<const MockFenceEnv *>(ctx);
    return domain < rdna4vmid::kMaxDomains && env->retired[domain] >= seq;
}

void test_non_faulted_survival_and_vmid_reclaim() {
    MockFenceEnv env {};
    rdna4vmid::Pool pool;
    // Reserve VMIDs 1..8 (MES 1..7 + WS 8), leaving pooled user VMIDs 9..15.
    pool.init(&mock_fence_reached, &env, 0x01FEu, nullptr);

    const uintptr_t sessA = 0x1001u;
    const uintptr_t sessB = 0x2002u;
    const uintptr_t sessC = 0x3003u;
    rdna4vmid::Grant gA {}, gB {}, gC {};

    expect(pool.grab(sessA, 0xAA000ull, 1u, gA) == rdna4vmid::Result::Ok && gA.vmid == 9u,
           "session A gets VMID 9");
    expect(pool.flushComplete(sessA, gA.vmid, gA.flushSeq), "session A flush complete");
    expect(pool.grab(sessB, 0xBB000ull, 1u, gB) == rdna4vmid::Result::Ok && gB.vmid == 10u,
           "session B gets VMID 10");
    expect(pool.flushComplete(sessB, gB.vmid, gB.flushSeq), "session B flush complete");

    // Fault only session A on VMID 9 while GFX seq 42 and KCQ seq 7 are in flight.
    uint32_t dw[8] {};
    make_raw_iv(dw, rdna4utcl2::kIhClientUtcl2, 0u, 0u, gA.vmid, 0u, 999ull, 12u, 0u,
                0x0000000100001000ull, false, true, 0x11u, 0x04u, false);
    rdna4utcl2::Utcl2FaultPacket pkt {};
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "session A fault packet decodes");

    rdna4utcl2::VmidQuarantineTable qtbl {};
    expect(qtbl.mark_quarantined(gA.vmid, 1u, 101u, pkt, 42ull, 7ull, 5000ull),
           "VMID 9 newly quarantined");
    expect(pool.quarantine(sessA, gA.vmid), "VMID 9 quarantined in pool");
    expect(pool.isQuarantined(gA.vmid) && qtbl.is_quarantined(gA.vmid), "VMID 9 quarantined in both tables");

    // Non-faulted session B on VMID 10 continues undisturbed.
    rdna4vmid::Grant gB2 {};
    expect(pool.grab(sessB, 0xBB000ull, 1u, gB2) == rdna4vmid::Result::Ok &&
               gB2.vmid == 10u && !gB2.rebind && !qtbl.is_quarantined(10u),
           "non-faulted session B survives undisturbed on VMID 10");

    // Cannot reclaim VMID 9 before rings drain or while session is still bound.
    expect(!qtbl.can_reclaim(9u, 41ull, 7ull, true), "reclaim blocked while GFX drain seq unretired");
    expect(!qtbl.can_reclaim(9u, 42ull, 6ull, true), "reclaim blocked while KCQ drain seq unretired");
    expect(!qtbl.can_reclaim(9u, 42ull, 7ull, false), "reclaim blocked while session still bound");
    expect(!qtbl.reclaim(9u, 41ull, 7ull, true), "reclaim() refuses undrained VMID");

    // Once GFX/KCQ drain and session A unbinds, VMID 9 reclaims cleanly and is reusable.
    expect(qtbl.reclaim(9u, 42ull, 7ull, true), "reclaim succeeds after drain + unbind");
    expect(!qtbl.is_quarantined(9u) && qtbl.totalReclaims == 1ull, "quarantine table cleared & counted");
    expect(pool.reclaimQuarantined(9u), "pool reclaims quarantined VMID 9");
    expect(!pool.isQuarantined(9u) && pool.stats().reclaims == 1u, "pool clears quarantine flag");

    // New session C can now reuse reclaimed VMID 9 cleanly.
    expect(pool.grab(sessC, 0xCC000ull, 1u, gC) == rdna4vmid::Result::Ok && gC.vmid == 9u && gC.rebind,
           "reclaimed VMID 9 cleanly reused by new session C");
}

} // namespace

int main() {
    test_packet_decode_and_reject();
    test_single_vmid_quarantine_vs_vmid0_escalation();
    test_non_faulted_survival_and_vmid_reclaim();

    if (gFail != 0) {
        std::printf("utcl2_fault_test: %d/%d FAILED\n", gFail, gChecks);
        return 1;
    }
    std::printf("utcl2_fault_test: ALL PASS (%d checks)\n", gChecks);
    return 0;
}
