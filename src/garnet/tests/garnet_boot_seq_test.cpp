// Host unit tests for pure boot sequencing, default-ON latch helper, and ABI 4 display ops shape.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "amd/garnet_boot_default_pure.h"
#include "amd/garnet_boot_seq_pure.h"
#include "amd/native_disp_pure.h"

static int gFail = 0, gRun = 0;

static void expect(bool ok, const char *what) {
	gRun++;
	if (!ok) {
		gFail++;
		std::printf("FAIL: %s\n", what);
	}
}

static void expect_u(const char *what, uint64_t got, uint64_t want) {
	gRun++;
	if (got != want) {
		gFail++;
		std::printf("FAIL: %s: got %llu want %llu\n", what,
		            (unsigned long long)got, (unsigned long long)want);
	}
}

static void test_boot_default() {
	using garnetboot::on_unless_zero;
	expect(on_unless_zero(false, 0u), "absent (v=0) defaults ON");
	expect(on_unless_zero(false, 1u), "absent (v=1) defaults ON");
	expect(on_unless_zero(false, 2u), "absent (v=2) defaults ON");
	expect(!on_unless_zero(true, 0u), "explicit =0 disables");
	expect(on_unless_zero(true, 1u), "explicit =1 enables");
	expect(on_unless_zero(true, 2u), "explicit =2 enables");
	expect(on_unless_zero(true, 0xFFFFFFFFu), "explicit =0xFFFFFFFF enables");

	// Display latch and ABI 4 ops shape agree with default-ON and 160-byte table.
	expect_u("disp latch absent -> ON", rdna4disp::latch_value(false, 0u), rdna4disp::kLatchOn);
	expect_u("disp latch =0 -> OFF", rdna4disp::latch_value(true, 0u), rdna4disp::kLatchOff);
	expect_u("disp latch =1 -> ON", rdna4disp::latch_value(true, 1u), rdna4disp::kLatchOn);
	expect_u("disp latch =2 -> ON", rdna4disp::latch_value(true, 2u), rdna4disp::kLatchOn);

	const rdna4disp::OpsShape onShape = rdna4disp::ops_shape(true);
	const rdna4disp::OpsShape offShape = rdna4disp::ops_shape(false);
	expect_u("ops_shape(true) abi", onShape.abi, GARNET_METAL_ABI);
	expect_u("ops_shape(true) size", onShape.size, GARNET_METAL_OPS_V4);
	expect_u("ops_shape(true) dispFlags", onShape.dispFlags, GARNET_DISP_F_ON);
	expect_u("ops_shape(false) abi", offShape.abi, GARNET_METAL_ABI);
	expect_u("ops_shape(false) size", offShape.size, GARNET_METAL_OPS_V4);
	expect_u("ops_shape(false) dispFlags", offShape.dispFlags, 0u);
}

static garnetboot::Pre good_pre() {
	garnetboot::Pre p {};
	p.metalOn = true;
	p.stageFull = true;
	p.s1bOk = true;
	p.hung = false;
	p.auxOn = true;
	p.dispNub = false;
	p.m6 = false;
	return p;
}

