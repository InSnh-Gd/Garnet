// dcn41_cursor_test.cpp — Host tests for DCN 4.01 128x128 hardware cursor helpers.
#include <cstdint>
#include <cstdio>
#include <vector>

#include "dcn41_allow.h"
#include "dcn/dcn41_cursor_pure.h"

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

struct RegWrite {
	uint32_t offset;
	uint32_t value;
};

struct MockCursorHw {
	uint32_t regs[0x4000] {};
	uint32_t seg3Regs[0x400] {};
	std::vector<RegWrite> writes;
	std::vector<uint32_t> reads;
	std::vector<RegWrite> seg3Writes;
	std::vector<uint32_t> seg3Reads;
	uint32_t writeAttempts { 0u };
	uint32_t failOnWriteNum { 0u }; // 0 = never fail
	uint32_t seg3WriteAttempts { 0u };
	uint32_t failOnSeg3WriteNum { 0u }; // 0 = never fail
	uint32_t lockStatusDelayPolls { 0u }; // polls returning bit8=0 before asserting bit8=1
	uint32_t lockStatusPollsSeen { 0u };
	uint32_t delayCalls { 0u };
	bool     deadLockRead { false };

	static bool isOtgMasterLock(uint32_t seg2Off) {
		for (uint32_t p = 0u; p < rdna4cursor::kCursorMaxPipes; ++p) {
			if (seg2Off == rdna4cursor::otg_reg(p, rdna4cursor::kSeg2OtgMasterUpdateLock)) return true;
		}
		return false;
	}

	static uint32_t rd(void *cookie, uint32_t seg2Off) {
		auto *self = static_cast<MockCursorHw *>(cookie);
		const uint32_t absDw = kSeg2Base + seg2Off;
		check(!dcn41_is_read_hazard(absDw), "cursor register read must not hit read hazard");
		self->reads.push_back(seg2Off);
		if (seg2Off >= 0x4000u) return 0xffffffffu;
		if (isOtgMasterLock(seg2Off)) {
			if (self->deadLockRead) return 0xffffffffu;
			uint32_t val = self->regs[seg2Off];
			if ((val & 1u) != 0u) {
				if (self->lockStatusPollsSeen < self->lockStatusDelayPolls) {
					++self->lockStatusPollsSeen;
					return val & ~rdna4cursor::kOtgUpdateLockStatusBit;
				}
				return val | rdna4cursor::kOtgUpdateLockStatusBit;
			}
			return val & ~rdna4cursor::kOtgUpdateLockStatusBit;
		}
		return self->regs[seg2Off];
	}

	static bool wr(void *cookie, uint32_t seg2Off, uint32_t value) {
		auto *self = static_cast<MockCursorHw *>(cookie);
		const uint32_t absDw = kSeg2Base + seg2Off;
		check(dcn41_allow_classify(absDw, 0x20000u, nullptr, nullptr) == DCN41_ALLOW_OK,
		      "cursor register write must be inside dcn41 allowlist");
		check(!dcn41_is_read_hazard(absDw),
		      "cursor register write must not hit Navi 44 hazard register");
		++self->writeAttempts;
		if (self->failOnWriteNum != 0u && self->writeAttempts == self->failOnWriteNum) {
			return false;
		}
		self->writes.push_back(RegWrite { seg2Off, value });
		if (seg2Off < 0x4000u) {
			self->regs[seg2Off] = value;
			if (isOtgMasterLock(seg2Off) && (value & 1u) != 0u) {
				self->lockStatusPollsSeen = 0u;
			}
		}
		return true;
	}

	static uint32_t rd3(void *cookie, uint32_t seg3Off) {
		auto *self = static_cast<MockCursorHw *>(cookie);
		const uint32_t absDw = rdna4cursor::kDefaultDmuSeg3Base + seg3Off;
		check(!dcn41_is_read_hazard(absDw), "cursor seg3 register read must not hit read hazard");
		self->seg3Reads.push_back(seg3Off);
		return (seg3Off < 0x400u) ? self->seg3Regs[seg3Off] : 0xffffffffu;
	}

	static bool wr3(void *cookie, uint32_t seg3Off, uint32_t value) {
		auto *self = static_cast<MockCursorHw *>(cookie);
		const uint32_t absDw = rdna4cursor::kDefaultDmuSeg3Base + seg3Off;
		check(dcn41_allow_classify(absDw, 0x20000u, nullptr, nullptr) == DCN41_ALLOW_OK,
		      "cursor seg3 register write must be inside dcn41 allowlist");
		check(!dcn41_is_read_hazard(absDw),
		      "cursor seg3 register write must not hit Navi 44 hazard register");
		++self->seg3WriteAttempts;
		if (self->failOnSeg3WriteNum != 0u && self->seg3WriteAttempts == self->failOnSeg3WriteNum) {
			return false;
		}
		self->seg3Writes.push_back(RegWrite { seg3Off, value });
		if (seg3Off < 0x400u) {
			self->seg3Regs[seg3Off] = value;
		}
		return true;
	}

	static void delay(void *cookie, uint32_t /*us*/) {
		auto *self = static_cast<MockCursorHw *>(cookie);
		++self->delayCalls;
	}

	rdna4cursor::CursorHw hw() {
		return rdna4cursor::CursorHw { this, &MockCursorHw::rd, &MockCursorHw::wr, &MockCursorHw::delay,
		                               nullptr, nullptr };
	}

	rdna4cursor::CursorHw hwWithSeg3() {
		return rdna4cursor::CursorHw { this, &MockCursorHw::rd, &MockCursorHw::wr, &MockCursorHw::delay,
		                               &MockCursorHw::rd3, &MockCursorHw::wr3 };
	}

	void clearLog() {
		writes.clear();
		reads.clear();
		seg3Writes.clear();
		seg3Reads.clear();
		writeAttempts = 0u;
		failOnWriteNum = 0u;
		seg3WriteAttempts = 0u;
		failOnSeg3WriteNum = 0u;
		lockStatusDelayPolls = 0u;
		lockStatusPollsSeen = 0u;
		delayCalls = 0u;
		deadLockRead = false;
	}
};

void test_mall_cursor_uses_padded_footprint() {
	using namespace rdna4cursor;
	check(cursor_pitch_for_width(32u) == 64u && cursor_pitch_for_width(64u) == 64u,
	      "widths <= 64 select 64-px cursor pitch");
	check(cursor_pitch_for_width(0u) == 128u && cursor_pitch_for_width(65u) == 128u &&
	      cursor_pitch_for_width(128u) == 128u,
	      "zero or >64 widths select 128-px cursor pitch");
	check(((cursor_control_word(true, 64u) >> 16) & 3u) == 0u,
	      "cursor_control_word encodes PITCH=0 (64 px) for width <= 64");
	check(((cursor_control_word(true, 65u) >> 16) & 3u) == 1u &&
	      ((cursor_control_word(true, 128u) >> 16) & 3u) == 1u,
	      "cursor_control_word encodes PITCH=1 (128 px) for width > 64");
	check(mall_cursor_bytes(false, 128u) == 0u, "hidden cursor allocates no CAB bytes");
	check(mall_cursor_bytes(true, 32u) == 0u, "16 KiB cursor fits SRAM (2-arg compat)");
	check(mall_cursor_bytes(true, 33u) == 131072u, "CAB reserves one block plus alignment slack for 128-px pitch");
	check(mall_cursor_bytes(true, 128u) == 131072u, "128x128 ARGB cursor uses two CAB blocks");
	check(mall_cursor_bytes(true, 64u, 64u) == 0u, "64x64 HiDPI cursor fits 16 KiB SRAM at 64-px pitch");
	check(mall_cursor_bytes(true, 64u, 65u) == 131072u, "64x65 cursor exceeds 16 KiB SRAM");
	check(mall_cursor_bytes(true, 128u, 32u) == 0u, "128x32 cursor fits 16 KiB SRAM at 128-px pitch");
	check(mall_cursor_bytes(true, 128u, 33u) == 131072u, "128x33 cursor exceeds 16 KiB SRAM");
	check(mall_cursor_bytes(true, 128u, 64u) == 131072u, "128x64 cursor exceeds 16 KiB SRAM");
	check(mall_cursor_subvp_eligible(false, 0u, 0u), "hidden cursor does not limit SubVP");
	check(mall_cursor_subvp_eligible(true, 64u, 32u), "64x32 cursor permits SubVP");
	check(mall_cursor_subvp_eligible(true, 64u, 64u), "64x64 HiDPI cursor fits SRAM and permits SubVP");
	check(!mall_cursor_subvp_eligible(true, 64u, 65u), "64x65 cursor exceeds SRAM and fails SubVP");
	check(mall_cursor_subvp_eligible(true, 128u, 32u), "128x32 cursor fits SRAM and permits SubVP");
	check(!mall_cursor_subvp_eligible(true, 128u, 33u), "128x33 cursor exceeds SRAM and fails SubVP");
	check(!mall_cursor_subvp_eligible(true, 128u, 64u), "128x64 cursor exceeds SRAM and fails SubVP");
	check(!mall_cursor_subvp_eligible(true, 0u, 0u), "SubVP rejects unknown visible cursor geometry");
	check(mall_cursor_select(0xffu, 0u, true, 64u, 128u, false) == 0xfbu, "no allocation clears only the cursor bit");
	check(mall_cursor_select(0xffu, 131071u, true, 64u, 128u, false) == 0xfbu, "undersized allocation cannot cache the cursor");
	check(mall_cursor_select(0xffu, 131072u, false, 64u, 128u, false) == 0xfbu, "hidden cursor does not request MALL");
	check(mall_cursor_select(0xffu, 131072u, true, 64u, 64u, false) == 0xfbu, "64x64 SRAM-fitting cursor never requests MALL");
	check(mall_cursor_select(0xffu, 131072u, true, 64u, 128u, true) == 0xfbu, "phantom never requests cursor MALL");
	check(mall_cursor_select(0xffu, 131072u, true, 64u, 129u, false) == 0xfbu, "unknown cursor geometry does not request MALL");
	check(mall_cursor_select(0xfbu, 131072u, true, 64u, 128u, false) == 0xffu, "confirmed allocation enables only the cursor bit");
	check(mall_cursor_select(0xfbu, 131072u, true, 128u, 64u, false) == 0xffu, "128x64 CAB allocation enables cursor MALL bit");

	MockCursorHw mock;
	CursorPlaneConfig cursor { 0u, 0x0080017ea000ull, 64u, 128u,
		0, 0, 0u, 0u, 594000u, true };
	mock.regs[kSeg2HubpMallConfig] = 0x15u;
	check(program_cursor_plane(mock.hw(), cursor), "restore visible cursor without a CAB allocation");
	check(mock.regs[kSeg2HubpMallConfig] == 0x11u, "cursor restore clears only unsupported cursor MALL");
	mock.regs[kSeg2HubpMallConfig] = 0x15u;
	check(move_cursor_plane(mock.hw(), cursor, true), "show cursor without a CAB allocation");
	check(mock.regs[kSeg2HubpMallConfig] == 0x11u, "show clears a previous cursor MALL selection");
	mock.regs[kSeg2HubpMallConfig] = 0x15u;
	cursor.enabled = false;
	check(move_cursor_plane(mock.hw(), cursor, true), "hide cursor");
	check(mock.regs[kSeg2HubpMallConfig] == 0x11u, "hide clears a previous cursor MALL selection");
	mock.regs[kSeg2HubpMallConfig] = 0x15u;
	check(disable_cursor_plane(mock.hw(), 0u), "disable cursor");
	check(mock.regs[kSeg2HubpMallConfig] == 0x11u, "disable clears only cursor MALL");
	mock.regs[kSeg2HubpMallConfig] = 0xffffffffu;
	cursor.enabled = true;
	check(!program_cursor_plane(mock.hw(), cursor), "dead MALL register read refuses cursor programming");
	check(mock.regs[kSeg2HubpMallConfig] == 0xffffffffu, "dead MALL register read is never written back");
	check(mock.regs[kSeg2OtgMasterUpdateLock] == 0u, "dead MALL read releases update lock");
	check(!move_cursor_plane(mock.hw(), cursor, true), "dead MALL read refuses show");
	check(!disable_cursor_plane(mock.hw(), 0u), "disable reports dead MALL read");
	check((mock.regs[kSeg2HubpCursorControl] & 1u) == 0u, "dead MALL read still leaves cursor disabled");
	mock.regs[kSeg2HubpCursorControl] = cursor_control_word(true);
	mock.regs[kSeg2DppCursorCmControl] = cursor_cm_control_word(true);
	cursor.enabled = false;
	check(!program_cursor_plane(mock.hw(), cursor), "program disabled cursor reports dead MALL read");
	check((mock.regs[kSeg2HubpCursorControl] & 1u) == 0u &&
	      (mock.regs[kSeg2DppCursorCmControl] & 1u) == 0u, "disabled programming attempts both hides despite MALL failure");
}

