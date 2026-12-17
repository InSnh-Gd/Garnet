#include "dcn/dcn41_vbl_irq_pure.h"

#include <cstdio>

namespace {
int gChecks = 0;
int gFailures = 0;
void expect(bool cond, const char *msg) {
	++gChecks;
	if (!cond) {
		++gFailures;
		std::printf("FAIL: %s\n", msg);
	}
}
}  // namespace

int main() {
	using namespace rdna4vbl;

	// Boot-arg kill-switch latch: default ON unless explicitly 0.
	expect(boot_arg_enabled(false, 0u), "absent garnet-vbl-irq defaults ON");
	expect(boot_arg_enabled(true, 1u), "garnet-vbl-irq=1 enables HW VBL");
	expect(!boot_arg_enabled(true, 0u), "garnet-vbl-irq=0 disables HW VBL");

	// Watchdog cadence vs fallback period.
	expect(initial_timer_us(16667u, false) == 16667u, "timer mode uses exact 60Hz period");
	expect(initial_timer_us(6250u, false) == 6250u, "timer mode uses exact 160Hz period");
	expect(initial_timer_us(16667u, true) == kWatchdogMinUs, "HW 60Hz clamps watchdog to 100ms");
	expect(initial_timer_us(6250u, true) == kWatchdogMinUs, "HW 160Hz clamps watchdog to 100ms");
	expect(initial_timer_us(33333u, true) == 133332u, "HW 30Hz uses 4x period watchdog");
	expect(initial_timer_us(100000u, true) == kWatchdogMaxUs, "HW watchdog caps at 250ms");

	// Timer suppression while HW VBL is healthy vs fallback when stalled.
	expect(!should_suppress_timer(false, 20000000ULL, 10000000ULL, 16667u),
	       "software mode never suppresses timer");
	expect(!should_suppress_timer(true, 20000000ULL, 0ULL, 16667u),
	       "no HW VBL observed yet does not suppress timer");
	expect(should_suppress_timer(true, 25000000ULL, 10000000ULL, 16667u),
	       "recent HW VBL (< 2 periods) suppresses duplicate timer callback");
	expect(!should_suppress_timer(true, 50000000ULL, 10000000ULL, 16667u),
	       "stale HW VBL (>= 2 periods) allows fallback timer callback");
	expect(!should_suppress_timer(true, 5000000ULL, 10000000ULL, 16667u),
	       "clock regression safely fails open to timer");
	expect(rearm_timer_us(16667u, true, true) == kWatchdogMinUs,
	       "suppressed tick stays on watchdog cadence");
	expect(rearm_timer_us(16667u, true, false) == 16667u,
	       "fallback tick switches immediately to normal refresh cadence");

	// Rate-based storm guard: steady 160 Hz forever never trips; > 1000/s trips cleanly.
	RateStormGuard g {};
	uint64_t t = 1000000000ULL;
	for (uint32_t sec = 0; sec < 5u; ++sec) {
		for (uint32_t f = 0; f < 160u; ++f) {
			expect(!record_irq(g, t), "160 Hz steady stream never trips storm guard");
			t += 6250000ULL;
		}
	}
	expect(!g.tripped, "storm guard stays clear across multi-second 160Hz stream");

	// Burst > 1000 within 1 second trips on the 1001st IRQ.
	reset_storm(g);
	const uint64_t burstBase = 9000000000ULL;
	for (uint32_t i = 0; i < kStormWindowMaxIrqs; ++i) {
		expect(!record_irq(g, burstBase + i * 500000ULL), "1000 IRQs within 1s allowed");
	}
	expect(record_irq(g, burstBase + 600000000ULL), "1001st IRQ within 1s trips storm guard");
	expect(g.tripped, "storm tripped flag latches");
	expect(record_irq(g, burstBase + 5000000000ULL), "tripped storm stays latched until reset");
	reset_storm(g);
	expect(!g.tripped && !record_irq(g, burstBase + 6000000000ULL), "reset clears storm guard");

	// Cross-source VBL edge debounce across multiple refresh rates (60/100/160/240 Hz + VRR).
	expect(should_dispatch_vbl_edge(10000000ULL, 0ULL, 16667u), "first VBL always dispatches");
	expect(should_dispatch_vbl_edge(5000000ULL, 10000000ULL, 16667u), "clock regression fails open");
	expect(should_dispatch_vbl_edge(10000100ULL, 10000000ULL, 0u), "zero period fails open");
	// 60 Hz (16.667 ms -> 8.3335 ms min gap)
	expect(!should_dispatch_vbl_edge(10600000ULL, 10000000ULL, 16667u), "60Hz 0.6ms collision suppressed");
	expect(!should_dispatch_vbl_edge(17200000ULL, 10000000ULL, 16667u), "60Hz 7.2ms collision suppressed");
	expect(should_dispatch_vbl_edge(18333500ULL, 10000000ULL, 16667u), "60Hz >= 0.5 frame allowed");
	expect(should_dispatch_vbl_edge(26667000ULL, 10000000ULL, 16667u), "60Hz nominal frame allowed");
	// 100 Hz (10.0 ms -> 5.0 ms min gap)
	expect(!should_dispatch_vbl_edge(14999999ULL, 10000000ULL, 10000u), "100Hz < 5ms collision suppressed");
	expect(should_dispatch_vbl_edge(15000000ULL, 10000000ULL, 10000u), "100Hz 5ms boundary allowed");
	expect(should_dispatch_vbl_edge(20000000ULL, 10000000ULL, 10000u), "100Hz nominal frame allowed");
	// 160 Hz (6.25 ms -> 3.125 ms min gap) and VRR slower frames
	expect(!should_dispatch_vbl_edge(13000000ULL, 10000000ULL, 6250u), "160Hz 3.0ms collision suppressed");
	expect(should_dispatch_vbl_edge(16250000ULL, 10000000ULL, 6250u), "160Hz nominal frame allowed");
	expect(should_dispatch_vbl_edge(30833000ULL, 10000000ULL, 6250u), "160Hz VRR 48Hz frame allowed");
	// 240 Hz (4.167 ms -> 2.0835 ms min gap)
	expect(!should_dispatch_vbl_edge(12000000ULL, 10000000ULL, 4167u), "240Hz 2.0ms collision suppressed");
	expect(should_dispatch_vbl_edge(14167000ULL, 10000000ULL, 4167u), "240Hz nominal frame allowed");

	// Per-OTG VUPDATE_NO_LOCK ACK-recovery bitmask isolation (e.g. 60 Hz OTG0 + 160 Hz OTG2).
	const uint32_t armedDual = otg_bit(0u) | otg_bit(2u);
	uint32_t recMask = 0u;
	// Skipped ACK on OTG2 marks ONLY OTG2.
	recMask |= ack_recovery_bits_for_refusal(true, 2u, armedDual);
	expect(recMask == otg_bit(2u), "OTG2 lease refusal marks only OTG2 recovery bit");
	expect(ack_recovery_pending(recMask, 2u) && !ack_recovery_pending(recMask, 0u),
	       "OTG2 pending without polluting OTG0");
	// Subsequent healthy ACK on OTG0 MUST NOT clear OTG2's pending recovery bit.
	recMask = ack_recovery_clear_bit(recMask, 0u);
	expect(ack_recovery_pending(recMask, 2u),
	       "OTG0 ACK preserves OTG2 pending ACK recovery bit");
	// Concurrent refusal on OTG0 marks both bits independently.
	recMask |= ack_recovery_bits_for_refusal(true, 0u, armedDual);
	expect(recMask == (otg_bit(0u) | otg_bit(2u)), "both OTG0 and OTG2 recovery bits tracked concurrently");
	recMask = ack_recovery_clear_bit(recMask, 0u);
	expect(recMask == otg_bit(2u), "clearing OTG0 leaves OTG2 pending");
	recMask = ack_recovery_clear_bit(recMask, 2u);
	expect(recMask == 0u, "clearing OTG2 empties recovery mask");
	// Unknown/non-VUPDATE refusal flags all armed OTGs; out-of-range OTG fails closed.
	expect(ack_recovery_bits_for_refusal(false, 0u, armedDual) == armedDual,
	       "unknown DCE refusal flags all armed OTGs");
	expect(ack_recovery_bits_for_refusal(true, kMaxOtgPipes, armedDual) == armedDual,
	       "out-of-range VUPDATE OTG conservatively flags armed OTGs");
	expect(otg_bit(kMaxOtgPipes) == 0u && !ack_recovery_pending(kAllOtgMask, kMaxOtgPipes),
	       "out-of-range OTG bit fails closed");
	// Armed/orphan split separates active OTGs to ACK from disarmed stale bits.
	uint32_t workMask = 0u, orphanMask = 0u;
	ack_recovery_split_armed(otg_bit(0u) | otg_bit(2u) | otg_bit(3u), armedDual, &workMask, &orphanMask);
	expect(workMask == armedDual && orphanMask == otg_bit(3u),
	       "split_armed isolates armed work OTGs from disarmed orphan bits");

	// Secondary modeset VBL disarm/re-arm planning (60 Hz -> 160 Hz, rollback, offline race).
	uint32_t outOtg = 99u, outPeriodUs = 0u;
	expect(rearm_otg_after_modeset(true, true, 2u, 6250u, true, 2u, 16667u, &outOtg, &outPeriodUs) &&
	           outOtg == 2u && outPeriodUs == 6250u,
	       "successful 60Hz->160Hz modeset re-arms OTG2 at 6250us");
	expect(rearm_otg_after_modeset(false, false, kMaxOtgPipes, 0u, true, 2u, 16667u, &outOtg, &outPeriodUs) &&
	           outOtg == 2u && outPeriodUs == 16667u,
	       "failed/rolled-back modeset while online re-arms prior OTG2 at 16667us");
	expect(!rearm_otg_after_modeset(false, false, kMaxOtgPipes, 0u, false, 2u, 16667u, &outOtg, &outPeriodUs),
	       "failed modeset after offline/unplug keeps HW VBL disarmed");
	expect(!rearm_otg_after_modeset(true, false, 2u, 6250u, true, 2u, 16667u, &outOtg, &outPeriodUs),
	       "modeset teardown race (didUpdate=false) keeps HW VBL disarmed");
	expect(!rearm_otg_after_modeset(true, true, kMaxOtgPipes, 6250u, true, 2u, 16667u, &outOtg, &outPeriodUs),
	       "invalid updated OTG refuses re-arm");

	// VBL IRQ lease retry window spans >100 ms (fast spin then sleep) and explicit enable clears tripped storm.
	uint64_t totalWaitUs = 0ull;
	for (uint32_t i = 0u; i < kVblLeaseMaxRetries; ++i) {
		const uint32_t w = vbl_irq_lease_retry_wait_us(i);
		expect(w == (i < kVblLeaseSpinRetries ? 100u : 1000u), "lease retry schedule matches spin/sleep tiers");
		totalWaitUs += w;
	}
	expect(totalWaitUs >= 100000ull, "VBL lease retry window survives >100 ms modeset/DML exclusive leases");
	expect(vbl_irq_lease_retry_wait_us(kVblLeaseMaxRetries) == 0u, "exhausted retry returns 0");
	RateStormGuard secStorm {};
	secStorm.tripped = true;
	secStorm.windowCount = kStormWindowMaxIrqs + 1u;
	expect(!prepare_storm_for_enable(secStorm, false) && secStorm.tripped,
	       "non-enable call preserves tripped storm state");
	expect(prepare_storm_for_enable(secStorm, true) && !secStorm.tripped && secStorm.windowCount == 0u,
	       "explicit VBL re-arm resets stale tripped storm guard instead of latching secVbl=0 forever");

	// Keep hardware VBL armed across idle setInterruptState(0) while online; only disarm
	// on offline/stopping transitions, matching AMDGarnetPrimaryFramebuffer semantics.
	// Signature: vbl_armed_for_flip(vblUsed, hasProc, vblEnabled, hwVblArmed, hasTimer, online, stopping)
	expect(vbl_armed_for_flip(true, true, false, true, false, true, false),
	       "online registered VBL with HW VBL armed stays flip-armed when vblEnabled=false");
	expect(vbl_armed_for_flip(true, true, true, false, true, true, false),
	       "online registered VBL with timer fallback (vblEnabled=true, hwArmed=false) is flip-armed");
	expect(!vbl_armed_for_flip(true, true, true, false, false, true, false),
	       "vblEnabled without HW VBL or timer fails closed to not flip-armed");
	expect(!vbl_armed_for_flip(true, true, false, false, true, true, false),
	       "muted timer-only VBL without HW VBL fails closed to not flip-armed");
	expect(!vbl_armed_for_flip(true, true, true, true, true, false, false),
	       "offline display reports not flip-armed");
	expect(!vbl_armed_for_flip(true, true, true, true, true, true, true),
	       "stopping display reports not flip-armed");
	expect(!vbl_armed_for_flip(false, true, true, true, true, true, false),
	       "unregistered VBL slot reports not flip-armed");
	expect(!vbl_armed_for_flip(true, false, true, true, true, true, false),
	       "null VBL proc reports not flip-armed");
	expect(!should_disarm_hw_vbl_on_state_toggle(true, false),
	       "online non-stopping setInterruptState(0) does not disarm hardware VBL");
	expect(should_disarm_hw_vbl_on_state_toggle(false, false),
	       "offline setInterruptState(0) disarms hardware VBL");
	expect(should_disarm_hw_vbl_on_state_toggle(true, true),
	       "stopping setInterruptState(0) disarms hardware VBL");

	// Bounded offline software VBL drain state machine (secondary unplug / DPMS blank queue drain).
	OfflineVblDrain od {};
	expect(!offline_drain_begin(od, false, false, true, true, true) && !od.active,
	       "allowDrain=false does not start offline VBL drain");
	expect(offline_drain_begin(od, true, false, true, true, true) &&
	           od.active && od.remainingTicks == kOfflineVblDrainMaxTicks,
	       "offline transition with active OS VBL starts bounded drain");
	expect(!vbl_armed_for_flip(true, true, true, false, true, false, false),
	       "offline drain keeps vbl_armed_for_flip false");
	const OfflineVblTickAction t1 = offline_drain_on_timer(od, false, true, true, true);
	expect(t1.dispatchCallback && t1.rearmTimer && t1.nextPeriodUs == kOfflineVblDrainPeriodUs &&
	           od.remainingTicks == kOfflineVblDrainMaxTicks - 1u,
	       "offline drain tick delivers callback and rearms at 60Hz");
	offline_drain_cancel(od);
	const OfflineVblTickAction tAfter = offline_drain_on_timer(od, false, true, true, true);
	expect(!od.active && !tAfter.dispatchCallback && !tAfter.rearmTimer,
	       "offline_drain_cancel halts drain immediately");
	expect(offline_drain_begin(od, true, false, true, true, true, 2u), "2-tick drain starts");
	const OfflineVblTickAction b1 = offline_drain_on_timer(od, false, true, true, true);
	const OfflineVblTickAction b2 = offline_drain_on_timer(od, false, true, true, true);
	const OfflineVblTickAction b3 = offline_drain_on_timer(od, false, true, true, true);
	expect(b1.dispatchCallback && b1.rearmTimer &&
	           b2.dispatchCallback && !b2.rearmTimer && !od.active &&
	           !b3.dispatchCallback && !b3.rearmTimer,
	       "bounded drain stops rearming on final tick and stays silent afterward");

	std::printf("dcn41_vbl_irq_test: %d checks, %d failed\n", gChecks, gFailures);
	return gFailures ? 1 : 0;
}
