// dcn41_ddc_sleep_test.cpp — Host tests for DCN 4.01 DDC pad switching and S3 sleep/wake state.
#include <cstdint>
#include <cstdio>
#include <vector>

#include "dcn41_allow.h"
#include "amd/rdna4_sleep_pure.h"
#include "dcn/dcn41_ddc_pad_pure.h"

namespace {

constexpr uint32_t kSeg2Base = 0x000034c0u;

int gChecks = 0;
int gFails = 0;

void check(bool cond, const char *msg) {
	++gChecks;
	if (!cond) {
		++gFails;
		std::printf("FAIL: %s\n", msg);
	}
}

struct RegOp {
	uint32_t offset;
	uint32_t value;
};

struct MockDdcHw {
	uint32_t regs[0x4000] {};
	std::vector<RegOp> writes;
	std::vector<uint32_t> sleepsMs;

	static uint32_t rd(void *cookie, uint32_t seg2Off) {
		const auto *self = static_cast<const MockDdcHw *>(cookie);
		const uint32_t absDw = kSeg2Base + seg2Off;
		check(!dcn41_is_read_hazard(absDw), "DDC pad read avoids read hazard");
		return (seg2Off < 0x4000u) ? self->regs[seg2Off] : 0xffffffffu;
	}

	static bool wr(void *cookie, uint32_t seg2Off, uint32_t val) {
		auto *self = static_cast<MockDdcHw *>(cookie);
		const uint32_t absDw = kSeg2Base + seg2Off;
		check(dcn41_allow_classify(absDw, 0x20000u, nullptr, nullptr) == DCN41_ALLOW_OK,
		      "DDC pad write within dcn41 allowlist");
		check(!dcn41_is_read_hazard(absDw), "DDC pad write avoids hazard");
		self->writes.push_back(RegOp { seg2Off, val });
		if (seg2Off < 0x4000u) self->regs[seg2Off] = val;
		return true;
	}

	static void sleep_ms(void *cookie, uint32_t ms) {
		static_cast<MockDdcHw *>(cookie)->sleepsMs.push_back(ms);
	}

	rdna4ddcpad::DdcPadHw hw() {
		return rdna4ddcpad::DdcPadHw { this, &MockDdcHw::rd, &MockDdcHw::wr, &MockDdcHw::sleep_ms };
	}