void test_allowlist_and_program_all_pipes() {
	for (uint32_t pipe = 0u; pipe < rdna4cursor::kCursorMaxPipes; ++pipe) {
		MockCursorHw mock;
		const uint32_t primLo = rdna4cursor::hubp_reg(pipe, rdna4cursor::kSeg2HubpPrimaryAddr);
		const uint32_t primHi = rdna4cursor::hubp_reg(pipe, rdna4cursor::kSeg2HubpPrimaryAddrHigh);
		check(!dcn41_is_read_hazard(kSeg2Base + primLo), "primary addr low readable");
		check(!dcn41_is_read_hazard(kSeg2Base + primHi), "primary addr high readable");

		const uint32_t mallReg = rdna4cursor::hubp_reg(pipe, rdna4cursor::kSeg2HubpMallConfig);
		mock.regs[mallReg] = 0xffu;
		const uint32_t cmCtlReg = rdna4cursor::dpp_reg(pipe, rdna4cursor::kSeg2DppCmControl);
		const uint32_t cmHdrReg = rdna4cursor::dpp_reg(pipe, rdna4cursor::kSeg2DppCmHdrMultCoef);
		mock.regs[cmCtlReg] = 0x101u; // Realistic GOP/reset CM_BYPASS=1 (+ pending bit)
		mock.regs[cmHdrReg] = 0u;

		rdna4cursor::CursorPlaneConfig cfg {};
		cfg.pipe = pipe;
		cfg.mcAddr = 0x0080017ea000ull;
		cfg.width = 64u;
		cfg.height = 128u;
		cfg.x = 200;
		cfg.y = 100;
		cfg.hotX = 8u;
		cfg.hotY = 12u;
		cfg.pixClkKhz = 148500u;
		cfg.enabled = true;

		check(rdna4cursor::program_cursor_plane(mock.hw(), cfg), "program_cursor_plane succeeds");
		check(!mock.writes.empty(), "program emits writes");
		check(mock.writes.front().offset == rdna4cursor::otg_reg(pipe, rdna4cursor::kSeg2OtgMasterUpdateLock) &&
		          mock.writes.front().value == 1u,
		      "first write locks OTG master update lock");
		check(mock.writes.back().offset == rdna4cursor::otg_reg(pipe, rdna4cursor::kSeg2OtgMasterUpdateLock) &&
		          mock.writes.back().value == 0u,
		      "last write unlocks OTG master update lock");

		// USE_MALL_FOR_CURSOR (bit 2) cleared, other bits preserved.
		check(mock.regs[mallReg] == 0xfbu, "USE_MALL_FOR_CURSOR=0 cleared via RMW");

		// CM_CONTROL.CM_BYPASS cleared and CM sub-blocks initialized to identity on all pipes.
		check(mock.regs[cmCtlReg] == 0x100u, "CM_CONTROL.CM_BYPASS cleared while preserving upper bits");
		check(mock.regs[cmHdrReg] == rdna4cursor::kCmHdrMultOne, "CM_HDR_MULT_COEF programmed to 1.0");
		check(mock.regs[rdna4cursor::dpp_reg(pipe, rdna4cursor::kSeg2DppCmPostCscControl)] == 0u &&
		      mock.regs[rdna4cursor::dpp_reg(pipe, rdna4cursor::kSeg2DppCmBiasCrR)] == 0u &&
		      mock.regs[rdna4cursor::dpp_reg(pipe, rdna4cursor::kSeg2DppCmBiasYgCbB)] == 0u &&
		      mock.regs[rdna4cursor::dpp_reg(pipe, rdna4cursor::kSeg2DppCmDealpha)] == 0u &&
		      mock.regs[rdna4cursor::dpp_reg(pipe, rdna4cursor::kSeg2DppCmGamcorControl)] == 0u,
		      "CM sub-blocks reset to identity bypass");

		// CURSOR_SETTINGS CHUNK_HDL_ADJUST=3
		check(mock.regs[rdna4cursor::hubp_reg(pipe, rdna4cursor::kSeg2HubpCursorSettings)] == (3u << 8),
		      "CHUNK_HDL_ADJUST=3");

		// CURSOR_CONTROL: EN=1, REQ_MODE=1(bit2), MODE=2(bits9:8), PITCH=0(64px bits17:16), LINES=3(8 lines bits25:24)
		const uint32_t wantCtrl64 = 1u | (1u << 2) | (2u << 8) | (0u << 16) | (3u << 24);
		check(mock.regs[rdna4cursor::hubp_reg(pipe, rdna4cursor::kSeg2HubpCursorControl)] == wantCtrl64,
		      "CURSOR_CONTROL fields match EN=1 REQ_MODE=1 ARGB PITCH=64 LINES=8 for 64-wide cursor");

		// Verify >64 wide selects PITCH=1 (128 px) and 1-based CURSOR_SIZE.
		cfg.width = 96u;
		check(rdna4cursor::program_cursor_plane(mock.hw(), cfg), "program_cursor_plane 96-wide succeeds");
		const uint32_t wantCtrl128 = 1u | (1u << 2) | (2u << 8) | (1u << 16) | (2u << 24);
		check(mock.regs[rdna4cursor::hubp_reg(pipe, rdna4cursor::kSeg2HubpCursorControl)] == wantCtrl128,
		      "CURSOR_CONTROL fields match PITCH=128 for >64-wide cursor");
		check(mock.regs[rdna4cursor::hubp_reg(pipe, rdna4cursor::kSeg2HubpCursorSize)] ==
		          (128u | (96u << 16)),
		      "cursor size encodes 1-based 96x128");
		cfg.width = 64u;
		check(rdna4cursor::program_cursor_plane(mock.hw(), cfg), "restore 64-wide cursor");

		// Address split
		check(mock.regs[rdna4cursor::hubp_reg(pipe, rdna4cursor::kSeg2HubpCursorAddr)] == 0x017ea000u,
		      "cursor addr low");
		check(mock.regs[rdna4cursor::hubp_reg(pipe, rdna4cursor::kSeg2HubpCursorAddrHigh)] == 0x80u,
		      "cursor addr high");

		// Size (DCN 4.01 1-based 9-bit fields: height=128, width=64)
		check(mock.regs[rdna4cursor::hubp_reg(pipe, rdna4cursor::kSeg2HubpCursorSize)] ==
		          (128u | (64u << 16)),
		      "cursor size encodes 1-based 64x128");

		// DPP scale/matrix/control
		check(mock.regs[rdna4cursor::dpp_reg(pipe, rdna4cursor::kSeg2DppCursorCmScaleGY)] == 0x3c00u,
		      "FP16 1.0 scale GY");
		check(mock.regs[rdna4cursor::dpp_reg(pipe, rdna4cursor::kSeg2DppCursorCmScaleRB)] == 0x3c00u,
		      "FP16 1.0 scale RB");
		check(mock.regs[rdna4cursor::dpp_reg(pipe, rdna4cursor::kSeg2DppCursorCmMatrix)] == 0u,
		      "CM matrix 0");
		const uint32_t wantCmCtrl = 1u | (1u << 2) | (2u << 4) | (1u << 7);
		check(mock.regs[rdna4cursor::dpp_reg(pipe, rdna4cursor::kSeg2DppCursorCmControl)] == wantCmCtrl,
		      "CM_CUR0_CONTROL fields match");

		// Also verify disable path on same pipe passes allowlist and brackets OTG lock.
		mock.clearLog();
		check(rdna4cursor::disable_cursor_plane(mock.hw(), pipe), "disable_cursor_plane succeeds");
		check(mock.writes.size() == 4u, "disable locks, writes 2 controls, unlocks when MALL already clear");
		check(mock.writes.front().offset == rdna4cursor::otg_reg(pipe, rdna4cursor::kSeg2OtgMasterUpdateLock) &&
		          mock.writes.front().value == 1u &&
		          mock.writes.back().offset == rdna4cursor::otg_reg(pipe, rdna4cursor::kSeg2OtgMasterUpdateLock) &&
		          mock.writes.back().value == 0u,
		      "disable brackets visibility writes with OTG master update lock");
		check(mock.regs[rdna4cursor::hubp_reg(pipe, rdna4cursor::kSeg2HubpCursorControl)] ==
		          rdna4cursor::cursor_control_word(false),
		      "disable clears CURSOR_ENABLE");
		check(mock.regs[rdna4cursor::dpp_reg(pipe, rdna4cursor::kSeg2DppCursorCmControl)] ==
		          rdna4cursor::cursor_cm_control_word(false),
		      "disable clears CUR0_EN");
	}
}

void test_position_and_hotspot_encoding() {
	rdna4cursor::EncodedPos pos {};
	// Positive coords: (1000, 500), hot (10, 20) -> tl=(990, 480), hx=0, hy=0
	rdna4cursor::encode_cursor_position(1000, 500, 64u, 64u, 10u, 20u, 148500u, &pos);
	check(pos.px == 990u && pos.py == 480u, "positive coords top-left");
	check(pos.hx == 0u && pos.hy == 0u, "positive coords zero hw hotspot");
	check(pos.posReg == (480u | (990u << 15)), "bit-15 X position encoding");
	check(pos.hotReg == 0u, "hotspot reg 0");
	check(pos.dstOffset == static_cast<uint32_t>((990ull * 50000ull) / 148500ull),
	      "dstXOffset formula");

	// Negative top-left: x=5, hotX=15 -> tlX=-10 -> px=0, hx=10
	// Large negative: y=-50, hotY=20 -> tlY=-70 on 32x48 -> py=0, hy=47 (curH - 1)
	rdna4cursor::encode_cursor_position(5, -50, 32u, 48u, 15u, 20u, 0u, &pos);
	check(pos.px == 0u && pos.py == 0u, "negative top-left clamps px/py to 0");
	check(pos.hx == 10u && pos.hy == 47u, "negative top-left clamps hw hotspot into [0, dim-1]");
	check(pos.hotReg == (47u | (10u << 16)), "hotspot reg bit layout");
	check(pos.dstOffset == 0u, "zero pixel clock produces dstOffset=0");
}

void test_move_visibility_only_controls() {
	MockCursorHw mock;
	rdna4cursor::CursorPlaneConfig cfg {};
	cfg.pipe = 0u;
	cfg.mcAddr = 0x8001000000ull;
	cfg.width = 64u;
	cfg.height = 64u;
	cfg.x = 300;
	cfg.y = 400;
	cfg.hotX = 4u;
	cfg.hotY = 4u;
	cfg.pixClkKhz = 594000u;
	cfg.enabled = true;

	// Pure move (visibilityChanged=false): lock, Pos, Hot, DstOff, unlock -> 5 writes, 0 control writes.
	check(rdna4cursor::move_cursor_plane(mock.hw(), cfg, false), "move without visibility change");
	check(mock.writes.size() == 5u, "5 writes on pure move (OTG lock + Pos/Hot/DstOff + OTG unlock)");
	check(mock.reads.size() == 1u && mock.reads[0] == rdna4cursor::kSeg2OtgMasterUpdateLock,
	      "pure move polls OTG_MASTER_UPDATE_LOCK.UPDATE_LOCK_STATUS");
	check(mock.writes.size() == 5u &&
	          mock.writes[0].offset == rdna4cursor::kSeg2OtgMasterUpdateLock && mock.writes[0].value == 1u &&
	          mock.writes[1].offset == rdna4cursor::kSeg2HubpCursorPosition &&
	          mock.writes[2].offset == rdna4cursor::kSeg2HubpCursorHotSpot &&
	          mock.writes[3].offset == rdna4cursor::kSeg2HubpCursorDstOffset &&
	          mock.writes[4].offset == rdna4cursor::kSeg2OtgMasterUpdateLock && mock.writes[4].value == 0u,
	      "pure move brackets Position, HotSpot, and DstOffset inside OTG_MASTER_UPDATE_LOCK");
	bool wroteCtrl = false;
	for (const auto &w : mock.writes) {
		if (w.offset == rdna4cursor::kSeg2HubpCursorControl ||
		    w.offset == rdna4cursor::kSeg2DppCursorCmControl) {
			wroteCtrl = true;
		}
	}
	check(!wroteCtrl, "pure move never writes control registers");

	// Pure move succeeds even without rdSeg2 and always unlocks on intermediate write failure.
	mock.clearLog();
	rdna4cursor::CursorHw writeOnlyHw = mock.hw();
	writeOnlyHw.rdSeg2 = nullptr;
	check(rdna4cursor::move_cursor_plane(writeOnlyHw, cfg, false), "pure move works with write-only CursorHw");
	mock.clearLog();
	mock.failOnWriteNum = 3u;
	check(!rdna4cursor::move_cursor_plane(mock.hw(), cfg, false), "pure move fails on injected write error");
	check(mock.writes.back().offset == rdna4cursor::kSeg2OtgMasterUpdateLock &&
	          mock.writes.back().value == 0u,
	      "failed pure move still releases OTG_MASTER_UPDATE_LOCK");

	// Delayed UPDATE_LOCK_STATUS poll spins via delayUs until bit 8 latches; dead bus fails closed.
	mock.clearLog();
	mock.lockStatusDelayPolls = 3u;
	check(rdna4cursor::move_cursor_plane(mock.hw(), cfg, false), "pure move succeeds after delayed lock status");
	check(mock.delayCalls == 3u && mock.reads.size() == 4u,
	      "lock_otg_master_update polls UPDATE_LOCK_STATUS and invokes delayUs until bit 8 sets");
	mock.clearLog();
	mock.deadLockRead = true;
	check(!rdna4cursor::move_cursor_plane(mock.hw(), cfg, false), "dead OTG lock read fails closed");
	check(mock.writes.size() == 2u &&
	          mock.writes.front().offset == rdna4cursor::kSeg2OtgMasterUpdateLock && mock.writes.front().value == 1u &&
	          mock.writes.back().offset == rdna4cursor::kSeg2OtgMasterUpdateLock && mock.writes.back().value == 0u,
	      "dead OTG lock read immediately unlocks without touching HUBP cursor registers");

	// Move WITH visibility change: lock, Pos, Hot, DstOff, CursorCtrl, CmCtrl, unlock -> 7 writes.
	mock.clearLog();
	cfg.enabled = false;
	check(rdna4cursor::move_cursor_plane(mock.hw(), cfg, true), "move with visibility change");
	check(mock.writes.size() == 7u, "7 writes on visibility toggle");
	check(mock.writes.front().offset == rdna4cursor::kSeg2OtgMasterUpdateLock &&
	          mock.writes.front().value == 1u &&
	          mock.writes.back().offset == rdna4cursor::kSeg2OtgMasterUpdateLock &&
	          mock.writes.back().value == 0u,
	      "visibility toggle brackets writes with OTG_MASTER_UPDATE_LOCK");
	check(mock.regs[rdna4cursor::kSeg2HubpCursorControl] == rdna4cursor::cursor_control_word(false, 64u),
	      "visibility off clears CURSOR_ENABLE while preserving 64-px pitch");
	check(mock.regs[rdna4cursor::kSeg2DppCursorCmControl] == rdna4cursor::cursor_cm_control_word(false),
	      "visibility off clears CUR0_EN");

	// Re-show via move_cursor_plane must preserve 64-px pitch, restore unity CM scale, and bracket with OTG lock.
	mock.regs[rdna4cursor::kSeg2DppCursorCmScaleGY] = 0u;
	mock.regs[rdna4cursor::kSeg2DppCursorCmScaleRB] = 0u;
	mock.regs[rdna4cursor::kSeg2DppCursorCmMatrix] = 1u;
	mock.clearLog();
	cfg.enabled = true;
	check(rdna4cursor::move_cursor_plane(mock.hw(), cfg, true), "re-show 64x64 cursor via move_cursor_plane");
	check(mock.writes.front().offset == rdna4cursor::kSeg2OtgMasterUpdateLock &&
	          mock.writes.front().value == 1u &&
	          mock.writes.back().offset == rdna4cursor::kSeg2OtgMasterUpdateLock &&
	          mock.writes.back().value == 0u,
	      "re-show brackets writes with OTG_MASTER_UPDATE_LOCK");
	check(mock.regs[rdna4cursor::kSeg2HubpCursorControl] == rdna4cursor::cursor_control_word(true, 64u) &&
	      ((mock.regs[rdna4cursor::kSeg2HubpCursorControl] >> 16) & 3u) == 0u,
	      "re-show preserves PITCH=0 (64 px) in CURSOR_CONTROL");
	check(mock.regs[rdna4cursor::kSeg2DppCursorCmScaleGY] == rdna4cursor::kFp16One &&
	          mock.regs[rdna4cursor::kSeg2DppCursorCmScaleRB] == rdna4cursor::kFp16One &&
	          mock.regs[rdna4cursor::kSeg2DppCursorCmMatrix] == 0u,
	      "re-show restores DPP cursor CM unity scale (prevents all-black cursor)");

	// Fail on intermediate write during visibility change: OTG lock must still be released.
	mock.clearLog();
	mock.failOnWriteNum = 3u;
	check(!rdna4cursor::move_cursor_plane(mock.hw(), cfg, true), "visibility move fails on injected write error");
	check(mock.writes.back().offset == rdna4cursor::kSeg2OtgMasterUpdateLock &&
	          mock.writes.back().value == 0u,
	      "OTG lock released after visibility move write failure");
}