static void test_precheck() {
	using namespace garnetboot;
	expect(precheck(good_pre()) == Reason::None, "all healthy passes precheck");

	// Each single refusal flips to its exact reason.
	{ Pre p = good_pre(); p.metalOn = false; expect(precheck(p) == Reason::MetalOff, "metalOff alone"); }
	{ Pre p = good_pre(); p.stageFull = false; expect(precheck(p) == Reason::StageOff, "stageOff alone"); }
	{ Pre p = good_pre(); p.s1bOk = false; expect(precheck(p) == Reason::S1b, "s1b alone"); }
	{ Pre p = good_pre(); p.hung = true; expect(precheck(p) == Reason::Hung, "hung alone"); }
	{ Pre p = good_pre(); p.auxOn = false; expect(precheck(p) == Reason::AuxOff, "auxOff alone"); }
	{ Pre p = good_pre(); p.dispNub = true; p.m6 = false; expect(precheck(p) == Reason::DispNub, "dispNub without m6"); }
	{ Pre p = good_pre(); p.dispNub = true; p.m6 = true; expect(precheck(p) == Reason::None, "dispNub with m6 passes"); }

	// Strict priority order: metal > stage > s1b > hung > aux > dispNub&&!m6.
	{ Pre p = good_pre(); p.metalOn = false; p.stageFull = false; p.s1bOk = false; p.hung = true; p.auxOn = false; p.dispNub = true;
	  expect(precheck(p) == Reason::MetalOff, "order: metal first"); }
	{ Pre p = good_pre(); p.stageFull = false; p.s1bOk = false; p.hung = true; p.auxOn = false; p.dispNub = true;
	  expect(precheck(p) == Reason::StageOff, "order: stage before s1b"); }
	{ Pre p = good_pre(); p.s1bOk = false; p.hung = true; p.auxOn = false; p.dispNub = true;
	  expect(precheck(p) == Reason::S1b, "order: s1b before hung"); }
	{ Pre p = good_pre(); p.hung = true; p.auxOn = false; p.dispNub = true;
	  expect(precheck(p) == Reason::Hung, "order: hung before aux"); }
	{ Pre p = good_pre(); p.auxOn = false; p.dispNub = true;
	  expect(precheck(p) == Reason::AuxOff, "order: aux before dispNub"); }

	// Exhaustive 128-state sweep: exactly 3 combinations admit (m6=0/dispNub=0, m6=1/dispNub=0, m6=1/dispNub=1).
	uint32_t passed = 0;
	for (uint32_t m = 0; m < 128u; ++m) {
		Pre p {};
		p.metalOn = (m & 1u) != 0;
		p.stageFull = (m & 2u) != 0;
		p.s1bOk = (m & 4u) != 0;
		p.hung = (m & 8u) != 0;
		p.auxOn = (m & 16u) != 0;
		p.dispNub = (m & 32u) != 0;
		p.m6 = (m & 64u) != 0;
		const bool wantOk = p.metalOn && p.stageFull && p.s1bOk && !p.hung && p.auxOn && (!p.dispNub || p.m6);
		const Reason r = precheck(p);
		expect((r == Reason::None) == wantOk, "exhaustive precheck admits iff all gates pass");
		if (r == Reason::None) passed++;
	}
	expect_u("exactly 3 of 128 precheck combinations pass", passed, 3u);
}

static void test_step_fits_and_link_admits() {
	using namespace garnetboot;
	expect(kHoldCapMs == 15000u && kFbWaitMs == 5000u && kWranglerWaitMs == 3000u &&
	       kAccelWaitMs == 2000u && kAccelLoadWaitMs == 3000u,
	       "budget constants match hold cap");
	expect(kFbWaitMs + kWranglerWaitMs + kAccelWaitMs + kAccelLoadWaitMs < kHoldCapMs,
	       "sum of step budgets fits strictly inside hold cap");

	expect(step_fits(0u, 0u), "0 + 0 fits");
	expect(step_fits(0u, kHoldCapMs), "0 + cap fits");
	expect(!step_fits(0u, kHoldCapMs + 1u), "0 + cap + 1 exceeds");
	expect(step_fits(kHoldCapMs - kAccelWaitMs, kAccelWaitMs), "exact remaining fits");
	expect(!step_fits(kHoldCapMs - kAccelWaitMs + 1u, kAccelWaitMs), "1 ms over remaining refused");
	expect(step_fits(kHoldCapMs, 0u), "at cap with 0 step fits");
	expect(!step_fits(kHoldCapMs, 1u), "at cap with 1 ms step refused");
	expect(!step_fits(kHoldCapMs + 1u, 0u), "past cap with 0 step refused");
	expect(!step_fits(UINT64_MAX, 0u), "UINT64_MAX elapsed does not overflow");
	expect(!step_fits(UINT64_MAX, 1u), "UINT64_MAX + 1 does not wrap");
	expect(!step_fits(UINT64_MAX - 10u, kFbWaitMs), "near-UINT64_MAX + step does not wrap");

	const State allStates[] = {
		State::Idle, State::Holding, State::Linking, State::Armed,
		State::ReadyHeadless, State::Skipped, State::Failed,
	};
	for (State s : allStates) {
		for (int held = 0; held < 2; ++held) {
			const bool want = (s == State::Linking) && (held != 0);
			expect(link_admits(s, held != 0) == want, "link_admits true only for Linking && holdHeld");
		}
	}
}