	void clearLog() {
		writes.clear();
		sleepsMs.clear();
	}
};

void test_ddc_pad_modes_all_lines() {
	for (uint8_t line = 0u; line < rdna4ddcpad::kMaxDdcLines; ++line) {
		MockDdcHw mock;
		const uint32_t rMask = rdna4ddcpad::ddc_mask_reg(line);
		// Start with AUX pad mode set and pull-downs off; switch to I2C mode.
		mock.regs[rMask] = rdna4ddcpad::kGpioDdcAuxPadMode;
		mock.regs[rdna4ddcpad::kSeg2GpioAuxCtrl5] = 0u;
		mock.regs[rdna4ddcpad::kSeg2PhyAuxCntl] = 0xffffffffu & ~0x3ffffu;

		check(rdna4ddcpad::set_ddc_pad_mode(mock.hw(), line, true), "switch to I2C succeeds");
		check(mock.sleepsMs.size() == 2u && mock.sleepsMs[0] == 3u && mock.sleepsMs[1] == 2u,
		      "I2C switch sleeps 3ms after PD enable and 2ms before clearing AUX_PAD_MODE");
		check((mock.regs[rMask] & rdna4ddcpad::kGpioDdcPdEn) == rdna4ddcpad::kGpioDdcPdEn,
		      "PD enable bits remain set");
		check((mock.regs[rMask] & rdna4ddcpad::kGpioDdcAuxPadMode) == 0u,
		      "AUX_PAD_MODE cleared for I2C");
		check((mock.regs[rdna4ddcpad::kSeg2GpioAuxCtrl5] & rdna4ddcpad::ddc_i2c_mode_bit(line)) != 0u,
		      "AUX_CTRL_5 I2C mode bit set");
		const uint32_t shift = rdna4ddcpad::aux_rxsel_shift(line);
		check(((mock.regs[rdna4ddcpad::kSeg2PhyAuxCntl] >> shift) & 3u) == 1u,
		      "PHY_AUX_CNTL RXSEL set to 1");

		// Switch back to AUX mode.
		mock.clearLog();
		check(rdna4ddcpad::set_ddc_pad_mode(mock.hw(), line, false), "switch to AUX succeeds");
		check(mock.sleepsMs.empty(), "AUX switch needs no discharge sleeps");
		check((mock.regs[rMask] & rdna4ddcpad::kGpioDdcAuxPadMode) != 0u,
		      "AUX_PAD_MODE restored");
		check((mock.regs[rdna4ddcpad::kSeg2GpioAuxCtrl5] & rdna4ddcpad::ddc_i2c_mode_bit(line)) == 0u,
		      "AUX_CTRL_5 I2C mode bit cleared");
	}

	// Refusal cases: out-of-range line, 0xffffffff readback.
	MockDdcHw badMock;
	badMock.regs[rdna4ddcpad::ddc_mask_reg(0u)] = 0xffffffffu;
	check(!rdna4ddcpad::set_ddc_pad_mode(badMock.hw(), 4u, false), "line >= 4 refused");
	check(!rdna4ddcpad::set_ddc_pad_mode(badMock.hw(), 0u, false), "0xffffffff mask readback refused");
	check(!rdna4ddcpad::set_ddc_pad_mode(rdna4ddcpad::DdcPadHw {}, 0u, false), "null callbacks refused");
}

void test_sleep_state_machine() {
	rdna4sleep::State st;

	auto a1 = st.on_message(rdna4sleep::Message::WillSleep);
	check(st.phase == rdna4sleep::Phase::Sleeping && st.sleepCount == 1u,
	      "WillSleep enters Sleeping");
	check(a1.logPci && a1.quiesceEngines && !a1.recoverDisplayPads,
	      "WillSleep actions");
	auto aAbort = st.on_message(rdna4sleep::Message::WillNotSleep);
	check(st.phase == rdna4sleep::Phase::Awake && st.abortedSleepCount == 1u,
	      "WillNotSleep returns to Awake");
	check(aAbort.resumeEngines && !aAbort.recoverDisplayPads, "WillNotSleep resumes without wake recovery");

	(void)st.on_message(rdna4sleep::Message::WillSleep);
	auto aWillPow = st.on_message(rdna4sleep::Message::WillPowerOn);
	check(st.phase == rdna4sleep::Phase::Waking && st.coldWakePending && aWillPow.logPci,
	      "WillPowerOn arms coldWakePending");
	auto aHasPow = st.on_message(rdna4sleep::Message::HasPoweredOn);
	check(st.phase == rdna4sleep::Phase::Awake && !st.coldWakePending && st.wakeCount == 1u,
	      "HasPoweredOn restores Awake");
	check(aHasPow.logPci && aHasPow.resumeEngines && aHasPow.recoverDisplayPads,
	      "HasPoweredOn requests pad recovery");
}

void test_ddc_probe_order_and_pad_state() {
	uint32_t order[rdna4ddcpad::kMaxDdcLines] {};
	// HDMI on DDC0 (AIB board layout) probes DDC0 first and still covers all 0..3.
	uint32_t n = rdna4ddcpad::build_ddc_probe_order(0u, 1u, -1, order);
	check(n == 4u && order[0] == 0u && order[1] == 1u && order[2] == 2u && order[3] == 3u,
	      "build_ddc_probe_order prioritizes hpdHint=0, linkHint=1, then remaining lines");
	// HDMI on DDC2 with distinct linkHint=0 probes 2, 0, 1, 3 without skipping DDC0/DDC1.
	n = rdna4ddcpad::build_ddc_probe_order(2u, 0u, -1, order);
	check(n == 4u && order[0] == 2u && order[1] == 0u && order[2] == 1u && order[3] == 3u,
	      "build_ddc_probe_order covers DDC0 and DDC1 without duplicates");
	// Passive DP++ exactLine=1 probes only DDC1.
	n = rdna4ddcpad::build_ddc_probe_order(3u, 2u, 1, order);
	check(n == 1u && order[0] == 1u, "build_ddc_probe_order honors exactLine for passive DP++");

	MockDdcHw mmio;
	mmio.regs[rdna4ddcpad::ddc_mask_reg(0u)] = rdna4ddcpad::kGpioDdcAuxPadMode;
	mmio.regs[rdna4ddcpad::ddc_mask_reg(1u)] = 0u;
	mmio.regs[rdna4ddcpad::kSeg2GpioAuxCtrl5] = 0u;
	mmio.regs[rdna4ddcpad::kSeg2PhyAuxCntl] = 0u;
	rdna4ddcpad::DdcPadHw hw = mmio.hw();
	bool isAux = false;
	check(rdna4ddcpad::is_ddc_pad_aux(hw, 0u, &isAux) && isAux, "is_ddc_pad_aux detects AUX mode on DDC0");
	check(rdna4ddcpad::is_ddc_pad_aux(hw, 1u, &isAux) && !isAux, "is_ddc_pad_aux detects I2C mode on DDC1");
	// Switch AUX pad to I2C, simulate miss, restore to AUX.
	check(rdna4ddcpad::set_ddc_pad_mode(hw, 0u, true) && rdna4ddcpad::is_ddc_pad_aux(hw, 0u, &isAux) && !isAux,
	      "switching DDC0 to I2C clears AUX pad mode");
	check(rdna4ddcpad::set_ddc_pad_mode(hw, 0u, false) && rdna4ddcpad::is_ddc_pad_aux(hw, 0u, &isAux) && isAux,
	      "restoring DDC0 returns pad to AUX mode");
}

} // namespace

int main() {
	test_ddc_pad_modes_all_lines();
	test_ddc_probe_order_and_pad_state();
	test_sleep_state_machine();
	std::printf("dcn41_ddc_sleep_test: %d checks, %d failed\n", gChecks, gFails);
	return gFails ? 1 : 0;
}