void test_pack_64x128_hidpi_and_premult() {
	// Source 64x128 tight rows: fill pixel (x=63, y=127) with half-alpha cyan, (0,0) transparent, (1,0) opaque.
	std::vector<uint32_t> src(64u * 128u, 0x00123456u);
	src[0] = 0x00ff0000u;              // alpha=0 -> premult=0
	src[1] = 0xff112233u;              // alpha=255 -> unchanged
	src[127u * 64u + 63u] = 0x80ff8000u; // a=128, r=255->128, g=128->64, b=0

	std::vector<uint32_t> dst(rdna4cursor::kCursorPixels, 0xdeadbeefu);
	rdna4cursor::pack_cursor_128x128(src.data(), 64u, 128u, dst.data());

	check(dst[0] == 0u, "alpha 0 premultiplies to 0");
	check(dst[1] == 0xff112233u, "alpha 255 preserved");
	const uint32_t corner = dst[127u * 128u + 63u];
	const uint32_t wantR = (255u * 128u + 127u) / 255u;
	const uint32_t wantG = (128u * 128u + 127u) / 255u;
	check(corner == ((0x80u << 24) | (wantR << 16) | (wantG << 8)), "64x128 premultiply + 128 stride");
	check(dst[127u * 128u + 64u] == 0u && dst[64] == 0u, "padding columns beyond width=64 zeroed");

	// pack_cursor_surface packs <=64 wide at 64-px stride and >64 wide at 128-px stride.
	std::vector<uint32_t> src64(64u * 64u, 0u);
	src64[0] = 0xff112233u;
	src64[63u * 64u + 63u] = 0x80ff8000u;
	dst.assign(rdna4cursor::kCursorPixels, 0xdeadbeefu);
	rdna4cursor::pack_cursor_surface(src64.data(), 64u, 64u, dst.data());
	check(dst[0] == 0xff112233u &&
	      dst[63u * 64u + 63u] == ((0x80u << 24) | (wantR << 16) | (wantG << 8)) &&
	      dst[64u * 64u] == 0u,
	      "pack_cursor_surface packs 64x64 at 64-px stride and zeroes tail");

	std::vector<uint32_t> src96(96u * 40u, 0u);
	src96[39u * 96u + 95u] = 0xffaabbccu;
	dst.assign(rdna4cursor::kCursorPixels, 0xdeadbeefu);
	rdna4cursor::pack_cursor_surface(src96.data(), 96u, 40u, dst.data());
	check(dst[39u * 128u + 95u] == 0xffaabbccu && dst[39u * 128u + 96u] == 0u,
	      "pack_cursor_surface packs >64-wide at 128-px stride");

	// Oversized input (>128) clamps safely without stride corruption.
	std::vector<uint32_t> big(200u * 150u, 0xffffffffu);
	big[127u * 200u + 127u] = 0xff010203u;
	rdna4cursor::pack_cursor_128x128(big.data(), 200u, 150u, dst.data());
	check(dst[127u * 128u + 127u] == 0xff010203u, "oversized source clamps cleanly");
}

void test_plan_cursor_slot() {
	rdna4cursor::CursorSlotPlan plan {};
	// Console at +0x10000, size 1920*1080*4 = 0x7e9000 -> end = 0x7f9000 -> 64K align = 0x800000.
	check(rdna4cursor::plan_cursor_slot(0x1000000000ull, 0x20000000ull,
	                                    0x1000010000ull, 0x7e9000ull,
	                                    0x8000010000ull, &plan),
	      "valid slot plan");
	check(plan.slotOffset == 0x800000ull, "64K aligned after console");
	check(plan.physAddr == 0x1000800000ull, "physAddr matches");
	check(plan.mcAddr == 0x8000800000ull, "mcAddr matches");
	check(plan.sizeBytes == rdna4cursor::kCursorTotalBytes, "double-buffered reservation is 128 KiB (2x64 KiB)");

	// Tight BAR0 with room for exactly one 64 KiB slot falls back cleanly to single-buffered 64 KiB.
	rdna4cursor::CursorSlotPlan singlePlan {};
	check(rdna4cursor::plan_cursor_slot(0x1000000000ull, 0x810000ull,
	                                    0x1000010000ull, 0x7e9000ull,
	                                    0x8000010000ull, &singlePlan),
	      "tight BAR0 with 64 KiB tail succeeds with single-buffer fallback");
	check(singlePlan.sizeBytes == rdna4cursor::kCursorSlotBytes, "tight BAR0 falls back to 64 KiB");

	// Double-buffer ping-pong slot alternation and MC address calculation.
	check(rdna4cursor::cursor_next_slot(0u, rdna4cursor::kCursorTotalBytes) == 1u &&
	      rdna4cursor::cursor_next_slot(1u, rdna4cursor::kCursorTotalBytes) == 0u &&
	      rdna4cursor::cursor_slot_byte_offset(0u) == 0ull &&
	      rdna4cursor::cursor_slot_byte_offset(1u) == rdna4cursor::kCursorSlotBytes &&
	      rdna4cursor::cursor_slot_mc_addr(plan.mcAddr, 0u, plan.sizeBytes) == plan.mcAddr &&
	      rdna4cursor::cursor_slot_mc_addr(plan.mcAddr, 1u, plan.sizeBytes) == plan.mcAddr + rdna4cursor::kCursorSlotBytes,
	      "double-buffered cursor ping-pongs between slot 0 and slot 1 (+64 KiB)");
	check(rdna4cursor::cursor_next_slot(0u, rdna4cursor::kCursorSlotBytes) == 0u &&
	      rdna4cursor::cursor_slot_mc_addr(singlePlan.mcAddr, 1u, singlePlan.sizeBytes) == singlePlan.mcAddr,
	      "single-buffered fallback stays pinned to slot 0");

	// Refusal cases
	check(!rdna4cursor::plan_cursor_slot(0x1000000000ull, 0x20000000ull,
	                                     0x1000010000ull, 0x7e9000ull,
	                                     0x8000010000ull, nullptr),
	      "null out refused");
	check(!rdna4cursor::plan_cursor_slot(0x1000000000ull, 0x7ff000ull,
	                                     0x1000000000ull, 0x7e9000ull,
	                                     0x8000000000ull, &plan),
	      "insufficient BAR0 tail for 64K slot refused");
	check(!rdna4cursor::plan_cursor_slot(0x1000000000ull, 0x20000000ull,
	                                     0x0fffffffffull, 0x10000ull,
	                                     0x8000000000ull, &plan),
	      "console below BAR0 refused");
	check(!rdna4cursor::plan_cursor_slot(0x1000000000ull, 0x20000000ull,
	                                     0x1000100000ull, 0x7e9000ull,
	                                     0x0000050000ull, &plan),
	      "hubpPrimaryMc < consoleOff refused");
	check(!rdna4cursor::plan_cursor_slot(0x1000000000ull, 0x800000ull,
	                                     0x1000000000ull, 0x7f1000ull,
	                                     0x8000000000ull, &plan),
	      "align pad overflow BAR0 refused");
}

void test_cross_mapped_otg_hubp_cursor() {
	MockCursorHw mock;
	const uint32_t otg = 2u;
	const uint32_t hubp = 1u;
	const uint32_t mallReg = rdna4cursor::hubp_reg(hubp, rdna4cursor::kSeg2HubpMallConfig);
	mock.regs[mallReg] = 0x07u;
	mock.regs[rdna4cursor::dpp_reg(hubp, rdna4cursor::kSeg2DppCmControl)] = 0x1u;
	mock.regs[rdna4cursor::dpp_reg(otg, rdna4cursor::kSeg2DppCmControl)] = 0x1u;

	rdna4cursor::CursorPlaneConfig cfg {};
	cfg.pipe = otg;
	cfg.hubp = hubp;
	cfg.mcAddr = 0x0080017ea000ull;
	cfg.width = 64u;
	cfg.height = 64u;
	cfg.x = 320;
	cfg.y = 180;
	cfg.hotX = 4u;
	cfg.hotY = 4u;
	cfg.pixClkKhz = 148500u;
	cfg.enabled = true;

	check(rdna4cursor::program_cursor_plane(mock.hw(), cfg), "cross-mapped OTG2/HUBP1 program succeeds");
	check(mock.writes.front().offset == rdna4cursor::otg_reg(otg, rdna4cursor::kSeg2OtgMasterUpdateLock) &&
	          mock.writes.front().value == 1u,
	      "cross-mapped cursor locks OTG2");
	check(mock.writes.back().offset == rdna4cursor::otg_reg(otg, rdna4cursor::kSeg2OtgMasterUpdateLock) &&
	          mock.writes.back().value == 0u,
	      "cross-mapped cursor unlocks OTG2");
	check(mock.regs[mallReg] == 0x03u, "cross-mapped cursor clears MALL bit on HUBP1");
	check(mock.regs[rdna4cursor::dpp_reg(hubp, rdna4cursor::kSeg2DppCmControl)] == 0u &&
	          mock.regs[rdna4cursor::dpp_reg(otg, rdna4cursor::kSeg2DppCmControl)] == 0x1u,
	      "cross-mapped cursor clears CM_BYPASS on DPP1 and does not touch DPP2");
	check(mock.regs[rdna4cursor::hubp_reg(hubp, rdna4cursor::kSeg2HubpCursorAddr)] == 0x017ea000u &&
	          mock.regs[rdna4cursor::hubp_reg(otg, rdna4cursor::kSeg2HubpCursorAddr)] == 0u,
	      "cross-mapped cursor writes HUBP1 addr and does not touch HUBP2");
	check(mock.regs[rdna4cursor::dpp_reg(hubp, rdna4cursor::kSeg2DppCursorCmControl)] ==
	              rdna4cursor::cursor_cm_control_word(true) &&
	          mock.regs[rdna4cursor::dpp_reg(otg, rdna4cursor::kSeg2DppCursorCmControl)] == 0u,
	      "cross-mapped cursor writes DPP1 CM control and does not touch DPP2");

	mock.clearLog();
	cfg.x = 400;
	cfg.y = 200;
	check(rdna4cursor::move_cursor_plane(mock.hw(), cfg, false), "cross-mapped move succeeds");
	check(mock.writes.size() == 5u &&
	          mock.writes[0].offset == rdna4cursor::otg_reg(otg, rdna4cursor::kSeg2OtgMasterUpdateLock) &&
	          mock.writes[0].value == 1u &&
	          mock.writes[1].offset == rdna4cursor::hubp_reg(hubp, rdna4cursor::kSeg2HubpCursorPosition) &&
	          mock.writes[2].offset == rdna4cursor::hubp_reg(hubp, rdna4cursor::kSeg2HubpCursorHotSpot) &&
	          mock.writes[3].offset == rdna4cursor::hubp_reg(hubp, rdna4cursor::kSeg2HubpCursorDstOffset) &&
	          mock.writes[4].offset == rdna4cursor::otg_reg(otg, rdna4cursor::kSeg2OtgMasterUpdateLock) &&
	          mock.writes[4].value == 0u,
	      "cross-mapped pure move brackets HUBP1 position writes inside OTG2 master update lock");
	check(mock.regs[rdna4cursor::hubp_reg(hubp, rdna4cursor::kSeg2HubpCursorPosition)] != 0u &&
	          mock.regs[rdna4cursor::hubp_reg(otg, rdna4cursor::kSeg2HubpCursorPosition)] == 0u,
	      "cross-mapped move updates HUBP1 position only");

	cfg.hubp = rdna4cursor::kCursorMaxPipes;
	check(!rdna4cursor::program_cursor_plane(mock.hw(), cfg), "out-of-range hubp rejected");
}