static void test_tokens() {
	using namespace garnetboot;
	const State states[] = {
		State::Idle, State::Holding, State::Linking, State::Armed,
		State::ReadyHeadless, State::Skipped, State::Failed,
	};
	std::set<std::string> stSeen;
	for (State s : states) {
		const char *tok = state_token(s);
		expect(tok != nullptr && tok[0] != '\0' && std::strcmp(tok, "UNKNOWN") != 0, "valid state token");
		stSeen.insert(tok);
	}
	expect_u("all 7 state tokens are distinct", stSeen.size(), 7u);
	expect(std::strcmp(state_token(static_cast<State>(250)), "UNKNOWN") == 0, "invalid state token fallback");

	const Reason reasons[] = {
		Reason::None, Reason::MetalOff, Reason::StageOff, Reason::S1b, Reason::Hung,
		Reason::AuxOff, Reason::DispNub, Reason::NoFramebuffer, Reason::NoWrangler,
		Reason::Agdc, Reason::AccelTimeout, Reason::Adopt, Reason::Arm,
		Reason::HoldTimeout, Reason::Stopped,
	};
	std::set<std::string> rsSeen;
	for (Reason r : reasons) {
		const char *tok = reason_token(r);
		expect(tok != nullptr && tok[0] != '\0' && std::strcmp(tok, "unknown") != 0, "valid reason token");
		rsSeen.insert(tok);
	}
	expect_u("all 15 reason tokens are distinct", rsSeen.size(), 15u);
	expect(std::strcmp(reason_token(static_cast<Reason>(250)), "unknown") == 0, "invalid reason token fallback");
}

static void test_release_once_race() {
	using garnetboot::release_once;
	expect(!release_once(nullptr), "null pointer returns false");
	uint32_t zero = 0u;
	expect(!release_once(&zero) && zero == 0u, "release_once on 0 returns false");
	uint32_t two = 2u;
	expect(!release_once(&two) && two == 2u, "release_once only transitions 1 -> 0");

	constexpr int kThreads = 8;
	constexpr int kRounds = 200;
	for (int round = 0; round < kRounds; ++round) {
		uint32_t held = 1u;
		std::atomic<int> ready { 0 };
		std::atomic<bool> go { false };
		std::atomic<int> winners { 0 };
		std::vector<std::thread> workers;
		workers.reserve(kThreads);
		for (int t = 0; t < kThreads; ++t) {
			workers.emplace_back([&]() {
				ready.fetch_add(1, std::memory_order_acq_rel);
				while (!go.load(std::memory_order_acquire)) {}
				if (release_once(&held)) winners.fetch_add(1, std::memory_order_relaxed);
			});
		}
		while (ready.load(std::memory_order_acquire) < kThreads) {}
		go.store(true, std::memory_order_release);
		for (auto &th : workers) th.join();
		if (winners.load() != 1 || held != 0u) {
			expect(false, "8-thread release_once race must have exactly one winner and clear held");
			return;
		}
	}
	expect(true, "8-thread release_once race had exactly one winner across 200 rounds");
}

int main() {
	test_boot_default();
	test_precheck();
	test_step_fits_and_link_admits();
	test_tokens();
	test_release_once_race();
	std::printf("garnet_boot_seq_test: %d checks, %d failed\n", gRun, gFail);
	return gFail == 0 ? 0 : 1;
}
