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
	std::vector<RegWrite> writes;
	std::vector<uint32_t> reads;
	uint32_t writeAttempts { 0u };
	uint32_t failOnWriteNum { 0u }; // 0 = never fail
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

	static void delay(void *cookie, uint32_t /*us*/) {
		auto *self = static_cast<MockCursorHw *>(cookie);
		++self->delayCalls;
	}

	rdna4cursor::CursorHw hw() {
		return rdna4cursor::CursorHw { this, &MockCursorHw::rd, &MockCursorHw::wr, &MockCursorHw::delay };
	}

	void clearLog() {
		writes.clear();
		reads.clear();
		writeAttempts = 0u;
		failOnWriteNum = 0u;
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

	// Re-show via move_cursor_plane must preserve 64-px pitch and bracket with OTG lock.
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
	mock.regs[kSeg2DppCmGamcorControl] = 2u;
	mock.regs[kSeg2DppCmHdrMultCoef] = 0xfff80000u;

	check(program_cursor_plane(mock.hw(), cfg), "program_cursor_plane clears GOP CM_BYPASS=1");
	check(mock.regs[kSeg2DppCmControl] == 0u, "CM_CONTROL.CM_BYPASS cleared to 0");
	check(mock.regs[kSeg2DppCmPostCscControl] == 0u &&
	      mock.regs[kSeg2DppCmBiasCrR] == 0u &&
	      mock.regs[kSeg2DppCmBiasYgCbB] == 0u &&
	      mock.regs[kSeg2DppCmDealpha] == 0u &&
	      mock.regs[kSeg2DppCmGamcorControl] == 0u,
	      "all CM sub-blocks initialized to identity before leaving CM bypass");
	check(mock.regs[kSeg2DppCmHdrMultCoef] == 0xfff9f000u,
	      "CM_HDR_MULT_COEF preserves upper bits [31:19] and sets 1.0 (0x1f000) in [18:0]");

	// Verify ordering: lock=1 -> all 6 CM sub-blocks -> CM_CONTROL=0 -> unlock=0.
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
		    off == kSeg2DppCmGamcorControl || off == kSeg2DppCmHdrMultCoef) {
			++subCount;
			idxLastSub = static_cast<int>(i);
		}
	}
	check(subCount == 6 && idxLock == 0 && idxLastSub > idxLock &&
	      idxCmCtl > idxLastSub && idxUnlock > idxCmCtl,
	      "CM sub-blocks written strictly before clearing CM_BYPASS inside OTG update lock");

	// When CM_BYPASS is already 0, active CM_POST_CSC (e.g. Night Shift) and CM regs are untouched.
	mock.clearLog();
	mock.regs[kSeg2DppCmPostCscControl] = 1u;
	mock.regs[kSeg2DppCmHdrMultCoef] = 0x12345u;
	check(program_cursor_plane(mock.hw(), cfg), "re-program with CM_BYPASS=0 succeeds");
	bool wroteAnyCm = false;
	for (const auto &w : mock.writes) {
		if (w.offset >= kSeg2DppCmControl && w.offset <= kSeg2DppCmDealpha) wroteAnyCm = true;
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
	std::printf("dcn41_cursor_test: %d checks, %d failed\n", gChecks, gFails);
	return gFails ? 1 : 0;
}