void test_hidpi_converted_cursor_and_top_left_coords() {
	// IOFramebuffer::convertCursorImage converts a 56x80 HiDPI pointer (frame 0) into a
	// 64x128 tightly-packed ARGB surface and passes hotspot-adjusted top-left coordinates
	// to setCursorState(x, y, visible).
	std::vector<uint32_t> converted(64u * 128u, 0u);
	converted[0] = 0xff102030u;
	converted[79u * 64u + 55u] = 0x80ffffffu;
	std::vector<uint32_t> packed(rdna4cursor::kCursorPixels, 0xdeadbeefu);
	rdna4cursor::pack_cursor_surface(converted.data(), 64u, 128u, packed.data());
	check(packed[0] == 0xff102030u &&
	      packed[79u * 64u + 55u] == 0x80808080u &&
	      packed[80u * 64u] == 0u,
	      "64x128 converted HiDPI cursor packs at 64-px pitch with premultiplied alpha");
	check(((rdna4cursor::cursor_control_word(true, 64u) >> 16) & 3u) == 0u,
	      "64x128 converted HiDPI cursor selects PITCH=0 (64 px)");

	// Hotspot already subtracted by IOFramebuffer: hotX=0, hotY=0 preserves exact top-left
	// coordinates and encodes negative top/left edge overhang into HW hotspot registers.
	rdna4cursor::EncodedPos pos {};
	rdna4cursor::encode_cursor_position(-6, -10, 64u, 128u, 0u, 0u, 1408000u, &pos);
	check(pos.px == 0u && pos.py == 0u && pos.hx == 6u && pos.hy == 10u,
	      "negative top-left coordinates from setCursorState clip via HW hotspot without double subtraction");
}

void test_cm_bypass_enable_for_cursor() {
	using namespace rdna4cursor;
	MockCursorHw mock;
	CursorPlaneConfig cfg {};
	cfg.pipe = 0u;
	cfg.mcAddr = 0x008003ff0000ull;
	cfg.width = 64u;
	cfg.height = 128u;
	cfg.x = 500;
	cfg.y = 400;
	cfg.pixClkKhz = 1408000u;
	cfg.enabled = true;

	// Dirty CM sub-blocks + GOP CM_BYPASS=1 + upper reserved bits in CM_HDR_MULT_COEF.
	mock.regs[kSeg2DppCmControl] = 0x1u;
	mock.regs[kSeg2DppCmPostCscControl] = 3u;
	mock.regs[kSeg2DppCmBiasCrR] = 0x1234u;
	mock.regs[kSeg2DppCmBiasYgCbB] = 0x5678u;
	mock.regs[kSeg2DppCmDealpha] = 3u;
	mock.regs[kSeg2DppCmCoefFormat] = 0x10u;
	mock.regs[kSeg2DppCmGamcorControl] = 2u;
	mock.regs[kSeg2DppCmHdrMultCoef] = 0xfffc0000u; // bit 18 sign bit + upper [31:19]

	check(program_cursor_plane(mock.hw(), cfg), "program_cursor_plane clears GOP CM_BYPASS=1");
	check(mock.regs[kSeg2DppCmControl] == 0u, "CM_CONTROL.CM_BYPASS cleared to 0");
	check(mock.regs[kSeg2DppCmPostCscControl] == 0u &&
	      mock.regs[kSeg2DppCmBiasCrR] == 0u &&
	      mock.regs[kSeg2DppCmBiasYgCbB] == 0u &&
	      mock.regs[kSeg2DppCmDealpha] == 0u &&
	      mock.regs[kSeg2DppCmCoefFormat] == 0u &&
	      mock.regs[kSeg2DppCmGamcorControl] == 0u,
	      "all CM sub-blocks (including CM_COEF_FORMAT) initialized to identity before leaving CM bypass");
	check(mock.regs[kSeg2DppCmHdrMultCoef] == 0xfff9f000u,
	      "CM_HDR_MULT_COEF preserves upper bits [31:19] and sets 1.0 (0x1f000) in [18:0]");

	// Verify ordering: lock=1 -> all 7 CM sub-blocks -> CM_CONTROL=0 -> unlock=0.
	int idxLock = -1, idxUnlock = -1, idxCmCtl = -1, idxLastSub = -1;
	int subCount = 0;
	for (size_t i = 0; i < mock.writes.size(); ++i) {
		const uint32_t off = mock.writes[i].offset;
		if (off == kSeg2OtgMasterUpdateLock && mock.writes[i].value == 1u && idxLock < 0)
			idxLock = static_cast<int>(i);
		if (off == kSeg2OtgMasterUpdateLock && mock.writes[i].value == 0u)
			idxUnlock = static_cast<int>(i);
		if (off == kSeg2DppCmControl) idxCmCtl = static_cast<int>(i);
		if (off == kSeg2DppCmPostCscControl || off == kSeg2DppCmBiasCrR ||
		    off == kSeg2DppCmBiasYgCbB || off == kSeg2DppCmDealpha ||
		    off == kSeg2DppCmCoefFormat || off == kSeg2DppCmGamcorControl ||
		    off == kSeg2DppCmHdrMultCoef) {
			++subCount;
			idxLastSub = static_cast<int>(i);
		}
	}
	check(subCount == 7 && idxLock == 0 && idxLastSub > idxLock &&
	      idxCmCtl > idxLastSub && idxUnlock > idxCmCtl,
	      "CM sub-blocks written strictly before clearing CM_BYPASS inside OTG update lock");

	// When CM_BYPASS is already 0, active CM_POST_CSC (e.g. Night Shift) and CM regs are untouched.
	mock.clearLog();
	mock.regs[kSeg2DppCmPostCscControl] = 1u;
	mock.regs[kSeg2DppCmHdrMultCoef] = 0x12345u;
	check(program_cursor_plane(mock.hw(), cfg), "re-program with CM_BYPASS=0 succeeds");
	bool wroteAnyCm = false;
	for (const auto &w : mock.writes) {
		if (w.offset >= kSeg2DppCmControl && w.offset <= kSeg2DppCmCoefFormat) wroteAnyCm = true;
	}
	check(!wroteAnyCm && mock.regs[kSeg2DppCmPostCscControl] == 1u &&
	      mock.regs[kSeg2DppCmHdrMultCoef] == 0x12345u,
	      "already-enabled CM preserves CM_POST_CSC and emits zero CM writes");

	// Hiding cursor via move_cursor_plane or disable_cursor_plane never re-enables CM_BYPASS.
	mock.clearLog();
	cfg.enabled = false;
	check(move_cursor_plane(mock.hw(), cfg, true), "hide cursor leaves CM enabled");
	check(disable_cursor_plane(mock.hw(), 0u), "disable cursor leaves CM enabled");
	check(mock.regs[kSeg2DppCmControl] == 0u && mock.regs[kSeg2DppCmPostCscControl] == 1u,
	      "hiding/disabling cursor does not set CM_BYPASS or disturb CM_POST_CSC");

	// Programming hidden cursor while CM_BYPASS=1 leaves CM_BYPASS=1; later show via
	// move_cursor_plane(visibilityChanged=true) clears CM_BYPASS and initializes CM.
	mock.clearLog();
	mock.regs[kSeg2DppCmControl] = 0x1u;
	mock.regs[kSeg2DppCmHdrMultCoef] = 0u;
	cfg.enabled = false;
	check(program_cursor_plane(mock.hw(), cfg), "program disabled cursor leaves CM_BYPASS=1");
	check(mock.regs[kSeg2DppCmControl] == 0x1u, "disabled program does not clear CM_BYPASS");
	mock.clearLog();
	cfg.enabled = true;
	check(move_cursor_plane(mock.hw(), cfg, true), "show via move_cursor_plane clears CM_BYPASS=1");
	check(mock.regs[kSeg2DppCmControl] == 0u &&
	      mock.regs[kSeg2DppCmHdrMultCoef] == kCmHdrMultOne &&
	      (mock.regs[kSeg2HubpCursorControl] & 1u) == 1u &&
	      (mock.regs[kSeg2DppCursorCmControl] & 1u) == 1u,
	      "show via move_cursor_plane initializes CM, clears CM_BYPASS, and enables cursor");

	// Dead CM_CONTROL (0xFFFFFFFF) fails closed on both program and visibility-show, releases lock.
	mock.clearLog();
	mock.regs[kSeg2DppCmControl] = 0xffffffffu;
	mock.regs[kSeg2HubpCursorControl] = cursor_control_word(false, 64u);
	mock.regs[kSeg2DppCursorCmControl] = cursor_cm_control_word(false);
	check(!program_cursor_plane(mock.hw(), cfg), "dead CM_CONTROL fails closed in program_cursor_plane");
	check(mock.regs[kSeg2DppCmControl] == 0xffffffffu &&
	      mock.regs[kSeg2OtgMasterUpdateLock] == 0u &&
	      (mock.regs[kSeg2HubpCursorControl] & 1u) == 0u &&
	      (mock.regs[kSeg2DppCursorCmControl] & 1u) == 0u,
	      "dead CM_CONTROL leaves cursor disabled and releases OTG lock");
	mock.clearLog();
	check(!move_cursor_plane(mock.hw(), cfg, true), "dead CM_CONTROL fails closed in move_cursor_plane");
	check(mock.regs[kSeg2OtgMasterUpdateLock] == 0u &&
	      (mock.regs[kSeg2HubpCursorControl] & 1u) == 0u &&
	      (mock.regs[kSeg2DppCursorCmControl] & 1u) == 0u,
	      "dead CM_CONTROL in visibility-show leaves cursor disabled and releases OTG lock");

	// Dead CM_HDR_MULT_COEF (0xFFFFFFFF) with CM_BYPASS=1 fails closed without clearing CM_BYPASS.
	mock.clearLog();
	mock.regs[kSeg2DppCmControl] = 0x1u;
	mock.regs[kSeg2DppCmHdrMultCoef] = 0xffffffffu;
	check(!program_cursor_plane(mock.hw(), cfg), "dead CM_HDR_MULT_COEF fails closed");
	check(mock.regs[kSeg2DppCmControl] == 0x1u &&
	      mock.regs[kSeg2DppCmHdrMultCoef] == 0xffffffffu &&
	      mock.regs[kSeg2OtgMasterUpdateLock] == 0u &&
	      (mock.regs[kSeg2HubpCursorControl] & 1u) == 0u,
	      "dead CM_HDR_MULT_COEF leaves CM_BYPASS=1, cursor disabled, and lock released");

	// Injected write failure during CM sub-block init never clears CM_BYPASS and releases lock.
	mock.clearLog();
	mock.regs[kSeg2DppCmControl] = 0x1u;
	mock.regs[kSeg2DppCmHdrMultCoef] = 0u;
	mock.failOnWriteNum = 11u; // lock(1) + 7 HUBP regs(2..8) + post_csc(9) + bias_cr(10) + bias_yg(11)
	check(!program_cursor_plane(mock.hw(), cfg), "write error during CM sub-block init fails closed");
	check(mock.regs[kSeg2DppCmControl] == 0x1u &&
	      mock.regs[kSeg2OtgMasterUpdateLock] == 0u &&
	      (mock.regs[kSeg2HubpCursorControl] & 1u) == 0u,
	      "CM sub-block write failure leaves CM_BYPASS=1, cursor disabled, and OTG lock released");

	// Edge sizes for 1-based CURSOR_SIZE: 1x1 and 128x128.
	mock.clearLog();
	mock.regs[kSeg2DppCmControl] = 0u;
	cfg.width = 1u;
	cfg.height = 1u;
	check(program_cursor_plane(mock.hw(), cfg), "1x1 cursor programs cleanly");
	check(mock.regs[kSeg2HubpCursorSize] == (1u | (1u << 16)), "1x1 CURSOR_SIZE is non-zero 1-based");
	cfg.width = 128u;
	cfg.height = 128u;
	check(program_cursor_plane(mock.hw(), cfg), "128x128 cursor programs cleanly");
	check(mock.regs[kSeg2HubpCursorSize] == (128u | (128u << 16)), "128x128 CURSOR_SIZE is 1-based");
}

