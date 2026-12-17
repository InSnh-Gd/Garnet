#include <cstdint>
#include <cstdio>
#include <cstring>

#include "garnet_baco_pure.h"
#include "garnet_s3_driver_pure.h"

namespace {

int gRun = 0;
int gFail = 0;

void expect(bool ok, const char *what) {
    ++gRun;
    if (!ok) {
        ++gFail;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

void expect_u32(const char *what, uint32_t got, uint32_t want) {
    ++gRun;
    if (got != want) {
        ++gFail;
        std::fprintf(stderr, "FAIL: %s: got %#x want %#x\n", what, got, want);
    }
}

garnet_baco::EntryGateInput make_ready_input(uint32_t caps = garnet_baco::kPpPlatformCapBaco | garnet_baco::kPpPlatformCapMaco) {
    garnet_baco::EntryGateInput in {};
    in.runpmOptIn = true;
    in.ppPlatformCaps = caps;
    in.activeDisplayCount = 0u;
    in.liveUserBar0MmapCount = 0u;
    in.inFlightSubmits = 0u;
    in.pendingWorkCount = 0u;
    in.audioState = garnet_baco::AudioFuncState::PresentD3Hot;
    in.idleElapsedMs = garnet_baco::kDefaultIdleThresholdMs;
    in.idleThresholdMs = garnet_baco::kDefaultIdleThresholdMs;
    in.quarantined = false;
    return in;
}

void test_boot_arg_and_bamaco_vs_baco_selection() {
    using namespace garnet_baco;

    expect(!runpm_boot_enabled(false, 0u), "garnet-runpm absent defaults OFF");
    expect(!runpm_boot_enabled(false, 1u), "garnet-runpm absent ignores stale value");
    expect(!runpm_boot_enabled(true, 0u), "garnet-runpm=0 stays OFF");
    expect(!runpm_boot_enabled(true, 2u), "garnet-runpm=2 rejected (only =1 enables)");
    expect(runpm_boot_enabled(true, 1u), "garnet-runpm=1 enables runtime PM");

    // Disabled opt-in always yields Disabled regardless of SMU caps.
    expect(select_runpm_mode(false, kPpPlatformCapBaco | kPpPlatformCapMaco) == RunPmMode::Disabled,
           "opt-in OFF yields Disabled");

    // BAMACO preferred over BACO when both bits are set.
    const auto bamaco = select_runpm_mode(true, kPpPlatformCapBaco | kPpPlatformCapMaco);
    expect(bamaco == RunPmMode::Bamaco && !mode_requires_vram_eviction(bamaco),
           "BACO+MACO prefers BAMACO with zero host VRAM eviction");

    // BACO fallback when only BACO is set.
    const auto baco = select_runpm_mode(true, kPpPlatformCapBaco);
    expect(baco == RunPmMode::Baco && mode_requires_vram_eviction(baco),
           "BACO-only falls back to BACO requiring VRAM eviction");

    // MACO without BACO fails closed to Unsupported (MACO extends BACO circuitry).
    expect(select_runpm_mode(true, kPpPlatformCapMaco) == RunPmMode::Unsupported,
           "MACO without BACO fails closed to Unsupported");
    expect(select_runpm_mode(true, 0u) == RunPmMode::Unsupported,
           "neither BACO nor MACO fails closed to Unsupported");
}

void test_func1_audio_interlock_and_mmap_counters() {
    using namespace garnet_baco;

    expect(classify_audio_func(false, 0u, 0u, false, 0u) == AudioFuncState::Absent,
           "absent Func 1 audio classified Absent");
    expect(audio_allows_d3(AudioFuncState::Absent), "absent Func 1 audio allows D3");

    expect(classify_audio_func(true, kAmdVendorId, kRdna4HdaDeviceId, true, 0x0003u) == AudioFuncState::PresentD3Hot,
           "Func 1 1002:AB40 PMCSR=D3hot classified PresentD3Hot");
    expect(audio_allows_d3(AudioFuncState::PresentD3Hot), "Func 1 D3hot allows D3");

    // D0, D1, D2 all block BACO/BAMACO.
    const uint16_t awakeStates[] = { 0u, 1u, 2u };
    for (uint16_t st : awakeStates) {
        const auto s = classify_audio_func(true, kAmdVendorId, kRdna4HdaDeviceId, true, st);
        expect(s == AudioFuncState::PresentAwake && !audio_allows_d3(s),
               "Func 1 audio in D0/D1/D2 blocks D3");
    }

    // Missing PM cap or 0xFFFF config readback fails closed.
    expect(!audio_allows_d3(classify_audio_func(true, kAmdVendorId, kRdna4HdaDeviceId, false, 0x0003u)),
           "missing PM cap on Func 1 fails closed");
    expect(!audio_allows_d3(classify_audio_func(true, 0xFFFFu, 0xFFFFu, true, 0x0003u)),
           "unreadable Func 1 vendor/device fails closed");
    expect(!audio_allows_d3(classify_audio_func(true, kAmdVendorId, kRdna4HdaDeviceId, true, 0xFFFFu)),
           "unreadable Func 1 PMCSR 0xFFFF fails closed");

    // Overflow/underflow-safe BAR0 mmap refcount.
    uint32_t mmaps = 0u;
    expect(!bar0_mmap_release(mmaps) && mmaps == 0u, "release at 0 refuses underflow");
    expect(bar0_mmap_acquire(mmaps) && mmaps == 1u, "acquire increments to 1");
    expect(bar0_mmap_release(mmaps) && mmaps == 0u, "release decrements to 0");
    mmaps = UINT32_MAX;
    expect(!bar0_mmap_acquire(mmaps) && mmaps == UINT32_MAX, "acquire at UINT32_MAX refuses wrap");
}

void test_four_way_entry_gate_blockers() {
    using namespace garnet_baco;

    // 1. All 4 invariants clean + BAMACO -> allowed.
    {
        const auto res = eval_entry_gate(make_ready_input());
        expect(res.allowed && res.selectedMode == RunPmMode::Bamaco && res.blockerMask == kBlockNone,
               "all 4 invariants satisfied allows BAMACO");
    }

    // 2. Absent Func 1 audio + BACO-only -> allowed in BACO mode.
    {
        auto in = make_ready_input(kPpPlatformCapBaco);
        in.audioState = AudioFuncState::Absent;
        const auto res = eval_entry_gate(in);
        expect(res.allowed && res.selectedMode == RunPmMode::Baco && res.blockerMask == kBlockNone,
               "absent Func 1 audio + BACO cap allows BACO");
    }

    // 3. Individual blocker isolation (each single violation blocks with exact bit).
    {
        auto in = make_ready_input();
        in.runpmOptIn = false;
        const auto r = eval_entry_gate(in);
        expect(!r.allowed && r.blockerMask == kBlockRunPmDisabled, "opt-in OFF sets kBlockRunPmDisabled");
    }
    {
        auto in = make_ready_input(0u);
        const auto r = eval_entry_gate(in);
        expect(!r.allowed && r.blockerMask == kBlockModeUnsupported, "no SMU cap sets kBlockModeUnsupported");
    }
    {
        auto in = make_ready_input();
        in.activeDisplayCount = 1u;
        const auto r = eval_entry_gate(in);
        expect(!r.allowed && r.blockerMask == kBlockActiveDisplay, "active display sets kBlockActiveDisplay");
    }
    {
        auto in = make_ready_input();
        in.liveUserBar0MmapCount = 2u;
        const auto r = eval_entry_gate(in);
        expect(!r.allowed && r.blockerMask == kBlockLiveBar0Mmap, "live BAR0 mmap sets kBlockLiveBar0Mmap");
    }
    {
        auto in = make_ready_input();
        in.inFlightSubmits = 1u;
        const auto r = eval_entry_gate(in);
        expect(!r.allowed && r.blockerMask == kBlockBusyWork, "in-flight submit sets kBlockBusyWork");
    }
    {
        auto in = make_ready_input();
        in.pendingWorkCount = 3u;
        const auto r = eval_entry_gate(in);
        expect(!r.allowed && r.blockerMask == kBlockBusyWork, "pending work sets kBlockBusyWork");
    }
    {
        auto in = make_ready_input();
        in.audioState = AudioFuncState::PresentAwake;
        const auto r = eval_entry_gate(in);
        expect(!r.allowed && r.blockerMask == kBlockAudioNotD3, "Func 1 D0 audio sets kBlockAudioNotD3");
    }
    {
        auto in = make_ready_input();
        in.idleElapsedMs = in.idleThresholdMs - 1ull;
        const auto r = eval_entry_gate(in);
        expect(!r.allowed && r.blockerMask == kBlockIdleNotElapsed, "idle hysteresis boundary blocks");
    }
    {
        auto in = make_ready_input();
        in.quarantined = true;
        const auto r = eval_entry_gate(in);
        expect(!r.allowed && r.blockerMask == kBlockQuarantined, "quarantined sets kBlockQuarantined");
    }

    // 4. Simultaneous violations report ALL active blocker bits together.
    {
        EntryGateInput in {};
        in.runpmOptIn = true;
        in.ppPlatformCaps = 0u;
        in.activeDisplayCount = 2u;
        in.liveUserBar0MmapCount = 4u;
        in.inFlightSubmits = 1u;
        in.audioState = AudioFuncState::PresentAwake;
        in.idleElapsedMs = 100ull;
        in.idleThresholdMs = 5000ull;
        in.quarantined = true;
        const auto r = eval_entry_gate(in);
        const uint32_t expected = kBlockModeUnsupported | kBlockQuarantined | kBlockActiveDisplay |
                                  kBlockLiveBar0Mmap | kBlockBusyWork | kBlockAudioNotD3 | kBlockIdleNotElapsed;
        expect(!r.allowed, "combined blockers deny entry");
        expect_u32("combined blocker bitmask reports every active blocker", r.blockerMask, expected);
        expect(std::strcmp(primary_blocker_name(r.blockerMask), "quarantined") == 0,
               "primary blocker prioritizes quarantined");
    }
}

void test_runtime_wake_barrier_and_concurrency() {
    using namespace garnet_baco;

    // 1. Active client prevents D3 entry; releasing allows Active -> EnteringD3 -> D3Baco.
    {
        RuntimePmBarrier b {};
        expect(b.acquire_client() == AcquireAction::Proceed && b.activeRefs == 1u,
               "acquire in Active increments activeRefs");
        uint32_t blockers = 0u;
        expect(!b.try_begin_enter_d3(make_ready_input(), &blockers) && (blockers & kBlockBusyWork) != 0u,
               "active client ref blocks D3 entry");
        expect(b.release_client() && b.activeRefs == 0u, "release returns activeRefs to 0");
        expect(!b.release_client(), "extra release refused without wrap");

        expect(b.try_begin_enter_d3(make_ready_input(), &blockers) && blockers == kBlockNone,
               "try_begin_enter_d3 succeeds when idle");
        expect(b.state == RuntimePmState::EnteringD3 && b.activeMode == RunPmMode::Bamaco,
               "entered EnteringD3 with BAMACO");
        expect(!b.finish_enter_d3() && b.state == RuntimePmState::D3Baco && b.enterCount == 1u,
               "committed D3Baco with zero queued waiters");

        // Concurrent wake: 3 clients arrive simultaneously while in D3Baco.
        // Client 1 becomes sole wake leader; Clients 2 and 3 serialize as WaitForWake.
        expect(b.acquire_client() == AcquireAction::TriggerWake && b.state == RuntimePmState::Waking && b.wakeLeaderActive,
               "first concurrent client becomes wake leader");
        expect(b.acquire_client() == AcquireAction::WaitForWake && b.waitingClients == 1u,
               "second concurrent client waits for wake");
        expect(b.acquire_client() == AcquireAction::WaitForWake && b.waitingClients == 2u,
               "third concurrent client waits for wake");

        // Cannot re-enter D3 while Waking.
        expect(!b.try_begin_enter_d3(make_ready_input(), &blockers), "D3 entry refused while Waking");

        // Leader finishes hardware wake -> atomically takes 1 activeRef, wakes 2 waiters.
        expect_u32("finish_wake returns waiter count", b.finish_wake(true), 2u);
        expect(b.state == RuntimePmState::Active && b.activeRefs == 1u && b.wakeCount == 1u && !b.wakeLeaderActive,
               "wake leader holds 1 activeRef protecting against immediate re-suspend");

        // Waiters retry after CV wakeup and both proceed cleanly.
        expect(b.retry_after_wait() == AcquireAction::Proceed && b.waitingClients == 1u && b.activeRefs == 2u,
               "waiter 2 proceeds after wake");
        expect(b.retry_after_wait() == AcquireAction::Proceed && b.waitingClients == 0u && b.activeRefs == 3u,
               "waiter 3 proceeds after wake");

        expect(b.release_client() && b.release_client() && b.release_client() && b.activeRefs == 0u,
               "all 3 clients release cleanly");
    }

    // 2. Client arriving during EnteringD3 -> abort path (before ArmD3 commit).
    {
        RuntimePmBarrier b {};
        expect(b.try_begin_enter_d3(make_ready_input()), "begin EnteringD3");
        expect(b.acquire_client() == AcquireAction::WaitForWake && b.cancelPendingEnter && b.waitingClients == 1u,
               "client arriving during EnteringD3 sets cancelPendingEnter and waits");
        expect_u32("abort_enter_d3 wakes 1 waiter", b.abort_enter_d3(), 1u);
        expect(b.state == RuntimePmState::Active && b.abortEnterCount == 1u, "abort returned to Active");
        expect(b.retry_after_wait() == AcquireAction::Proceed && b.activeRefs == 1u && b.waitingClients == 0u,
               "waiter proceeds cleanly after EnteringD3 abort");
    }

    // 3. Client arriving during EnteringD3 after ArmD3 already committed -> immediate wake trigger.
    {
        RuntimePmBarrier b {};
        expect(b.try_begin_enter_d3(make_ready_input(kPpPlatformCapBaco)), "begin EnteringD3 (BACO)");
        expect(b.acquire_client() == AcquireAction::WaitForWake, "waiter queues during EnteringD3");
        expect(b.acquire_client() == AcquireAction::WaitForWake, "second waiter queues during EnteringD3");
        expect(b.finish_enter_d3(), "finish_enter_d3 signals needImmediateWake when waiters queued");
        expect(b.state == RuntimePmState::D3Baco, "state is D3Baco before waiter retry");

        // First notified waiter becomes wake leader; second stays WaitForWake.
        expect(b.retry_after_wait() == AcquireAction::TriggerWake && b.state == RuntimePmState::Waking,
               "first queued waiter promotes to wake leader");
        expect(b.retry_after_wait() == AcquireAction::WaitForWake && b.waitingClients == 1u,
               "second queued waiter waits for wake leader");
        expect_u32("finish_wake wakes remaining waiter", b.finish_wake(true), 1u);
        expect(b.retry_after_wait() == AcquireAction::Proceed && b.activeRefs == 2u && b.waitingClients == 0u,
               "second waiter proceeds once leader finishes wake");
    }

    // 4. Hardware wake failure latches terminal Quarantined and fails closed for all waiters and future calls.
    {
        RuntimePmBarrier b {};
        expect(b.try_begin_enter_d3(make_ready_input()), "begin EnteringD3 for fail test");
        expect(!b.finish_enter_d3(), "enter D3Baco");
        expect(b.acquire_client() == AcquireAction::TriggerWake, "leader starts wake");
        expect(b.acquire_client() == AcquireAction::WaitForWake, "waiter queues on wake");
        expect_u32("failed finish_wake notifies waiter", b.finish_wake(false), 1u);
        expect(b.state == RuntimePmState::Quarantined && b.activeRefs == 0u,
               "failed wake latches Quarantined");
        expect(b.retry_after_wait() == AcquireAction::FailQuarantined && b.waitingClients == 0u,
               "waiter fails closed with FailQuarantined");
        expect(b.acquire_client() == AcquireAction::FailQuarantined,
               "subsequent acquires fail closed");
        uint32_t blockers = 0u;
        expect(!b.try_begin_enter_d3(make_ready_input(), &blockers) && (blockers & kBlockQuarantined) != 0u,
               "quarantined barrier refuses future D3 entry");
    }
}

void test_runpm_driver_pure_interlocks_and_stress() {
    using namespace garnets3;

    // 1. Keep garnet-runpm=1 strict opt-in intact.
    expect(!runpm_opt_in(false, 0u) && !runpm_opt_in(false, 1u) &&
           !runpm_opt_in(true, 0u) && !runpm_opt_in(true, 2u) && runpm_opt_in(true, 1u),
           "garnets3::runpm_opt_in keeps strict =1 opt-in policy");

    // 2. MACO without BACO MUST fail closed to RunPmMode::None (matches garnet_baco_pure.h).
    expect(select_runpm_mode(0u) == RunPmMode::None, "no platform caps -> None");
    expect(select_runpm_mode(kPlatformCapMaco) == RunPmMode::None,
           "MACO without BACO fails closed to None");
    expect(select_runpm_mode(kPlatformCapBaco) == RunPmMode::Baco,
           "BACO-only selects Baco");
    expect(select_runpm_mode(kPlatformCapBaco | kPlatformCapMaco) == RunPmMode::Bamaco,
           "BACO+MACO selects Bamaco");

    // 3. PCI Func 1 HDAU detection & PMCSR D3 check fail closed on dead-link 0xFFFF / 0xFFFFFFFF.
    expect(!pmcsr_is_d3(0xFFFFu), "pmcsr_is_d3(0xFFFF) fails closed on dead PCI link");
    expect(!pmcsr_is_d3(0x0000u) && !pmcsr_is_d3(0x0001u) && !pmcsr_is_d3(0x0002u),
           "D0/D1/D2 PMCSR not treated as D3");
    expect(pmcsr_is_d3(0x0003u) && pmcsr_is_d3(0x8103u), "D3hot PMCSR recognized");
    expect(!pci_func1_is_amd_audio(0xFFFFu, 0x04030000u) &&
           !pci_func1_is_amd_audio(kAmdVendorId, 0xFFFFFFFFu) &&
           !pci_func1_is_amd_audio(kAmdVendorId, 0x03000000u) &&
           pci_func1_is_amd_audio(kAmdVendorId, 0x04030000u),
           "pci_func1_is_amd_audio guards 0xFFFF/0xFFFFFFFF and non-multimedia classes");

    // 4. Every RunPmGateInput interlock (display, BAR0 mmap, UMQ/SDMA, compute, VCN, S3, HDAU D0 + active refcount).
    auto ready = []() {
        RunPmGateInput g {};
        g.optInEnabled = true;
        g.mode = RunPmMode::Bamaco;
        g.audioFuncPresent = true;
        g.audioFuncInD3 = true;
        return g;
    };
    expect(evaluate_runpm_gate(ready()) == RunPmGateReason::Allow,
           "quiesced RunPmGateInput allows BAMACO");
    {
        auto g = ready();
        g.audioActiveRefCount = 1u;
        expect(evaluate_runpm_gate(g) == RunPmGateReason::AudioInD0,
               "active GarnetHDAU audio refcount blocks BACO/BAMACO even if PMCSR reports D3");
    }
    {
        auto g = ready();
        g.audioFuncInD3 = false;
        expect(evaluate_runpm_gate(g) == RunPmGateReason::AudioInD0,
               "Func 1 HDAU in D0 blocks BACO/BAMACO");
    }
    {
        auto g = ready();
        g.inFlightSubmits = 1u;
        expect(evaluate_runpm_gate(g) == RunPmGateReason::SubmitsInFlight,
               "pending UMQ/SDMA submits block BACO/BAMACO");
    }
    {
        auto g = ready();
        g.computeInFlight = 2u;
        expect(evaluate_runpm_gate(g) == RunPmGateReason::ComputeInFlight,
               "pending compute dispatches block BACO/BAMACO");
    }
    {
        auto g = ready();
        g.vcnActiveSubmits = 1u;
        expect(evaluate_runpm_gate(g) == RunPmGateReason::VcnActive,
               "active VCN decode submits block BACO/BAMACO");
    }
    {
        auto g = ready();
        g.liveUserBar0MmapCount = 1u;
        expect(evaluate_runpm_gate(g) == RunPmGateReason::UserBar0Mapped,
               "live user BAR0 mmap blocks BACO/BAMACO");
    }
    {
        auto g = ready();
        g.activeDisplayCount = 1u;
        expect(evaluate_runpm_gate(g) == RunPmGateReason::DisplayActive,
               "active display blocks BACO/BAMACO");
    }
    {
        auto g = ready();
        g.s3InProgress = true;
        expect(evaluate_runpm_gate(g) == RunPmGateReason::S3InProgress,
               "S3 in progress blocks BACO/BAMACO");
    }

    // 5. Rapid display blank/unblank stress storm: hysteresis MUST reset on every unblank.
    {
        RunPmHysteresis hyst {};
        constexpr uint64_t kThreshNs = 5000000000ull; // 5 s
        uint64_t nowNs = 1000000000ull;
        for (uint32_t cyc = 0u; cyc < 50u; ++cyc) {
            auto blanked = ready();
            expect(!hyst.ready(nowNs, evaluate_runpm_gate(blanked) == RunPmGateReason::Allow, kThreshNs),
                   "blank start arms hysteresis without immediate entry");
            nowNs += 4500000000ull; // 4.5 s (< 5 s)
            expect(!hyst.ready(nowNs, evaluate_runpm_gate(blanked) == RunPmGateReason::Allow, kThreshNs),
                   "4.5 s blank still below 5 s threshold");
            // Rapid unblank before threshold -> resets idleSinceNs to 0.
            auto lit = ready();
            lit.activeDisplayCount = gpu_active_display_count(true, (cyc & 1u) != 0u);
            nowNs += 100000000ull;
            expect(!hyst.ready(nowNs, evaluate_runpm_gate(lit) == RunPmGateReason::Allow, kThreshNs) &&
                   hyst.idleSinceNs == 0ull,
                   "unblank clears RunPmHysteresis idleSinceNs immediately");
            nowNs += 200000000ull;
        }
        // Sustained 5 s blank finally allows entry.
        expect(!hyst.ready(nowNs, true, kThreshNs), "sustained blank arms idleSinceNs");
        expect(hyst.ready(nowNs + kThreshNs, true, kThreshNs),
               "sustained 5 s blank crosses hysteresis threshold");
    }

    // 6. Mid-entry wake race detection (runpm_wake_needs_display_reset).
    expect(!runpm_wake_needs_display_reset(false, 4u, 4u, true),
           "awake GPU with unchanged wakeCount needs no display reset");
    expect(runpm_wake_needs_display_reset(true, 4u, 5u, true),
           "suspended GPU wake requires display clock & IRQ cache reset");
    expect(runpm_wake_needs_display_reset(false, 4u, 5u, true),
           "mid-entry wake serialization (wasSuspendedBefore=false, wakeCount incremented) still resets display");
    expect(!runpm_wake_needs_display_reset(true, 4u, 4u, false) &&
           !runpm_wake_needs_display_reset(false, 4u, 5u, false),
           "failed RunPM wake never triggers post-wake MMIO display reset");
}

} // namespace

int main() {
    test_boot_arg_and_bamaco_vs_baco_selection();
    test_func1_audio_interlock_and_mmap_counters();
    test_four_way_entry_gate_blockers();
    test_runtime_wake_barrier_and_concurrency();
    test_runpm_driver_pure_interlocks_and_stress();

    if (gFail != 0) {
        std::fprintf(stderr, "garnet_baco_test: %d/%d FAILED\n", gFail, gRun);
        return 1;
    }
    std::printf("garnet_baco_test: %d/%d PASS\n", gRun, gRun);
    return 0;
}
