// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#include <cassert>
#include <cstdio>

#include "../src/amd/mes_kern_gfx_pure.h"
#include "../src/amd/garnet_gfxoff_pure.h"

int main() {
    using namespace amdgpu::mes_kern_gfx;

    // 1. Per-session dynamic MES GFX queue allocation (VMID 1..7) excludes WindowServer (VMID 8).
    Manager mgr {};
    constexpr uint64_t kParkPa = 0x1000000ull;
    mgr.init(kParkPa, true);

    assert(mgr.alloc_session(0u, 10u, 0x2000000ull, /*isWs=*/true) == -1);
    const int32_t q1 = mgr.alloc_session(1u, 101u, 0x3000000ull, false, 0x100ull);
    const int32_t q2 = mgr.alloc_session(2u, 102u, 0x4000000ull, false, 0x200ull);
    assert(q1 >= 0 && q2 >= 0 && q1 != q2);
    assert(mgr.slots[q1].doorbellOffset == 0x100ull && mgr.slots[q2].doorbellOffset == 0x200ull);
    assert(!mgr.any_in_flight());
    assert(mgr.mapped_count() == 0u);

    // 2. Lazy ADD_QUEUE on submit; idle mapped queues do NOT report busy (GFXOFF unblocked).
    uint32_t addCalls = 0u, remCalls = 0u;
    assert(mgr.ensure_mapped_for_submit(static_cast<uint32_t>(q1),
        [&](uint32_t, uint64_t, uint64_t) { ++addCalls; return true; }));
    assert(addCalls == 1u && mgr.mapped_count() == 1u);
    assert(!mgr.any_in_flight()); // swWptr == hwRptr and emitted == retired

    // In-flight work marks busy and blocks idle unmap.
    mgr.slots[q1].emittedSeq = 1ull;
    assert(mgr.any_in_flight());
    assert(!mgr.unmap_idle_for_gfxoff([&](uint32_t, uint64_t) { ++remCalls; return true; }));
    assert(remCalls == 0u);

    // Once retired, idle unmap removes queue so PPSMC::AllowGfxOff can proceed.
    mgr.slots[q1].retiredSeq = 1ull;
    assert(!mgr.any_in_flight());
    assert(mgr.unmap_idle_for_gfxoff([&](uint32_t, uint64_t) { ++remCalls; return true; }));
    assert(remCalls == 1u && mgr.mapped_count() == 0u);

    // 3. Single-queue timeout isolation: resets ONLY q1, parks on gParkRootPa, peers untouched.
    assert(mgr.ensure_mapped_for_submit(static_cast<uint32_t>(q1),
        [&](uint32_t, uint64_t, uint64_t) { return true; }));
    assert(mgr.ensure_mapped_for_submit(static_cast<uint32_t>(q2),
        [&](uint32_t, uint64_t, uint64_t) { return true; }));
    const auto disp = mgr.handle_timeout(
        static_cast<uint32_t>(q1),
        [](uint32_t, uint64_t) { return true; },
        [](uint32_t, uint64_t) { return true; });
    assert(disp == ResetDisposition::IsolatedQueueReset);
    assert(mgr.slots[q1].ptRootPa == kParkPa);
    assert(mgr.slots[q1].state == QueueState::Parked);
    assert(mgr.session_affected_by_reset(101u));
    assert(!mgr.session_affected_by_reset(102u));
    assert(mgr.slots[q2].state == QueueState::Mapped);

    // Reset failure or remove failure falls back to global recovery without parking.
    const auto dispFail = mgr.handle_timeout(
        static_cast<uint32_t>(q2),
        [](uint32_t, uint64_t) { return false; },
        [](uint32_t, uint64_t) { return true; });
    assert(dispFail == ResetDisposition::GlobalRecovery);
    const auto dispRemFail = mgr.handle_timeout(
        static_cast<uint32_t>(q2),
        [](uint32_t, uint64_t) { return true; },
        [](uint32_t, uint64_t) { return false; });
    assert(dispRemFail == ResetDisposition::GlobalRecovery);
    assert(mgr.slots[q2].state == QueueState::Mapped && !mgr.session_affected_by_reset(102u));

    // 4. S3/RunPM quiesce keeps Mapped when removeFn fails; succeeds when removeFn returns true.
    assert(mgr.quiesce_for_sleep([](uint32_t, uint64_t) { return false; }) == 0u);
    assert(mgr.slots[q2].state == QueueState::Mapped && mgr.mapped_count() == 1u);
    const uint32_t unmapped = mgr.quiesce_for_sleep([](uint32_t, uint64_t) { return true; });
    assert(unmapped == 1u && mgr.mapped_count() == 0u);
    assert(!mgr.ensure_mapped_for_submit(static_cast<uint32_t>(q2),
        [](uint32_t, uint64_t, uint64_t) { return true; })); // suspended
    mgr.resume_from_sleep();
    assert(mgr.ensure_mapped_for_submit(static_cast<uint32_t>(q2),
        [](uint32_t, uint64_t, uint64_t) { return true; }));
    assert(mgr.mapped_count() == 1u);

    // 5. free_session refuses Mapped without removeFn; unmaps & clears cleanly with removeFn.
    assert(!mgr.free_session(static_cast<uint32_t>(q2)));
    assert(mgr.slots[q2].state == QueueState::Mapped);
    assert(!mgr.free_session(static_cast<uint32_t>(q2), [](uint32_t, uint64_t) { return false; }));
    assert(mgr.slots[q2].state == QueueState::Mapped);
    uint64_t freedDoorbell = 0ull;
    assert(mgr.free_session(static_cast<uint32_t>(q2), [&](uint32_t, uint64_t db) { freedDoorbell = db; return true; }));
    assert(freedDoorbell == 0x200ull && mgr.slots[q2].state == QueueState::Free && mgr.mapped_count() == 0u);
    assert(mgr.free_session(static_cast<uint32_t>(q1))); // Parked -> free without removeFn
    assert(mgr.slots[q1].state == QueueState::Free);

    // 6. Guarded GFXOFF defaults ON (garnet-gfxoff=0 disables), aligned with rdna4pwr::gfxoff_opt_in.
    assert(rdna4gfxoff::gfxoff_hw_opt_in(false, 0u));
    assert(rdna4gfxoff::gfxoff_hw_opt_in(false, 1u));
    assert(!rdna4gfxoff::gfxoff_hw_opt_in(true, 0u));
    assert(rdna4gfxoff::gfxoff_hw_opt_in(true, 1u));
    assert(rdna4gfxoff::gfxoff_hw_opt_in(true, 2u));

    std::printf("mes_kern_gfx_test PASS\n");
    return 0;
}