void test_scaled_cursor_dims_and_positions() {
	using namespace rdna4cursor;

	// Tear-free 64-bit mode-dimension packing/unpacking round-trip and clamp.
	{
		const uint64_t packed = pack_cursor_mode_dims(3840u, 2160u, 5120u, 2880u);
		uint32_t tw = 0u, th = 0u, sw = 0u, sh = 0u;
		unpack_cursor_mode_dims(packed, &tw, &th, &sw, &sh);
		check(tw == 3840u && th == 2160u && sw == 5120u && sh == 2880u,
		      "pack/unpack_cursor_mode_dims preserves timing and scaled dims");
		const uint64_t clamped = pack_cursor_mode_dims(70000u, 0u, 80000u, 4320u);
		unpack_cursor_mode_dims(clamped, &tw, &th, &sw, &sh);
		check(tw == 0xffffu && th == 0u && sw == 0xffffu && sh == 4320u,
		      "pack_cursor_mode_dims clamps values > 65535 safely");
	}

	// 1:1 identity pass-through when scaled == timing or any dim is 0.
	{
		uint32_t ow = 0u, oh = 0u, ohx = 0u, ohy = 0u;
		scale_cursor_dims(64u, 128u, 10u, 12u, 3840u, 2160u, 3840u, 2160u, &ow, &oh, &ohx, &ohy);
		check(ow == 64u && oh == 128u && ohx == 10u && ohy == 12u,
		      "1:1 identity preserves raw cursor dims and hotspot");
		int32_t ox = 0, oy = 0;
		scale_cursor_position(1910, 1068, 10u, 12u, ohx, ohy, 3840u, 2160u, 3840u, 2160u, &ox, &oy);
		check(ox == 1910 && oy == 1068, "1:1 identity preserves cursor position");

		scale_cursor_dims(64u, 128u, 10u, 12u, 0u, 2880u, 3840u, 2160u, &ow, &oh, &ohx, &ohy);
		check(ow == 64u && oh == 128u && ohx == 10u && ohy == 12u,
		      "zero scaledW falls back to 1:1 identity");
		scale_cursor_position(-10, -12, 10u, 12u, ohx, ohy, 5120u, 2880u, 0u, 2160u, &ox, &oy);
		check(ox == -10 && oy == -12, "zero timingW falls back to 1:1 position identity");
	}

	// 5K->4K downscale (5120x2880 -> 3840x2160): center, origin, far edge, negative overhang, HW regs.
	{
		uint32_t ow = 0u, oh = 0u, ohx = 0u, ohy = 0u;
		scale_cursor_dims(64u, 128u, 10u, 10u, 5120u, 2880u, 3840u, 2160u, &ow, &oh, &ohx, &ohy);
		check(ow == 48u && oh == 96u && ohx == 8u && ohy == 8u,
		      "5K->4K scales 64x128 hot(10,10) to 48x96 hot(8,8)");

		int32_t ox = 0, oy = 0;
		// Screen center tip (2560, 1440) -> setCursorState passes (2550, 1430) -> physical tip (1920, 1080)
		scale_cursor_position(2550, 1430, 10u, 10u, ohx, ohy, 5120u, 2880u, 3840u, 2160u, &ox, &oy);
		check(ox == 1912 && oy == 1072 && ox + static_cast<int32_t>(ohx) == 1920 &&
		          oy + static_cast<int32_t>(ohy) == 1080,
		      "5K->4K screen center maps tip exactly to physical (1920, 1080)");

		// Origin tip (0, 0) -> setCursorState passes (-10, -10) -> out (-8, -8) -> px=0, py=0, hx=8, hy=8
		scale_cursor_position(-10, -10, 10u, 10u, ohx, ohy, 5120u, 2880u, 3840u, 2160u, &ox, &oy);
		EncodedPos originPos {};
		encode_cursor_position(ox, oy, ow, oh, 0u, 0u, 1408000u, &originPos);
		check(ox == -8 && oy == -8 &&
		          originPos.px == 0u && originPos.py == 0u &&
		          originPos.hx == 8u && originPos.hy == 8u,
		      "5K->4K origin maps tip to physical pixel (0, 0) via HW hotspot (8, 8)");

		// Far bottom-right tip (5119, 2879) -> physical tip (3839, 2159)
		scale_cursor_position(5109, 2869, 10u, 10u, ohx, ohy, 5120u, 2880u, 3840u, 2160u, &ox, &oy);
		check(ox == 3831 && oy == 2151 && ox + static_cast<int32_t>(ohx) == 3839 &&
		          oy + static_cast<int32_t>(ohy) == 2159,
		      "5K->4K far edge maps tip to physical (3839, 2159)");

		// Negative off-edge tip (-4, -8) -> physical tip (-3, -6) -> out (-11, -14) -> px=0, py=0, hx=11, hy=14
		scale_cursor_position(-14, -18, 10u, 10u, ohx, ohy, 5120u, 2880u, 3840u, 2160u, &ox, &oy);
		EncodedPos negPos {};
		encode_cursor_position(ox, oy, ow, oh, 0u, 0u, 1408000u, &negPos);
		check(ox == -11 && oy == -14 &&
		          negPos.px == 0u && negPos.py == 0u &&
		          negPos.hx == 11u && negPos.hy == 14u,
		      "5K->4K negative edge scales smoothly and clips via HW hotspot");

		// Program scaled cursor into MockCursorHw and confirm 1-based 48x96 size + physical pos + dstOffset.
		MockCursorHw mock;
		CursorPlaneConfig cfg {};
		cfg.pipe = 0u;
		cfg.mcAddr = 0x008003ff0000ull;
		cfg.width = ow;
		cfg.height = oh;
		cfg.x = 1912;
		cfg.y = 1072;
		cfg.hotX = 0u;
		cfg.hotY = 0u;
		cfg.pixClkKhz = 1408000u;
		cfg.enabled = true;
		check(program_cursor_plane(mock.hw(), cfg), "program scaled 48x96 cursor succeeds");
		check(mock.regs[kSeg2HubpCursorSize] == (96u | (48u << 16)),
		      "scaled 48x96 cursor writes 1-based CURSOR_SIZE=48x96");
		check(mock.regs[kSeg2HubpCursorPosition] == (1072u | (1912u << 15)),
		      "scaled cursor writes physical HUBP0_CURSOR_POSITION=(1912, 1072)");
		check(((mock.regs[kSeg2HubpCursorControl] >> 16) & 3u) == 0u,
		      "scaled 48-wide cursor uses 64-px pitch");
	}

	// 6K->4K (6016x3384 -> 3840x2160) and 6720x3780 -> 3840x2160 downscales.
	{
		uint32_t ow = 0u, oh = 0u, ohx = 0u, ohy = 0u;
		int32_t ox = 0, oy = 0;
		scale_cursor_dims(64u, 128u, 16u, 16u, 6016u, 3384u, 3840u, 2160u, &ow, &oh, &ohx, &ohy);
		check(ow == 41u && oh == 82u && ohx == 10u && ohy == 10u,
		      "6K->4K scales 64x128 hot(16,16) to 41x82 hot(10,10)");
		scale_cursor_position(3008 - 16, 1692 - 16, 16u, 16u, ohx, ohy, 6016u, 3384u, 3840u, 2160u, &ox, &oy);
		check(ox + static_cast<int32_t>(ohx) == 1920 && oy + static_cast<int32_t>(ohy) == 1080,
		      "6K->4K center maps tip exactly to physical (1920, 1080)");

		scale_cursor_dims(64u, 128u, 16u, 16u, 6720u, 3780u, 3840u, 2160u, &ow, &oh, &ohx, &ohy);
		check(ow == 37u && oh == 73u && ohx == 9u && ohy == 9u,
		      "6720x3780->4K scales 64x128 hot(16,16) to 37x73 hot(9,9)");
		scale_cursor_position(3360 - 16, 1890 - 16, 16u, 16u, ohx, ohy, 6720u, 3780u, 3840u, 2160u, &ox, &oy);
		check(ox + static_cast<int32_t>(ohx) == 1920 && oy + static_cast<int32_t>(ohy) == 1080,
		      "6720x3780->4K center maps tip exactly to physical (1920, 1080)");
	}

	// 1440p->4K upscale (2560x1440 -> 3840x2160, 1.5x) + max-dim clamp + SubVP eligibility transitions.
	{
		uint32_t ow = 0u, oh = 0u, ohx = 0u, ohy = 0u;
		int32_t ox = 0, oy = 0;
		scale_cursor_dims(48u, 48u, 8u, 8u, 2560u, 1440u, 3840u, 2160u, &ow, &oh, &ohx, &ohy);
		check(ow == 72u && oh == 72u && ohx == 12u && ohy == 12u,
		      "1440p->4K upscales 48x48 hot(8,8) to 72x72 hot(12,12)");
		scale_cursor_position(1280 - 8, 720 - 8, 8u, 8u, ohx, ohy, 2560u, 1440u, 3840u, 2160u, &ox, &oy);
		check(ox == 1908 && oy == 1068 && ox + static_cast<int32_t>(ohx) == 1920 &&
		          oy + static_cast<int32_t>(ohy) == 1080,
		      "1440p->4K center maps tip exactly to physical (1920, 1080)");
		// SubVP: raw 48x48 fits 16 KiB SRAM, upscaled 72x72 uses 128-px pitch (36 KiB) -> SubVP ineligible!
		check(mall_cursor_subvp_eligible(true, 48u, 48u) && !mall_cursor_subvp_eligible(true, ow, oh),
		      "SubVP eligibility reflects upscaled 72x72 cursor exceeding 16 KiB SRAM");

		// SubVP: raw 64x80 exceeds 16 KiB SRAM, downscaled 5K->4K 48x60 (15 KiB) becomes SubVP eligible!
		scale_cursor_dims(64u, 80u, 0u, 0u, 5120u, 2880u, 3840u, 2160u, &ow, &oh, &ohx, &ohy);
		check(ow == 48u && oh == 60u && !mall_cursor_subvp_eligible(true, 64u, 80u) &&
		          mall_cursor_subvp_eligible(true, ow, oh),
		      "SubVP eligibility reflects downscaled 48x60 cursor fitting 16 KiB SRAM");

		// Clamped upscale: 128x128 hot(64,64) at 1.5x clamps to 128x128 and keeps hotspot centered at (64,64).
		scale_cursor_dims(128u, 128u, 64u, 64u, 2560u, 1440u, 3840u, 2160u, &ow, &oh, &ohx, &ohy);
		check(ow == kCursorMaxDim && oh == kCursorMaxDim && ohx == 64u && ohy == 64u,
		      "clamped upscale preserves bitmap-aligned hotspot without drift");
	}

	// >= 2x HiDPI downscales: far-edge backing pixel (scaledW - 1, scaledH - 1) MUST stay inside
	// physical raster [0, timing - 1] (never rounding up to timingW / timingH and disappearing).
	{
		struct FarEdgeCase {
			const char *label;
			uint32_t scaledW, scaledH;
			uint32_t timingW, timingH;
		};
		const FarEdgeCase cases[] = {
			{ "2x-1080p", 3840u, 2160u, 1920u, 1080u },
			{ "2x-1440p", 5120u, 2880u, 2560u, 1440u },
			{ "2x-4K",    7680u, 4320u, 3840u, 2160u },
		};
		for (const auto &c : cases) {
			uint32_t ow = 0u, oh = 0u, ohx = 0u, ohy = 0u;
			int32_t ox = 0, oy = 0;

			// hot = (0, 0) at rightmost/bottommost valid backing pixel (scaledW - 1, scaledH - 1).
			scale_cursor_dims(64u, 64u, 0u, 0u, c.scaledW, c.scaledH, c.timingW, c.timingH, &ow, &oh, &ohx, &ohy);
			check(ow == 32u && oh == 32u && ohx == 0u && ohy == 0u, c.label);
			scale_cursor_position(static_cast<int32_t>(c.scaledW - 1u), static_cast<int32_t>(c.scaledH - 1u),
			                      0u, 0u, ohx, ohy, c.scaledW, c.scaledH, c.timingW, c.timingH, &ox, &oy);
			check(ox == static_cast<int32_t>(c.timingW - 1u) && oy == static_cast<int32_t>(c.timingH - 1u),
			      "2x far-edge hot=(0,0) stays inside physical raster at (timingW-1, timingH-1)");

			// hot > 0 at far-edge backing tip (scaledW - 1, scaledH - 1).
			scale_cursor_dims(64u, 64u, 12u, 16u, c.scaledW, c.scaledH, c.timingW, c.timingH, &ow, &oh, &ohx, &ohy);
			scale_cursor_position(static_cast<int32_t>(c.scaledW - 1u) - 12,
			                      static_cast<int32_t>(c.scaledH - 1u) - 16,
			                      12u, 16u, ohx, ohy, c.scaledW, c.scaledH, c.timingW, c.timingH, &ox, &oy);
			check(ox + static_cast<int32_t>(ohx) == static_cast<int32_t>(c.timingW - 1u) &&
			          oy + static_cast<int32_t>(ohy) == static_cast<int32_t>(c.timingH - 1u),
			      "2x far-edge hot>0 tip lands inside physical raster at (timingW-1, timingH-1)");

			// Origin (0,0), center, and out-of-bounds tip == scaled passthrough remain exact.
			scale_cursor_position(0, 0, 0u, 0u, 0u, 0u, c.scaledW, c.scaledH, c.timingW, c.timingH, &ox, &oy);
			check(ox == 0 && oy == 0, "2x origin stays (0,0)");
			scale_cursor_position(static_cast<int32_t>(c.scaledW / 2u), static_cast<int32_t>(c.scaledH / 2u),
			                      0u, 0u, 0u, 0u, c.scaledW, c.scaledH, c.timingW, c.timingH, &ox, &oy);
			check(ox == static_cast<int32_t>(c.timingW / 2u) && oy == static_cast<int32_t>(c.timingH / 2u),
			      "2x center stays exact");
			scale_cursor_position(static_cast<int32_t>(c.scaledW), static_cast<int32_t>(c.scaledH),
			                      0u, 0u, 0u, 0u, c.scaledW, c.scaledH, c.timingW, c.timingH, &ox, &oy);
			check(ox == static_cast<int32_t>(c.timingW) && oy == static_cast<int32_t>(c.timingH),
			      "2x out-of-bounds tip == scaled passes through unclamped");
		}
	}

	// Zero / out-of-range / overflow boundary guards (no UB under UBSan).
	{
		uint32_t ow = 0u, oh = 0u, ohx = 0u, ohy = 0u;
		scale_cursor_dims(0u, 0u, 99u, 99u, 5120u, 2880u, 3840u, 2160u, &ow, &oh, &ohx, &ohy);
		check(ow == 1u && oh == 1u && ohx == 0u && ohy == 0u,
		      "zero raw dims clamp to 1x1 with hotspot (0,0)");
		int32_t ox = 0, oy = 0;
		scale_cursor_position(INT32_MAX, INT32_MIN, 127u, 127u, 64u, 64u, 1u, 1u, 1000000u, 1000000u, &ox, &oy);
		check(ox == INT32_MAX && oy == INT32_MIN,
		      "extreme coordinate scaling saturates cleanly to INT32 bounds without overflow");
		scale_cursor_dims(64u, 64u, 10u, 10u, 5120u, 2880u, 3840u, 2160u, nullptr, nullptr, nullptr, nullptr);
		scale_cursor_position(100, 100, 10u, 10u, 8u, 8u, 5120u, 2880u, 3840u, 2160u, nullptr, nullptr);
	}
}

