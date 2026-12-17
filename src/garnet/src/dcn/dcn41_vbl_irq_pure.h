// dcn41_vbl_irq_pure.h: DCN 4.1 hardware VBLANK IRQ policy, rate-based
// storm guard, and watchdog timer fallback calculations.
#pragma once

#include <stdint.h>

namespace rdna4vbl {

constexpr uint32_t kStormWindowMaxIrqs = 1000u;         // > 1000 VSTARTUP/s trips storm guard
constexpr uint64_t kStormWindowNs      = 1000000000ULL; // 1 second sliding window
constexpr uint32_t kWatchdogMinUs      = 100000u;       // 100 ms (10 Hz max watchdog cadence)
constexpr uint32_t kWatchdogMaxUs      = 250000u;       // 250 ms upper cap

// Boot-arg `garnet-vbl-irq` (default ON unless explicitly set to 0).
inline bool boot_arg_enabled(bool present, uint32_t value) {
	return !present || value != 0u;
}

struct RateStormGuard {
	uint64_t windowStartNs { 0u };
	uint32_t windowCount { 0u };
	bool     tripped { false };
};

inline void reset_storm(RateStormGuard &g) {
	g.windowStartNs = 0u;
	g.windowCount = 0u;
	g.tripped = false;
}

// Records one hardware VSTARTUP IRQ at monotonic timestamp `nowNs`.
// Returns true once the rate storm limit (> 1000 IRQs in 1 s) has tripped.
inline bool record_irq(RateStormGuard &g, uint64_t nowNs) {
	if (g.tripped) return true;
	if (g.windowStartNs == 0u || nowNs < g.windowStartNs ||
	    (nowNs - g.windowStartNs) >= kStormWindowNs) {
		g.windowStartNs = nowNs;
		g.windowCount = 1u;
		return false;
	}
	g.windowCount++;
	if (g.windowCount > kStormWindowMaxIrqs) {
		g.tripped = true;
		return true;
	}
	return false;
}

// Watchdog cadence when hardware VBLANK IRQ is armed; normal periodUs otherwise.
inline uint32_t initial_timer_us(uint32_t periodUs, bool hwActive) {
	if (!hwActive) return periodUs;
	uint64_t w = static_cast<uint64_t>(periodUs) * 4ULL;
	if (w < kWatchdogMinUs) w = kWatchdogMinUs;
	if (w > kWatchdogMaxUs) w = kWatchdogMaxUs;
	return static_cast<uint32_t>(w);
}

// Suppresses the software timer callback when hardware VBLANK delivered within 2 refresh periods.
inline bool should_suppress_timer(bool hwActive, uint64_t nowNs, uint64_t lastHwNs,
                                  uint32_t periodUs) {
	if (!hwActive || lastHwNs == 0u || nowNs < lastHwNs || periodUs == 0u) return false;
	const uint64_t freshNs = static_cast<uint64_t>(periodUs) * 2000ULL;
	return (nowNs - lastHwNs) < freshNs;
}

// Rearm interval after onVblTimer: stay at watchdog cadence only if hardware VBL suppressed it;
// if hardware VBL stalled and timer had to fire, drop immediately to full periodUs fallback cadence.
inline uint32_t rearm_timer_us(uint32_t periodUs, bool hwActive, bool suppressedByHw) {
	return (hwActive && suppressedByHw) ? initial_timer_us(periodUs, true) : periodUs;
}

// Debounces closely spaced HW/SW or spurious VBL edges so IOFramebuffer never receives
// two VBL callbacks closer than half a nominal refresh period (prevents WindowServer
// "Invalid actual_host_time received from display" during HW/SW handoff or modeset).
// Fails open on first tick, zero period, or monotonic clock regression.
inline bool should_dispatch_vbl_edge(uint64_t nowNs, uint64_t lastDispatchedNs,
                                     uint32_t periodUs) {
	if (lastDispatchedNs == 0u || nowNs < lastDispatchedNs || periodUs == 0u) return true;
	const uint64_t minGapNs = static_cast<uint64_t>(periodUs) * 500ULL;
	return (nowNs - lastDispatchedNs) >= minGapNs;
}

constexpr uint32_t kVblLeaseSpinRetries  = 10u;   // 10 x 100 us = 1 ms fast spin
constexpr uint32_t kVblLeaseSleepRetries = 100u;  // 100 x 1 ms = 100 ms bounded wait across modeset/DML leases
constexpr uint32_t kVblLeaseMaxRetries   = kVblLeaseSpinRetries + kVblLeaseSleepRetries;

// Returns retry wait in microseconds for attempt index [0..kVblLeaseMaxRetries-1], or 0 when exhausted.
// Uses short spin first (100 us) then sleep-paced waits (1000 us) so VBL arming survives 10..50 ms leases.
constexpr uint32_t vbl_irq_lease_retry_wait_us(uint32_t attempt) {
	if (attempt < kVblLeaseSpinRetries) return 100u;
	if (attempt < kVblLeaseMaxRetries) return 1000u;
	return 0u;
}

// Explicit re-arm requests (e.g. after modeset or online state transition) clear a stale
// tripped storm guard before checking armed state so a transient burst cannot latch VBL off forever.
inline bool prepare_storm_for_enable(RateStormGuard &g, bool explicitEnable) {
	if (explicitEnable && g.tripped) {
		reset_storm(g);
		return true;
	}
	return false;
}

// Whether a display pipe has a live VBL source capable of retiring async VRAM flips.
// When hardware VUPDATE_NO_LOCK IRQ remains armed across idle OS setInterruptState(0)
// toggles, the pipe stays VBL-armed for flip retirement even while OS callback delivery
// is temporarily muted; modeset, offline, DPMS, unregister, and stop disarm HW VBL.
constexpr bool vbl_armed_for_flip(bool vblUsed, bool hasProc, bool vblEnabled,
                                  bool hwVblArmed, bool hasTimer,
                                  bool online, bool stopping) {
	return vblUsed && hasProc && online && !stopping &&
	       (hwVblArmed || (vblEnabled && hasTimer));
}

// Hardware VBL IRQ stays armed across idle setInterruptState(0) while online; only
// offline/modeset/DPMS/unregister/stop transitions tear down hardware VBL IRQ.
constexpr bool should_disarm_hw_vbl_on_state_toggle(bool online, bool stopping) {
	return !online || stopping;
}

// Bounded software VBL drain for displays that transition offline or DPMS-blanked
// while IOFramebuffer still has kIOFBVBLInterruptType enabled (e.g. WindowServer
// draining IOAccelDisplayPipe::finishTransactionQueue() during HPD unplug suspend()).
// 120 ticks at 60 Hz (~2.0 s) guarantees ample VBL edges to drain in-flight
// transactions while preventing eternal idle timer wakeups if OS never calls
// setInterruptState(0). vbl_armed_for_flip() stays false throughout so no VRAM
// flips can arm against an offline or blanked pipe.
constexpr uint32_t kOfflineVblDrainPeriodUs = 16667u;
constexpr uint32_t kOfflineVblDrainMaxTicks = 120u;

struct OfflineVblDrain {
	bool     active         { false };
	uint32_t remainingTicks { 0u };
};

inline void offline_drain_cancel(OfflineVblDrain &d) {
	d.active = false;
	d.remainingTicks = 0u;
}

inline bool offline_drain_begin(OfflineVblDrain &d, bool allowDrain, bool stopping,
                                bool vblUsed, bool vblEnabled, bool hasCallback,
                                uint32_t maxTicks = kOfflineVblDrainMaxTicks) {
	if (!allowDrain || stopping || !vblUsed || !vblEnabled || !hasCallback || maxTicks == 0u) {
		offline_drain_cancel(d);
		return false;
	}
	d.active = true;
	d.remainingTicks = maxTicks;
	return true;
}

struct OfflineVblTickAction {
	bool     dispatchCallback { false };
	bool     rearmTimer       { false };
	uint32_t nextPeriodUs     { kOfflineVblDrainPeriodUs };
};

inline OfflineVblTickAction offline_drain_on_timer(OfflineVblDrain &d, bool stopping,
                                                   bool vblUsed, bool vblEnabled,
                                                   bool hasCallback) {
	OfflineVblTickAction act {};
	if (!d.active || stopping || !vblUsed || !vblEnabled || !hasCallback || d.remainingTicks == 0u) {
		offline_drain_cancel(d);
		return act;
	}
	act.dispatchCallback = true;
	--d.remainingTicks;
	if (d.remainingTicks > 0u) {
		act.rearmTimer = true;
		act.nextPeriodUs = kOfflineVblDrainPeriodUs;
	} else {
		d.active = false;
	}
	return act;
}

constexpr uint32_t kMaxOtgPipes = 4u;
constexpr uint32_t kAllOtgMask  = (1u << kMaxOtgPipes) - 1u;

constexpr uint32_t otg_bit(uint32_t otg) {
	return (otg < kMaxOtgPipes) ? (1u << otg) : 0u;
}

// Per-OTG VUPDATE_NO_LOCK ACK-recovery bitmask helpers: an ACK on one OTG (e.g.
// 60 Hz primary OTG0) must never clear a pending recovery bit on a sibling OTG
// (e.g. 160 Hz secondary OTG2) whose level-triggered IRQ collided with a lease.
constexpr uint32_t ack_recovery_bits_for_refusal(bool isVupdate, uint32_t otg,
                                                 uint32_t armedOtgMask) {
	if (isVupdate && otg < kMaxOtgPipes) {
		return otg_bit(otg);
	}
	return armedOtgMask & kAllOtgMask;
}

constexpr uint32_t ack_recovery_clear_bit(uint32_t curMask, uint32_t otg) {
	return (otg < kMaxOtgPipes) ? (curMask & ~otg_bit(otg)) : (curMask & kAllOtgMask);
}

constexpr bool ack_recovery_pending(uint32_t curMask, uint32_t otg) {
	return (otg < kMaxOtgPipes) && ((curMask & otg_bit(otg)) != 0u);
}

inline void ack_recovery_split_armed(uint32_t pendMask, uint32_t armedOtgMask,
                                     uint32_t *workMaskOut, uint32_t *orphanMaskOut) {
	const uint32_t validPend = pendMask & kAllOtgMask;
	const uint32_t validArmed = armedOtgMask & kAllOtgMask;
	if (workMaskOut) *workMaskOut = validPend & validArmed;
	if (orphanMaskOut) *orphanMaskOut = validPend & ~validArmed;
}

// Determines which (otg, periodUs) to re-arm after a secondary modeset whose
// hardware VBL IRQ was disarmed + drained beforehand. Returns false when the
// display went offline/stopping during modeset so HW VBL stays disarmed.
inline bool rearm_otg_after_modeset(bool modesetOk, bool didUpdate,
                                    uint32_t updatedOtg, uint32_t updatedPeriodUs,
                                    bool onlineNow, uint32_t priorOtg,
                                    uint32_t priorPeriodUs,
                                    uint32_t *outOtg, uint32_t *outPeriodUs) {
	if (outOtg) *outOtg = kMaxOtgPipes;
	if (outPeriodUs) *outPeriodUs = 16667u;
	if (modesetOk) {
		if (!didUpdate || updatedOtg >= kMaxOtgPipes) return false;
		if (outOtg) *outOtg = updatedOtg;
		if (outPeriodUs) *outPeriodUs = updatedPeriodUs ? updatedPeriodUs : 16667u;
		return true;
	}
	if (!onlineNow || priorOtg >= kMaxOtgPipes) return false;
	if (outOtg) *outOtg = priorOtg;
	if (outPeriodUs) *outPeriodUs = priorPeriodUs ? priorPeriodUs : 16667u;
	return true;
}

}  // namespace rdna4vbl
