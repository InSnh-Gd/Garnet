// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host regressions for GarnetHDAU static probe gating, same-slot RDNA 4 sibling
// validation, GPU publish bind timeout decisions (including watchdog arming
// regressions), and display-audio rate replay caching.

#include "hdau_gate_pure.h"
#include "amd/amdgpu_asic.h"
#include "amd/garnet_boot_watchdog_pure.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>

namespace {

void testProbeGateAndRdna4Siblings() {
	using rdna4hda::ProbeDeclineReason;
	using rdna4hda::hdau_probe_gate;
	using rdna4hda::hdau_sibling_slot_matches;

	// Default-ON when boot-args absent or non-zero and sibling is valid.
	assert(hdau_probe_gate(false, 0u, false, 0u, true) == ProbeDeclineReason::None);
	assert(hdau_probe_gate(true, 1u, true, 1u, true) == ProbeDeclineReason::None);
	assert(hdau_probe_gate(true, 2u, true, 3u, true) == ProbeDeclineReason::None);

	// Explicit kill-switches and precedence.
	assert(hdau_probe_gate(true, 0u, false, 1u, true) == ProbeDeclineReason::GarnetDisabled);
	assert(hdau_probe_gate(false, 1u, true, 0u, true) == ProbeDeclineReason::AudioDisabled);
	assert(hdau_probe_gate(false, 1u, false, 1u, false) == ProbeDeclineReason::NoRdna4Sibling);
	assert(hdau_probe_gate(true, 0u, true, 0u, false) == ProbeDeclineReason::GarnetDisabled);
	assert(hdau_probe_gate(false, 1u, true, 0u, false) == ProbeDeclineReason::AudioDisabled);

	// Sibling slot topology: same bus/device, candidate must be func 0, HDAU must be non-zero.
	assert(hdau_sibling_slot_matches(3u, 0u, 1u, 3u, 0u, 0u));
	assert(!hdau_sibling_slot_matches(3u, 0u, 1u, 3u, 0u, 1u));
	assert(!hdau_sibling_slot_matches(3u, 0u, 1u, 4u, 0u, 0u));
	assert(!hdau_sibling_slot_matches(3u, 0u, 1u, 3u, 1u, 0u));
	assert(!hdau_sibling_slot_matches(3u, 0u, 0u, 3u, 0u, 0u));

	// Every RDNA 4 PCI ID in amdgpu_asic.cpp (Navi 48 + Navi 44) admits HDAU.
	static constexpr uint16_t kRdna4DeviceIds[] = { 0x7550u, 0x7551u, 0x7590u };
	for (uint16_t did : kRdna4DeviceIds) {
		const bool sibOk = (amdgpu::asic_from_pci(0x1002u, did) != nullptr);
		assert(sibOk);
		assert(hdau_probe_gate(false, 1u, false, 1u, sibOk) == ProbeDeclineReason::None);
	}

	// Non-RDNA4 AMD IDs, audio function itself, wrong vendor, and missing IDs decline.
	static constexpr struct { uint16_t vid; uint16_t did; } kRejectedIds[] = {
		{ 0x1002u, 0x744Cu }, // Navi 31
		{ 0x1002u, 0xAB40u }, // HDAU function itself
		{ 0x1002u, 0x0000u }, // Missing device ID
		{ 0x8086u, 0x7590u }, // Wrong vendor
		{ 0x10DEu, 0x7550u }, // Wrong vendor
		{ 0x0000u, 0x0000u }, // Absent registry properties
	};
	for (const auto &id : kRejectedIds) {
		const bool sibOk = (amdgpu::asic_from_pci(id.vid, id.did) != nullptr);
		assert(!sibOk);
		assert(hdau_probe_gate(false, 1u, false, 1u, sibOk) == ProbeDeclineReason::NoRdna4Sibling);
	}
}

void testBindDecisionAndWatchdogRegression() {
	using rdna4hda::BindDecision;
	using rdna4hda::hdau_bind_decision;
	using rdna4hda::kGpuBindTimeoutMs;

	assert(kGpuBindTimeoutMs == 30000u);

	// Wait while GarnetDriver has not yet published on this slot.
	assert(hdau_bind_decision(false, false, 0u) == BindDecision::Wait);
	assert(hdau_bind_decision(false, true, 15000u) == BindDecision::Wait);
	assert(hdau_bind_decision(false, true, kGpuBindTimeoutMs - 1u) == BindDecision::Wait);

	// Another GPU's GarnetDriver publishing must not trigger bind.
	assert(hdau_bind_decision(true, false, 100u) == BindDecision::Wait);
	assert(hdau_bind_decision(true, false, kGpuBindTimeoutMs) == BindDecision::DormantTimeout);

	// Same-slot publish binds immediately (even at boundary).
	assert(hdau_bind_decision(true, true, 0u) == BindDecision::Bind);
	assert(hdau_bind_decision(true, true, 1200u) == BindDecision::Bind);
	assert(hdau_bind_decision(true, true, kGpuBindTimeoutMs) == BindDecision::Bind);

	// Timeout transitions to DormantTimeout without touching hardware.
	assert(hdau_bind_decision(false, false, kGpuBindTimeoutMs) == BindDecision::DormantTimeout);
	assert(hdau_bind_decision(false, true, kGpuBindTimeoutMs + 5000u) == BindDecision::DormantTimeout);

	// Regression: GarnetBootWatchdog starts at 1, GarnetDriver arms 1 -> 2 in NVRAM,
	// completes bring-up, and publishes GarnetDriver. HDAU must NOT inspect NVRAM
	// (which now reads 2) and must bind cleanly upon same-slot publish notification.
	const WatchdogDecisionResult wdArm = garnet_watchdog_decide(true, false, 1u);
	assert(wdArm.decision == kWatchdogArm && wdArm.nextCount == 2u);
	const bool driverPublishedAfterArm = (wdArm.decision == kWatchdogArm);
	assert(rdna4hda::hdau_probe_gate(false, 1u, false, 1u, true) == rdna4hda::ProbeDeclineReason::None);
	assert(hdau_bind_decision(driverPublishedAfterArm, true, 500u) == BindDecision::Bind);

	// Conversely, when GarnetBootWatchdog is already parked (>= 2), GarnetDriver
	// never publishes and HDAU remains dormant after 30 s with zero MMIO access.
	const WatchdogDecisionResult wdPark = garnet_watchdog_decide(true, false, 2u);
	assert(wdPark.decision == kWatchdogPark);
	const bool driverPublishedWhenParked = (wdPark.decision == kWatchdogArm);
	assert(!driverPublishedWhenParked);
	assert(hdau_bind_decision(driverPublishedWhenParked, true, 1000u) == BindDecision::Wait);
	assert(hdau_bind_decision(driverPublishedWhenParked, true, kGpuBindTimeoutMs) ==
	       BindDecision::DormantTimeout);
}

void testRateReplayCache() {
	using rdna4hda::RateReplayCache;
	using rdna4hda::hdau_rate_replay_clear;
	using rdna4hda::hdau_rate_replay_record;
	using rdna4hda::hdau_rate_replay_should_apply;

	RateReplayCache cache {};
	assert(!cache.valid);
	assert(!hdau_rate_replay_should_apply(cache, true, true));

	// Request arrives before AMDGarnetPrimaryFramebuffer publishes.
	assert(hdau_rate_replay_record(cache, 96000u, 2u, rdna4hda::kEndpointAuto));
	assert(cache.valid && cache.sampleRateHz == 96000u &&
	       cache.channels == 2u && cache.endpoint == rdna4hda::kEndpointAuto);

	// Not ready or mismatched GPU framebuffer must not replay.
	assert(!hdau_rate_replay_should_apply(cache, true, false));
	assert(!hdau_rate_replay_should_apply(cache, false, true));

	// Matching GPU framebuffer publishes -> replay applies.
	assert(hdau_rate_replay_should_apply(cache, true, true));

	// Framebuffer restarts / re-publishes -> cache persists and replays again.
	assert(hdau_rate_replay_record(cache, 192000u, 8u, 1u));
	assert(cache.valid && cache.sampleRateHz == 192000u &&
	       cache.channels == 8u && cache.endpoint == 1u);
	assert(hdau_rate_replay_should_apply(cache, true, true));

	// Invalid requests fail closed and do not clobber the valid cached request.
	assert(!hdau_rate_replay_record(cache, 22050u, 2u, 1u));
	assert(!hdau_rate_replay_record(cache, 48000u, 0u, 1u));
	assert(!hdau_rate_replay_record(cache, 48000u, 3u, 1u));
	assert(!hdau_rate_replay_record(cache, 48000u, 10u, 1u));
	assert(!hdau_rate_replay_record(cache, 48000u, 2u, 6u));
	assert(cache.valid && cache.sampleRateHz == 192000u &&
	       cache.channels == 8u && cache.endpoint == 1u);

	// Explicit clear resets validity.
	hdau_rate_replay_clear(cache);
	assert(!cache.valid);
	assert(!hdau_rate_replay_should_apply(cache, true, true));
}

} // namespace

int main() {
	testProbeGateAndRdna4Siblings();
	testBindDecisionAndWatchdogRegression();
	testRateReplayCache();
	printf("hdau_gate_test: PASS\n");
	return 0;
}