void test_scale_and_pack_cursor_surface_premult_bilinear() {
	using namespace rdna4cursor;

	// 1. Identity fast-path matches pack_cursor_surface bit-for-bit.
	{
		std::vector<uint32_t> src(64u * 96u, 0u);
		src[0] = 0xffffffffu;
		src[10u * 64u + 15u] = 0x80c04020u;
		src[95u * 64u + 63u] = 0x00ff0000u;
		std::vector<uint32_t> ref(kCursorPixels, 0xdeadbeefu);
		std::vector<uint32_t> out(kCursorPixels, 0xbaadf00du);
		pack_cursor_surface(src.data(), 64u, 96u, ref.data());
		scale_and_pack_cursor_surface(src.data(), 64u, 96u, 64u, 96u, out.data());
		check(out == ref, "scale_and_pack identity delegates identically to pack_cursor_surface");
	}

	// 2. Premultiplied bilinear anti-halo & transparent-color bleed check.
	// Left half opaque white (0xFFFFFFFF), right half transparent bright red (0x00FF0000) and
	// transparent black (0x00000000). Premultiplying BEFORE bilinear interpolation must yield
	// R == G == B == A on every blended edge pixel (zero dark halo, zero red bleed).
	{
		std::vector<uint32_t> src(4u * 2u, 0u);
		// Row 0: opaque white | opaque white | transparent black | transparent black
		src[0] = 0xffffffffu; src[1] = 0xffffffffu; src[2] = 0x00000000u; src[3] = 0x00000000u;
		// Row 1: opaque white | opaque white | transparent red   | transparent red
		src[4] = 0xffffffffu; src[5] = 0xffffffffu; src[6] = 0x00ff0000u; src[7] = 0x00ff0000u;

		std::vector<uint32_t> dst(kCursorPixels, 0xdeadbeefu);
		scale_and_pack_cursor_surface(src.data(), 4u, 2u, 3u, 2u, dst.data());
		// Center pixel dx=1 samples exactly x=1.5 (50/50 blend of white and transparent).
		const uint32_t mid0 = dst[0u * 64u + 1u];
		const uint32_t mid1 = dst[1u * 64u + 1u];
		const uint32_t a0 = (mid0 >> 24) & 0xffu, r0 = (mid0 >> 16) & 0xffu,
		               g0 = (mid0 >> 8) & 0xffu, b0 = mid0 & 0xffu;
		const uint32_t a1 = (mid1 >> 24) & 0xffu, r1 = (mid1 >> 16) & 0xffu,
		               g1 = (mid1 >> 8) & 0xffu, b1 = mid1 & 0xffu;
		check(a0 == 128u && r0 == 128u && g0 == 128u && b0 == 128u,
		      "premultiplied bilinear blend against transparent black produces 0x80808080 (no dark halo)");
		check(a1 == 128u && r1 == 128u && g1 == 128u && b1 == 128u,
		      "premultiplied bilinear blend against transparent red produces 0x80808080 (no red bleed)");
		check(dst[0u * 64u + 0u] == 0xffffffffu && dst[0u * 64u + 2u] == 0u &&
		          dst[0u * 64u + 3u] == 0u && dst[2u * 64u] == 0u,
		      "scaled endpoints and padding outside dstW/dstH are exact and zeroed");
	}

	// 3. Downscale (64x128 -> 48x96, 64-px pitch) and upscale (48x48 -> 72x72, 128-px pitch):
	// verify solid color preservation, premultiplied invariant (R,G,B <= A), and pitch padding zeros.
	{
		std::vector<uint32_t> solid(64u * 128u, 0x80c06030u);
		const uint32_t wantSolid = premultiply_argb(0x80c06030u);
		std::vector<uint32_t> dst(kCursorPixels, 0xdeadbeefu);
		scale_and_pack_cursor_surface(solid.data(), 64u, 128u, 48u, 96u, dst.data());
		bool solidOk = true;
		for (uint32_t y = 0u; y < 96u && solidOk; ++y) {
			for (uint32_t x = 0u; x < 64u; ++x) {
				const uint32_t got = dst[y * 64u + x];
				const uint32_t exp = (x < 48u) ? wantSolid : 0u;
				if (got != exp) { solidOk = false; break; }
			}
		}
		for (uint32_t i = 96u * 64u; i < kCursorPixels && solidOk; ++i) {
			if (dst[i] != 0u) solidOk = false;
		}
		check(solidOk, "64x128->48x96 preserves solid translucent premultiplied color and zeroes 64-px padding/tail");

		// Upscale 48x48 -> 72x72 (128-px pitch) with mixed alpha gradient.
		std::vector<uint32_t> grad(48u * 48u, 0u);
		for (uint32_t y = 0u; y < 48u; ++y) {
			for (uint32_t x = 0u; x < 48u; ++x) {
				const uint32_t a = (x + y) * 2u;
				const uint32_t r = (x * 5u) & 0xffu;
				const uint32_t g = (y * 5u) & 0xffu;
				const uint32_t b = 0xc0u;
				grad[y * 48u + x] = ((a > 255u ? 255u : a) << 24) | (r << 16) | (g << 8) | b;
			}
		}
		dst.assign(kCursorPixels, 0xdeadbeefu);
		scale_and_pack_cursor_surface(grad.data(), 48u, 48u, 72u, 72u, dst.data());
		bool upOk = true;
		for (uint32_t y = 0u; y < 72u && upOk; ++y) {
			for (uint32_t x = 0u; x < 128u; ++x) {
				const uint32_t p = dst[y * 128u + x];
				if (x >= 72u) {
					if (p != 0u) { upOk = false; break; }
				} else {
					const uint32_t a = (p >> 24) & 0xffu;
					const uint32_t r = (p >> 16) & 0xffu;
					const uint32_t g = (p >> 8) & 0xffu;
					const uint32_t b = p & 0xffu;
					if (r > a || g > a || b > a) { upOk = false; break; }
				}
			}
		}
		for (uint32_t i = 72u * 128u; i < kCursorPixels && upOk; ++i) {
			if (dst[i] != 0u) upOk = false;
		}
		check(upOk, "48x48->72x72 upscale maintains R,G,B<=A premultiplied invariant and zeroes 128-px padding/tail");
	}

	// 4. Null / zero / out-of-range fail-closed guards zero dst cleanly.
	{
		std::vector<uint32_t> dst(kCursorPixels, 0xdeadbeefu);
		scale_and_pack_cursor_surface(nullptr, 64u, 64u, 48u, 48u, dst.data());
		check(dst[0] == 0u && dst[kCursorPixels - 1u] == 0u, "null src zeroes dst cleanly");
		std::vector<uint32_t> tiny(4u, 0xffffffffu);
		dst.assign(kCursorPixels, 0xdeadbeefu);
		scale_and_pack_cursor_surface(tiny.data(), 2u, 2u, 129u, 64u, dst.data());
		check(dst[0] == 0u && dst[kCursorPixels - 1u] == 0u, "dstW > kCursorMaxDim fails closed with zeroed dst");
		scale_and_pack_cursor_surface(tiny.data(), 2u, 2u, 4u, 4u, nullptr);
	}
}

void test_odm_dual_pipe_cursor_seam_and_lifecycle() {
	using namespace rdna4cursor;

	// 1. cursor_is_odm_dual() validation
	{
		CursorPlaneConfig c {};
		c.pipe = 2u;
		c.hubp = 2u;
		c.partnerHubp = 3u;
		c.segmentWidth = 1920u;
		check(cursor_is_odm_dual(c), "valid 2:1 ODM HUBP2+HUBP3 config recognized");

		c.partnerHubp = 2u;
		check(!cursor_is_odm_dual(c), "partnerHubp == hubp rejected as 2:1 ODM");
		c.partnerHubp = kCursorMaxPipes;
		check(!cursor_is_odm_dual(c), "out-of-range partnerHubp rejected as 2:1 ODM");
		c.partnerHubp = 3u;
		c.segmentWidth = 0u;
		check(!cursor_is_odm_dual(c), "zero segmentWidth rejected as 2:1 ODM");
	}

	// 2. plan_odm_cursor_segments() across left, seam, right, negative-hotspot, and offscreen bounds.
	{
		const uint32_t segW = 1920u, rasterH = 2160u, curW = 64u, curH = 64u;
		const uint32_t pixClkKhz = 1408000u; // 4K@160Hz total; per-segment = 704 MHz
		const auto expectedDst = [](uint32_t px) -> uint32_t {
			return static_cast<uint32_t>((static_cast<uint64_t>(px) * 50000u) / 704000u);
		};

		OdmCursorSegmentPlan p {};

		// Left-only interior and exact right edge of left segment (1856 + 64 == 1920).
		plan_odm_cursor_segments(1856, 500, curW, curH, 0u, 0u, segW, rasterH, pixClkKhz, true, &p);
		check(p.leftEnabled && !p.rightEnabled &&
		      p.leftPos.px == 1856u && p.leftPos.py == 500u &&
		      p.leftPos.hx == 0u && p.leftPos.hy == 0u &&
		      p.leftPos.dstOffset == expectedDst(1856u),
		      "2:1 ODM x=1856 (touching seam, zero overlap) stays strictly on left pipe");

		// Seam crossing: sweep every pixel from x=1857 (1px right) to x=1919 (1px left).
		bool seamSweepOk = true;
		for (int32_t sx = 1857; sx <= 1919; ++sx) {
			plan_odm_cursor_segments(sx, 1080, curW, curH, 0u, 0u, segW, rasterH, pixClkKhz, true, &p);
			if (!p.leftEnabled || !p.rightEnabled ||
			    p.leftPos.px != static_cast<uint32_t>(sx) || p.leftPos.hx != 0u ||
			    p.rightPos.px != 0u || p.rightPos.hx != static_cast<uint32_t>(1920 - sx) ||
			    p.leftPos.py != 1080u || p.rightPos.py != 1080u ||
			    p.leftPos.dstOffset != expectedDst(static_cast<uint32_t>(sx)) ||
			    p.rightPos.dstOffset != 0u) {
				seamSweepOk = false;
				break;
			}
		}
		check(seamSweepOk, "2:1 ODM seam sweep x=1857..1919 maintains exact left/right continuity");

		// Right-only starting exactly at x=1920.
		plan_odm_cursor_segments(1920, 1080, curW, curH, 0u, 0u, segW, rasterH, pixClkKhz, true, &p);
		check(!p.leftEnabled && p.rightEnabled &&
		      p.rightPos.px == 0u && p.rightPos.py == 1080u &&
		      p.rightPos.hx == 0u && p.rightPos.hy == 0u,
		      "2:1 ODM x=1920 switches cleanly to right pipe only with px=0");

		// Right-only interior and right screen edge.
		plan_odm_cursor_segments(3839, 2159, curW, curH, 0u, 0u, segW, rasterH, pixClkKhz, true, &p);
		check(!p.leftEnabled && p.rightEnabled &&
		      p.rightPos.px == 1919u && p.rightPos.py == 2159u && p.rightPos.hx == 0u &&
		      p.rightPos.dstOffset == expectedDst(1919u),
		      "2:1 ODM x=3839 stays visible on right pipe at px=1919");
		plan_odm_cursor_segments(3840, 100, curW, curH, 0u, 0u, segW, rasterH, pixClkKhz, true, &p);
		check(!p.leftEnabled && !p.rightEnabled,
		      "2:1 ODM x=3840 off right edge hides both pipes");

		// Left-edge negative overhang and complete left-edge hide.
		plan_odm_cursor_segments(-10, -6, curW, curH, 0u, 0u, segW, rasterH, pixClkKhz, true, &p);
		check(p.leftEnabled && !p.rightEnabled &&
		      p.leftPos.px == 0u && p.leftPos.hx == 10u &&
		      p.leftPos.py == 0u && p.leftPos.hy == 6u,
		      "2:1 ODM negative top-left clips cleanly via left HW hotspot");
		plan_odm_cursor_segments(-64, 100, curW, curH, 0u, 0u, segW, rasterH, pixClkKhz, true, &p);
		check(!p.leftEnabled && !p.rightEnabled,
		      "2:1 ODM x=-64 completely off left edge hides both pipes");

		// Non-zero hotspot crossing the seam: x=1910, hotX=20 -> topLeft=1890 (30px left, 34px right).
		plan_odm_cursor_segments(1910, 500, curW, curH, 20u, 12u, segW, rasterH, pixClkKhz, true, &p);
		check(p.leftEnabled && p.rightEnabled &&
		      p.leftPos.px == 1890u && p.leftPos.hx == 0u &&
		      p.rightPos.px == 0u && p.rightPos.hx == 30u &&
		      p.leftPos.py == 488u && p.rightPos.py == 488u,
		      "2:1 ODM non-zero hotspot across seam places left=1890/hx=0 and right=0/hx=30");

		// Vertical off-screen above/below raster hides both pipes.
		plan_odm_cursor_segments(1900, -64, curW, curH, 0u, 0u, segW, rasterH, pixClkKhz, true, &p);
		check(!p.leftEnabled && !p.rightEnabled,
		      "2:1 ODM y=-64 above screen hides both pipes");
		plan_odm_cursor_segments(1900, 2160, curW, curH, 0u, 0u, segW, rasterH, pixClkKhz, true, &p);
		check(!p.leftEnabled && !p.rightEnabled,
		      "2:1 ODM y=2160 below raster hides both pipes");

		// Disabled flag hides both pipes regardless of coordinates.
		plan_odm_cursor_segments(1900, 100, curW, curH, 0u, 0u, segW, rasterH, pixClkKhz, false, &p);
		check(!p.leftEnabled && !p.rightEnabled,
		      "2:1 ODM enabled=false hides both pipes");
	}

	// 3. HiDPI 5120x2880 -> 3840x2160 scaled coordinates crossing 2:1 ODM 1920px seam.
	{
		int32_t sx = 0, sy = 0;
		scale_cursor_position(2540, 1440, 0u, 0u, 0u, 0u, 5120u, 2880u, 3840u, 2160u, &sx, &sy);
		check(sx == 1905 && sy == 1080, "HiDPI 5120x2880->3840x2160 maps (2540,1440) to seam-straddling (1905,1080)");
		OdmCursorSegmentPlan p {};
		plan_odm_cursor_segments(sx, sy, 48u, 96u, 0u, 0u, 1920u, 2160u, 1408000u, true, &p);
		check(p.leftEnabled && p.rightEnabled &&
		      p.leftPos.px == 1905u && p.leftPos.hx == 0u &&
		      p.rightPos.px == 0u && p.rightPos.hx == 15u,
		      "HiDPI scaled 48x96 cursor at (1905,1080) splits 15px left / 33px right across 1920 seam");
	}

	// 4. Hardware register programming, atomic single-OTG locking, moves across seam, and disable.
	{
		MockCursorHw mock;
		const uint32_t otg = 2u, hubpL = 2u, hubpR = 3u;
		mock.regs[hubp_reg(hubpL, kSeg2HubpMallConfig)] = 0x07u;
		mock.regs[hubp_reg(hubpR, kSeg2HubpMallConfig)] = 0x07u;
		mock.regs[dpp_reg(hubpL, kSeg2DppCmControl)] = 0x1u;
		mock.regs[dpp_reg(hubpR, kSeg2DppCmControl)] = 0x1u;

		CursorPlaneConfig cfg {};
		cfg.pipe = otg;
		cfg.hubp = hubpL;
		cfg.partnerHubp = hubpR;
		cfg.segmentWidth = 1920u;
		cfg.rasterHeight = 2160u;
		cfg.mcAddr = 0x008002000000ull;
		cfg.width = 64u;
		cfg.height = 64u;
		cfg.x = 1900; // straddles seam: 20px left, 44px right
		cfg.y = 1000;
		cfg.pixClkKhz = 1408000u;
		cfg.enabled = true;

		check(program_cursor_plane(mock.hw(), cfg), "2:1 ODM program_cursor_plane succeeds across seam");
		// Verify exactly one OTG2_MASTER_UPDATE_LOCK acquire (first write) and release (last write).
		uint32_t lockWrites = 0u, unlockWrites = 0u;
		for (const auto &w : mock.writes) {
			if (w.offset == otg_reg(otg, kSeg2OtgMasterUpdateLock)) {
				if (w.value == 1u) ++lockWrites;
				else if (w.value == 0u) ++unlockWrites;
			}
		}
		check(lockWrites == 1u && unlockWrites == 1u &&
		      mock.writes.front().offset == otg_reg(otg, kSeg2OtgMasterUpdateLock) &&
		      mock.writes.front().value == 1u &&
		      mock.writes.back().offset == otg_reg(otg, kSeg2OtgMasterUpdateLock) &&
		      mock.writes.back().value == 0u,
		      "2:1 ODM program brackets both HUBP2+HUBP3 under one atomic OTG2 lock");
		check(mock.regs[hubp_reg(hubpL, kSeg2HubpMallConfig)] == 0x03u &&
		      mock.regs[hubp_reg(hubpR, kSeg2HubpMallConfig)] == 0x03u &&
		      mock.regs[dpp_reg(hubpL, kSeg2DppCmControl)] == 0u &&
		      mock.regs[dpp_reg(hubpR, kSeg2DppCmControl)] == 0u,
		      "2:1 ODM clears MALL bit and CM_BYPASS on both HUBP2/DPP2 and HUBP3/DPP3");
		check((mock.regs[hubp_reg(hubpL, kSeg2HubpCursorControl)] & 1u) == 1u &&
		      (mock.regs[hubp_reg(hubpR, kSeg2HubpCursorControl)] & 1u) == 1u &&
		      (mock.regs[dpp_reg(hubpL, kSeg2DppCursorCmControl)] & 1u) == 1u &&
		      (mock.regs[dpp_reg(hubpR, kSeg2DppCursorCmControl)] & 1u) == 1u &&
		      mock.regs[hubp_reg(hubpL, kSeg2HubpCursorPosition)] == ((1900u << 15) | 1000u) &&
		      mock.regs[hubp_reg(hubpL, kSeg2HubpCursorHotSpot)] == 0u &&
		      mock.regs[hubp_reg(hubpR, kSeg2HubpCursorPosition)] == ((0u << 15) | 1000u) &&
		      mock.regs[hubp_reg(hubpR, kSeg2HubpCursorHotSpot)] == (20u << 16),
		      "2:1 ODM seam program enables both pipes with exact left=(1900,1000,hx=0) right=(0,1000,hx=20)");

		// Move right-only (x=2200) via move_cursor_plane: must atomically disable left pipe and keep right enabled.
		mock.clearLog();
		cfg.x = 2200; cfg.y = 1020;
		check(move_cursor_plane(mock.hw(), cfg, /*visibilityChanged=*/false),
		      "2:1 ODM move across seam to right-only succeeds");
		check((mock.regs[hubp_reg(hubpL, kSeg2HubpCursorControl)] & 1u) == 0u &&
		      (mock.regs[dpp_reg(hubpL, kSeg2DppCursorCmControl)] & 1u) == 0u &&
		      (mock.regs[hubp_reg(hubpR, kSeg2HubpCursorControl)] & 1u) == 1u &&
		      (mock.regs[dpp_reg(hubpR, kSeg2DppCursorCmControl)] & 1u) == 1u &&
		      mock.regs[hubp_reg(hubpR, kSeg2HubpCursorPosition)] == ((280u << 15) | 1020u) &&
		      mock.regs[hubp_reg(hubpR, kSeg2HubpCursorHotSpot)] == 0u,
		      "2:1 ODM move to x=2200 disables HUBP2/DPP2 and positions HUBP3 at (280,1020)");

		// Move left-only (x=100): atomically enables left and disables right.
		mock.clearLog();
		cfg.x = 100; cfg.y = 200;
		check(move_cursor_plane(mock.hw(), cfg, /*visibilityChanged=*/false),
		      "2:1 ODM move to left-only succeeds");
		check((mock.regs[hubp_reg(hubpL, kSeg2HubpCursorControl)] & 1u) == 1u &&
		      (mock.regs[hubp_reg(hubpR, kSeg2HubpCursorControl)] & 1u) == 0u &&
		      mock.regs[hubp_reg(hubpL, kSeg2HubpCursorPosition)] == ((100u << 15) | 200u),
		      "2:1 ODM move to x=100 enables HUBP2 and disables HUBP3");

		// Visibility toggle false -> true.
		cfg.enabled = false;
		check(move_cursor_plane(mock.hw(), cfg, /*visibilityChanged=*/true) &&
		      (mock.regs[hubp_reg(hubpL, kSeg2HubpCursorControl)] & 1u) == 0u &&
		      (mock.regs[hubp_reg(hubpR, kSeg2HubpCursorControl)] & 1u) == 0u,
		      "2:1 ODM visibility=false disables both pipes");

		cfg.enabled = true; cfg.x = 1919; cfg.y = 300;
		check(move_cursor_plane(mock.hw(), cfg, /*visibilityChanged=*/true) &&
		      (mock.regs[hubp_reg(hubpL, kSeg2HubpCursorControl)] & 1u) == 1u &&
		      (mock.regs[hubp_reg(hubpR, kSeg2HubpCursorControl)] & 1u) == 1u &&
		      mock.regs[hubp_reg(hubpR, kSeg2HubpCursorHotSpot)] == (1u << 16),
		      "2:1 ODM visibility=true at x=1919 re-enables both pipes");

		// disable_cursor_plane_pipes disables both HUBP2 and HUBP3 atomically.
		mock.clearLog();
		check(disable_cursor_plane_pipes(mock.hw(), otg, hubpL, hubpR) &&
		      (mock.regs[hubp_reg(hubpL, kSeg2HubpCursorControl)] & 1u) == 0u &&
		      (mock.regs[hubp_reg(hubpR, kSeg2HubpCursorControl)] & 1u) == 0u &&
		      (mock.regs[dpp_reg(hubpL, kSeg2DppCursorCmControl)] & 1u) == 0u &&
		      (mock.regs[dpp_reg(hubpR, kSeg2DppCursorCmControl)] & 1u) == 0u,
		      "disable_cursor_plane_pipes disables both HUBP2+HUBP3 and DPP2+DPP3");
	}
}

void test_odm_dual_pipe_cached_visibility_fast_path() {
	using namespace rdna4cursor;

	MockCursorHw mock;
	const uint32_t otg = 2u, hubpL = 2u, hubpR = 3u;
	const uint32_t lockReg = otg_reg(otg, kSeg2OtgMasterUpdateLock);

	CursorPlaneConfig cfg {};
	cfg.pipe = otg;
	cfg.hubp = hubpL;
	cfg.partnerHubp = hubpR;
	cfg.segmentWidth = 1920u;
	cfg.rasterHeight = 2160u;
	cfg.mcAddr = 0x008002000000ull;
	cfg.width = 64u;
	cfg.height = 64u;
	cfg.x = 200; // left-only
	cfg.y = 300;
	cfg.pixClkKhz = 1408000u;
	cfg.enabled = true;

	auto countWritesToPipe = [&](uint32_t pipe) -> size_t {
		const uint32_t hBase = pipe * kSeg2HubpStride;
		const uint32_t dBase = pipe * kSeg2DppStride;
		size_t n = 0u;
		for (const auto &w : mock.writes) {
			if (w.offset == hBase + kSeg2HubpCursorPosition ||
			    w.offset == hBase + kSeg2HubpCursorHotSpot ||
			    w.offset == hBase + kSeg2HubpCursorDstOffset ||
			    w.offset == hBase + kSeg2HubpCursorControl ||
			    w.offset == hBase + kSeg2HubpMallConfig ||
			    w.offset == dBase + kSeg2DppCursorCmControl ||
			    w.offset == dBase + kSeg2DppCmControl) {
				++n;
			}
		}
		return n;
	};
	auto wroteCtrlOnPipe = [&](uint32_t pipe) -> bool {
		for (const auto &w : mock.writes) {
			if (w.offset == hubp_reg(pipe, kSeg2HubpCursorControl) ||
			    w.offset == dpp_reg(pipe, kSeg2DppCursorCmControl)) {
				return true;
			}
		}
		return false;
	};

	// 1. Initial program populates cached mask for left-only.
	uint8_t visMask = 0u;
	check(program_cursor_plane(mock.hw(), cfg, &visMask), "2:1 ODM program_cursor_plane left-only succeeds");
	check(visMask == odm_vis_mask(true, false), "program_cursor_plane records left-only visMask");

	// 2. Steady-state left-only move: strictly 5 writes (OTG lock, 3 pos regs on HUBP2, OTG unlock),
	//    strictly 1 read (OTG lock status poll), zero writes to HUBP3 or any control/CM/MALL reg.
	mock.clearLog();
	cfg.x = 240; cfg.y = 320;
	check(move_cursor_plane(mock.hw(), cfg, false, &visMask), "cached left-only steady move succeeds");
	check(visMask == odm_vis_mask(true, false), "cached left-only steady move preserves visMask");
	check(mock.writes.size() == 5u && mock.reads.size() == 1u && mock.reads[0] == lockReg &&
	      mock.writes[0].offset == lockReg && mock.writes[0].value == 1u &&
	      mock.writes[1].offset == hubp_reg(hubpL, kSeg2HubpCursorPosition) &&
	      mock.writes[2].offset == hubp_reg(hubpL, kSeg2HubpCursorHotSpot) &&
	      mock.writes[3].offset == hubp_reg(hubpL, kSeg2HubpCursorDstOffset) &&
	      mock.writes[4].offset == lockReg && mock.writes[4].value == 0u &&
	      countWritesToPipe(hubpR) == 0u && !wroteCtrlOnPipe(hubpL),
	      "cached left-only steady move emits only 3 pos writes on HUBP2 and 0 extra BAR5 reads");

	// 3. Cross into seam (x=1900): HUBP2 stays pos-only, HUBP3 transitions off->on with MALL/CM/control.
	mock.regs[hubp_reg(hubpR, kSeg2HubpMallConfig)] = 0x07u;
	mock.regs[dpp_reg(hubpR, kSeg2DppCmControl)] = 0x1u;
	mock.clearLog();
	cfg.x = 1900; cfg.y = 500;
	check(move_cursor_plane(mock.hw(), cfg, false, &visMask), "cached left->seam transition succeeds");
	check(visMask == odm_vis_mask(true, true), "left->seam updates visMask to both pipes");
	check(!wroteCtrlOnPipe(hubpL) && wroteCtrlOnPipe(hubpR) &&
	      mock.regs[hubp_reg(hubpR, kSeg2HubpMallConfig)] == 0x03u &&
	      mock.regs[dpp_reg(hubpR, kSeg2DppCmControl)] == 0u &&
	      (mock.regs[hubp_reg(hubpR, kSeg2HubpCursorControl)] & 1u) == 1u,
	      "left->seam leaves HUBP2 control untouched and initializes HUBP3 MALL/CM/control");

	// 4. Steady-state seam-straddling move (x=1905): 8 writes (OTG lock + 6 pos regs + unlock), 1 read.
	mock.clearLog();
	cfg.x = 1905; cfg.y = 505;
	check(move_cursor_plane(mock.hw(), cfg, false, &visMask), "cached seam steady move succeeds");
	check(visMask == odm_vis_mask(true, true), "seam steady move preserves both-pipes visMask");
	check(mock.writes.size() == 8u && mock.reads.size() == 1u &&
	      !wroteCtrlOnPipe(hubpL) && !wroteCtrlOnPipe(hubpR),
	      "cached seam steady move emits only 6 pos writes and 0 control/MALL/CM ops");

	// 5. Exit seam to right-only (x=2200): disables HUBP2 only, updates HUBP3 pos without HUBP3 control.
	mock.clearLog();
	cfg.x = 2200; cfg.y = 600;
	check(move_cursor_plane(mock.hw(), cfg, false, &visMask), "cached seam->right transition succeeds");
	check(visMask == odm_vis_mask(false, true), "seam->right updates visMask to right-only");
	check(wroteCtrlOnPipe(hubpL) && !wroteCtrlOnPipe(hubpR) &&
	      (mock.regs[hubp_reg(hubpL, kSeg2HubpCursorControl)] & 1u) == 0u &&
	      (mock.regs[hubp_reg(hubpR, kSeg2HubpCursorControl)] & 1u) == 1u,
	      "seam->right disables only HUBP2 and keeps HUBP3 control untouched");

	// 6. Steady-state right-only move (x=2300): 5 writes, 1 read, 0 writes to HUBP2.
	mock.clearLog();
	cfg.x = 2300; cfg.y = 620;
	check(move_cursor_plane(mock.hw(), cfg, false, &visMask), "cached right-only steady move succeeds");
	check(mock.writes.size() == 5u && mock.reads.size() == 1u &&
	      countWritesToPipe(hubpL) == 0u && !wroteCtrlOnPipe(hubpR),
	      "cached right-only steady move emits only 3 pos writes on HUBP3 and 0 HUBP2 writes");

	// 7. Visibility hide->show restores DPP CM unity scale on active right pipe.
	mock.clearLog();
	cfg.enabled = false;
	check(move_cursor_plane(mock.hw(), cfg, true, &visMask) && visMask == odm_vis_mask(false, false),
	      "cached visibility=false clears both pipe bits while keeping known bit");
	mock.regs[dpp_reg(hubpR, kSeg2DppCursorCmScaleGY)] = 0u;
	mock.regs[dpp_reg(hubpR, kSeg2DppCursorCmScaleRB)] = 0u;
	mock.regs[dpp_reg(hubpR, kSeg2DppCursorCmMatrix)] = 1u;
	mock.clearLog();
	cfg.enabled = true;
	check(move_cursor_plane(mock.hw(), cfg, true, &visMask) && visMask == odm_vis_mask(false, true) &&
	      mock.regs[dpp_reg(hubpR, kSeg2DppCursorCmScaleGY)] == kFp16One &&
	      mock.regs[dpp_reg(hubpR, kSeg2DppCursorCmScaleRB)] == kFp16One &&
	      mock.regs[dpp_reg(hubpR, kSeg2DppCursorCmMatrix)] == 0u,
	      "cached visibility=true restores DPP CM unity scale on active 2:1 ODM pipe");

	// 8. Write failure invalidates cached mask so the next move conservatively resyncs both pipes.
	mock.clearLog();
	mock.failOnWriteNum = 2u;
	check(!move_cursor_plane(mock.hw(), cfg, false, &visMask), "injected write failure returns false");
	check(visMask == 0u, "failed move_cursor_plane invalidates cached visMask to 0");
	mock.clearLog();
	check(move_cursor_plane(mock.hw(), cfg, false, &visMask) &&
	      visMask == odm_vis_mask(false, true) &&
	      wroteCtrlOnPipe(hubpL) && wroteCtrlOnPipe(hubpR),
	      "invalidated visMask forces conservative resync of both pipes on next move");

	// 9. program_cursor_plane write failure leaves outOdmVisMask cleared.
	mock.clearLog();
	mock.failOnWriteNum = 3u;
	check(!program_cursor_plane(mock.hw(), cfg, &visMask) && visMask == 0u,
	      "failed program_cursor_plane leaves outOdmVisMask cleared");
}

void test_mpc_cur_vupdate_lock_set() {
	using namespace rdna4cursor;

	// Verify exact DCN 4.01 DMU Seg3 MPCC_UPDATE_LOCK_SEL & CUR_VUPDATE_LOCK_SET offsets
	// stay strictly inside dcn41_allow_ranges.h for all 4 pipes.
	check(kSeg3Mpcc0UpdateLockSel == 0x0005u && kSeg3MpccStride == 0x0015u &&
	      kSeg3CurVupdateLockSet0 == 0x02c5u && kSeg3CurVupdateLockSetStride == 0x0005u,
	      "DCN 4.01 MPC CUR_VUPDATE_LOCK_SET and MPCC_UPDATE_LOCK_SEL constants verified");
	for (uint32_t p = 0u; p < kCursorMaxPipes; ++p) {
		check(dcn41_allow_classify(kDefaultDmuSeg3Base + cur_vupdate_lock_reg(p), 0x20000u, nullptr, nullptr) ==
		          DCN41_ALLOW_OK,
		      "CUR_VUPDATE_LOCK_SET register passes dcn41 allowlist");
		check(!dcn41_is_read_hazard(kDefaultDmuSeg3Base + mpcc_update_lock_sel_reg(p)),
		      "MPCC_UPDATE_LOCK_SEL register has no read hazard");
	}

	auto hasAnyOtgLockWrite = [](const MockCursorHw &m) -> bool {
		for (const auto &w : m.writes) {
			if (MockCursorHw::isOtgMasterLock(w.offset)) return true;
		}
		return false;
	};

	// 1. Single-pipe move & disable with Seg3 wired: uses CUR_VUPDATE_LOCK_SET[lockSet]
	//    with ZERO OTG_MASTER_UPDATE_LOCK writes, ZERO UPDATE_LOCK_STATUS polls, ZERO IODelay.
	{
		MockCursorHw mock;
		mock.seg3Regs[mpcc_update_lock_sel_reg(2u)] = 2u;
		CursorPlaneConfig cfg {};
		cfg.pipe = 2u;
		cfg.hubp = 2u;
		cfg.mcAddr = 0x008002000000ull;
		cfg.width = 64u;
		cfg.height = 64u;
		cfg.x = 400;
		cfg.y = 300;
		cfg.pixClkKhz = 594000u;
		cfg.enabled = true;

		check(!cursor_program_needs_otg_lock(mock.hwWithSeg3(), cfg),
		      "cursor_program_needs_otg_lock is false when seg3 wired and CM_BYPASS==0");
		check(cursor_program_needs_otg_lock(mock.hw(), cfg),
		      "cursor_program_needs_otg_lock is true when wrSeg3 == nullptr");

		mock.clearLog();
		check(move_cursor_plane(mock.hwWithSeg3(), cfg, false), "Seg3 single-pipe move succeeds");
		check(!hasAnyOtgLockWrite(mock) && mock.delayCalls == 0u && mock.reads.empty() &&
		      mock.seg3Writes.size() == 2u &&
		      mock.seg3Writes[0].offset == cur_vupdate_lock_reg(2u) && mock.seg3Writes[0].value == 1u &&
		      mock.seg3Writes[1].offset == cur_vupdate_lock_reg(2u) && mock.seg3Writes[1].value == 0u &&
		      mock.writes.size() == 3u,
		      "Seg3 single-pipe pure move uses CUR_VUPDATE_LOCK_SET2 with zero OTG lock writes, polls, or delays");

		mock.clearLog();
		check(disable_cursor_plane_pipes(mock.hwWithSeg3(), 2u, 2u, UINT32_MAX),
		      "Seg3 single-pipe disable succeeds");
		check(!hasAnyOtgLockWrite(mock) && mock.delayCalls == 0u &&
		      mock.seg3Writes.size() == 2u &&
		      mock.seg3Writes[0].offset == cur_vupdate_lock_reg(2u) && mock.seg3Writes[0].value == 1u &&
		      mock.seg3Writes[1].offset == cur_vupdate_lock_reg(2u) && mock.seg3Writes[1].value == 0u,
		      "Seg3 disable uses CUR_VUPDATE_LOCK_SET2 with zero OTG lock contention");
	}

	// 2. 2:1 ODM dual-pipe (HUBP2 + HUBP3): identical lock-set locks once; distinct lock-sets lock both
	//    and unlock in reverse order; second lock failure rolls back first lock cleanly.
	{
		MockCursorHw mock;
		const uint32_t otg = 2u, hubpL = 2u, hubpR = 3u;
		mock.seg3Regs[mpcc_update_lock_sel_reg(hubpL)] = 2u;
		mock.seg3Regs[mpcc_update_lock_sel_reg(hubpR)] = 2u;

		CursorPlaneConfig cfg {};
		cfg.pipe = otg;
		cfg.hubp = hubpL;
		cfg.partnerHubp = hubpR;
		cfg.segmentWidth = 1920u;
		cfg.rasterHeight = 2160u;
		cfg.mcAddr = 0x008002000000ull;
		cfg.width = 64u;
		cfg.height = 64u;
		cfg.x = 1900; // straddles seam
		cfg.y = 1000;
		cfg.pixClkKhz = 1462630u;
		cfg.enabled = true;

		uint8_t visMask = 0u;
		check(program_cursor_plane(mock.hwWithSeg3(), cfg, &visMask),
		      "2:1 ODM program_cursor_plane with CM_BYPASS==0 uses CUR_VUPDATE_LOCK_SET");
		check(!hasAnyOtgLockWrite(mock) && mock.delayCalls == 0u &&
		      mock.seg3Writes.size() == 2u &&
		      mock.seg3Writes[0].offset == cur_vupdate_lock_reg(2u) && mock.seg3Writes[0].value == 1u &&
		      mock.seg3Writes[1].offset == cur_vupdate_lock_reg(2u) && mock.seg3Writes[1].value == 0u,
		      "2:1 ODM shared lock-set locks CUR_VUPDATE_LOCK_SET2 once with zero OTG lock writes");

		mock.clearLog();
		cfg.x = 1905;
		check(move_cursor_plane(mock.hwWithSeg3(), cfg, false, &visMask),
		      "2:1 ODM steady seam move with Seg3 succeeds");
		check(!hasAnyOtgLockWrite(mock) && mock.delayCalls == 0u &&
		      mock.writes.size() == 6u && mock.seg3Writes.size() == 2u,
		      "2:1 ODM steady seam move writes 6 HUBP pos regs under CUR_VUPDATE_LOCK_SET2 with zero delays");

		// Distinct MPCC_UPDATE_LOCK_SEL on partner pipe (2 vs 3) locks both and unlocks reverse (3 then 2).
		mock.seg3Regs[mpcc_update_lock_sel_reg(hubpR)] = 3u;
		mock.clearLog();
		cfg.x = 1910;
		check(move_cursor_plane(mock.hwWithSeg3(), cfg, false, &visMask),
		      "2:1 ODM distinct lock-set move succeeds");
		check(!hasAnyOtgLockWrite(mock) && mock.delayCalls == 0u &&
		      mock.seg3Writes.size() == 4u &&
		      mock.seg3Writes[0].offset == cur_vupdate_lock_reg(2u) && mock.seg3Writes[0].value == 1u &&
		      mock.seg3Writes[1].offset == cur_vupdate_lock_reg(3u) && mock.seg3Writes[1].value == 1u &&
		      mock.seg3Writes[2].offset == cur_vupdate_lock_reg(3u) && mock.seg3Writes[2].value == 0u &&
		      mock.seg3Writes[3].offset == cur_vupdate_lock_reg(2u) && mock.seg3Writes[3].value == 0u,
		      "2:1 ODM distinct lock-sets bracket writes with SET2=1,SET3=1 .. SET3=0,SET2=0");

		// Failure acquiring second lock-set rolls back first lock-set fail-closed.
		mock.clearLog();
		mock.failOnSeg3WriteNum = 2u;
		check(!move_cursor_plane(mock.hwWithSeg3(), cfg, false, &visMask),
		      "failed second CUR_VUPDATE_LOCK_SET write fails closed");
		check(mock.writes.empty() && mock.seg3Regs[cur_vupdate_lock_reg(2u)] == 0u,
		      "failed second lock-set immediately releases SET2 without touching HUBP regs");

		// When CM_BYPASS == 1 on partner DPP, program_cursor_plane falls back to OTG_MASTER_UPDATE_LOCK
		// to keep CM sub-block init atomic, then switches to CUR_VUPDATE_LOCK_SET once CM_BYPASS == 0.
		mock.clearLog();
		mock.regs[dpp_reg(hubpR, kSeg2DppCmControl)] = kCmControlBypassBit;
		check(cursor_program_needs_otg_lock(mock.hwWithSeg3(), cfg),
		      "cursor_program_needs_otg_lock detects partner CM_BYPASS==1");
		check(program_cursor_plane(mock.hwWithSeg3(), cfg, &visMask),
		      "program_cursor_plane with CM_BYPASS==1 succeeds via OTG_MASTER_UPDATE_LOCK");
		check(hasAnyOtgLockWrite(mock) && mock.seg3Writes.empty() &&
		      mock.regs[dpp_reg(hubpR, kSeg2DppCmControl)] == 0u,
		      "program_cursor_plane with CM_BYPASS==1 uses OTG lock and clears CM_BYPASS");
		check(!cursor_program_needs_otg_lock(mock.hwWithSeg3(), cfg),
		      "subsequent program_cursor_plane no longer needs OTG lock once CM_BYPASS==0");
	}
}

} // namespace

int main() {
	test_mall_cursor_uses_padded_footprint();
	test_allowlist_and_program_all_pipes();
	test_position_and_hotspot_encoding();
	test_move_visibility_only_controls();
	test_pack_64x128_hidpi_and_premult();
	test_plan_cursor_slot();
	test_cross_mapped_otg_hubp_cursor();
	test_hidpi_converted_cursor_and_top_left_coords();
	test_cm_bypass_enable_for_cursor();
	test_scaled_cursor_dims_and_positions();
	test_scale_and_pack_cursor_surface_premult_bilinear();
	test_odm_dual_pipe_cursor_seam_and_lifecycle();
	test_odm_dual_pipe_cached_visibility_fast_path();
	test_mpc_cur_vupdate_lock_set();
	std::printf("dcn41_cursor_test: %d checks, %d failed\n", gChecks, gFails);
	return gFails ? 1 : 0;
}
