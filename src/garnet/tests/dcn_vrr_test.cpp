// Offline host tests for DCN 4.01 VRR / FreeSync:
// EDID 0xFD Display Range Limits, AMD FreeSync VSDB, and CTA-861 HDMI Forum VSDB parsing,
// generic OTG_V_TOTAL_MIN / OTG_V_TOTAL_MAX integer clamping across diverse display timings,
// DP Adaptive-Sync SDP and AMD FreeSync SPD packet encoders, DCN 4.01 OTG/VPG hardware
// programming & teardown across OTG0..3 / DIG0..3, VPG SRAM fail-closed handling, and
// dcn41_allow_ranges enforcement.

#include "dcn/dcn_vrr_pure.h"
#include "dcn41_allow_ranges.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unordered_map>
#include <vector>

namespace {

bool absAllowed(uint32_t absDw) {
	for (uint32_t i = 0u; i < DCN41_HARD_DENY_COUNT; ++i) {
		if (absDw >= dcn41_hard_deny[i].abs_lo && absDw <= dcn41_hard_deny[i].abs_hi) return false;
	}
	for (uint32_t i = 0u; i < DCN41_DENY_BLOCK_COUNT; ++i) {
		if (absDw >= dcn41_deny_blocks[i].abs_lo && absDw <= dcn41_deny_blocks[i].abs_hi) return false;
	}
	for (uint32_t i = 0u; i < DCN41_ALLOW_RANGE_COUNT; ++i) {
		if (absDw >= dcn41_allow_ranges[i].abs_lo && absDw <= dcn41_allow_ranges[i].abs_hi) return true;
	}
	return false;
}

void fixChecksum(uint8_t block[128]) {
	uint32_t sum = 0u;
	for (size_t i = 0u; i < 127u; ++i) sum += block[i];
	block[127] = static_cast<uint8_t>((256u - (sum & 0xffu)) & 0xffu);
}

void initEdidWithRange(uint8_t edid[256], uint8_t extCount, uint32_t minV, uint32_t maxV,
                       bool continuousFreq) {
	memset(edid, 0, 256u);
	static constexpr uint8_t kHdr[8] = { 0x00u, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0x00u };
	memcpy(edid, kHdr, 8u);
	edid[18] = 1u;
	edid[19] = 4u;
	edid[20] = 0xa5u;
	edid[24] = continuousFreq ? 0x01u : 0x00u;
	edid[126] = extCount;

	if (minV > 0u || maxV > 0u) {
		uint8_t *d = edid + 54u;
		d[0] = 0u; d[1] = 0u; d[2] = 0u; d[3] = 0xfdu;
		uint8_t offFlags = 0u;
		uint32_t encMin = minV;
		uint32_t encMax = maxV;
		if (encMin > 255u) { offFlags |= 0x01u; encMin -= 255u; }
		if (encMax > 255u) { offFlags |= 0x02u; encMax -= 255u; }
		d[4] = offFlags;
		d[5] = static_cast<uint8_t>(encMin & 0xffu);
		d[6] = static_cast<uint8_t>(encMax & 0xffu);
		d[7] = 30u;
		d[8] = 250u;
		d[9] = 150u;
		d[10] = 0x01u;
	}
	fixChecksum(edid);
}

void buildCtaVsdbExt(uint8_t ext[128], const uint8_t *payload, size_t payloadLen) {
	memset(ext, 0, 128u);
	ext[0] = 0x02u;
	ext[1] = 0x03u;
	size_t pos = 4u;
	if (payload && payloadLen > 0u) {
		ext[pos++] = static_cast<uint8_t>((3u << 5) | (payloadLen & 0x1fu));
		memcpy(ext + pos, payload, payloadLen);
		pos += payloadLen;
	}
	ext[2] = static_cast<uint8_t>(pos);
	fixChecksum(ext);
}

rdna4edidmodes::DetailedTiming makeTiming(uint32_t w, uint32_t h, uint32_t hb, uint32_t vb,
                                          uint64_t pclkHz) {
	rdna4edidmodes::DetailedTiming t {};
	t.width = w;
	t.height = h;
	t.hBlank = hb;
	t.vBlank = vb;
	t.pixelClockHz = pclkHz;
	return t;
}

void testBootArgGate() {
	assert(!rdna4vrr::boot_arg_enabled(false, 0u));
	assert(!rdna4vrr::boot_arg_enabled(false, 1u));
	assert(!rdna4vrr::boot_arg_enabled(true, 0u));
	assert(rdna4vrr::boot_arg_enabled(true, 1u));
}

void testMalformedEdidFailClosed() {
	rdna4vrr::VrrCaps caps {};
	assert(!rdna4vrr::parseEdidVrrCaps(nullptr, 256u, &caps));
	assert(!caps.valid && !caps.supported);

	uint8_t bad[256] {};
	assert(!rdna4vrr::parseEdidVrrCaps(bad, 64u, &caps));
	assert(!rdna4vrr::parseEdidVrrCaps(bad, 256u, &caps));

	// Bad base checksum fails closed.
	initEdidWithRange(bad, 0u, 48u, 144u, true);
	bad[127] ^= 0x80u;
	assert(!rdna4vrr::parseEdidVrrCaps(bad, 256u, &caps));

	// Inverted range (min > max) rejected.
	initEdidWithRange(bad, 0u, 120u, 60u, true);
	assert(rdna4vrr::parseEdidVrrCaps(bad, 128u, &caps));
	assert(caps.valid && !caps.supported);

	// Too narrow range (58..60 Hz, span < 5 Hz) rejected.
	initEdidWithRange(bad, 0u, 58u, 60u, true);
	assert(rdna4vrr::parseEdidVrrCaps(bad, 128u, &caps));
	assert(caps.valid && !caps.supported);

	// Base 0xFD without continuous-frequency flag and without DPCD Adaptive-Sync rejected.
	initEdidWithRange(bad, 0u, 48u, 144u, false);
	assert(rdna4vrr::parseEdidVrrCaps(bad, 128u, &caps, /*dpcdMsaTimingParIgnore=*/false));
	assert(caps.valid && !caps.supported);

	// Same EDID WITH DPCD 0x0007 bit 6 set -> accepted via EdidRangeLimits!
	assert(rdna4vrr::parseEdidVrrCaps(bad, 128u, &caps, /*dpcdMsaTimingParIgnore=*/true));
	assert(caps.supported && caps.source == rdna4vrr::VrrSource::EdidRangeLimits);
	assert(caps.vMinHz == 48u && caps.vMaxHz == 144u);
}

void testEdidVrrSources() {
	uint8_t edid[256] {};
	rdna4vrr::VrrCaps caps {};

	// 1. AMD FreeSync VSDB (OUI 0x00001A) v2: 48-160 Hz.
	initEdidWithRange(edid, 1u, 48u, 160u, true);
	const uint8_t amdVsdb[10] = { 0x1au, 0x00u, 0x00u, 0x02u, 0x01u, 48u, 160u, 0u, 0u, 0u };
	buildCtaVsdbExt(edid + 128u, amdVsdb, sizeof(amdVsdb));
	assert(rdna4vrr::parseEdidVrrCaps(edid, sizeof(edid), &caps, true));
	assert(caps.supported && caps.hasAmdVsdb && caps.source == rdna4vrr::VrrSource::AmdFreeSyncVsdb);
	assert(caps.amdVsdbVersion == 2u && caps.vMinHz == 48u && caps.vMaxHz == 160u);

	// 2. CTA-861 HDMI Forum VSDB (OUI 0xC45DD8): 40-240 Hz (10-bit VRRmax = 240).
	initEdidWithRange(edid, 1u, 0u, 0u, false);
	const uint8_t hfVsdb[10] = { 0xd8u, 0x5du, 0xc4u, 0x01u, 0x78u, 0x80u, 0x00u, 0x00u, 40u, 240u };
	buildCtaVsdbExt(edid + 128u, hfVsdb, sizeof(hfVsdb));
	assert(rdna4vrr::parseEdidVrrCaps(edid, sizeof(edid), &caps, false));
	assert(caps.supported && caps.hasHdmiForumVrr && caps.source == rdna4vrr::VrrSource::HdmiForumVsdb);
	assert(caps.vMinHz == 40u && caps.vMaxHz == 240u);

	// 3. EDID 1.4 0xFD with >255 Hz offset (48-360 Hz continuous frequency display).
	initEdidWithRange(edid, 0u, 48u, 360u, true);
	assert(rdna4vrr::parseEdidVrrCaps(edid, 128u, &caps, false));
	assert(caps.supported && caps.source == rdna4vrr::VrrSource::EdidRangeLimits);
	assert(caps.vMinHz == 48u && caps.vMaxHz == 360u);
}

void testVrrTimingBoundsMatrix() {
	struct Case {
		const char *label;
		rdna4edidmodes::DetailedTiming timing;
		uint32_t edidMinHz;
		uint32_t edidMaxHz;
		uint32_t expectEffMinHz;
		uint32_t expectEffMaxHz;
		bool expectLfc;
	};
	const Case cases[] = {
		// 1080p60 on 40-75 Hz FreeSync monitor (clamped to active 60 Hz).
		{ "1080p60", makeTiming(1920u, 1080u, 280u, 45u, 148500000ULL), 40u, 75u, 40u, 60u, false },
		// 1440p144 CVT-RB2 on 48-144 Hz monitor (LFC eligible: 144 >= 2*48).
		{ "1440p144", rdna4edidmodes::makeCvtRb2Timing(2560u, 1440u, 144u), 48u, 144u, 48u, 144u, true },
		// 4K120 CTA VIC 118 on 48-160 Hz monitor (clamped to active 120 Hz, LFC eligible).
		{ "4K120", makeTiming(3840u, 2160u, 560u, 90u, 1188000000ULL), 48u, 160u, 48u, 120u, true },
		// 4K160 CVT-RB2 on 48-160 Hz monitor (full 48-160 Hz span, LFC eligible).
		{ "4K160", rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u), 48u, 160u, 48u, 160u, true },
		// 4K160 on 24-240 Hz wide-range panel: verifies 15-bit hardware vTotalMax clamp <= 32768.
		{ "4K160-wide", rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u), 24u, 240u, 24u, 160u, true },
	};

	for (const auto &c : cases) {
		rdna4vrr::VrrCaps caps {};
		caps.valid = true;
		caps.supported = true;
		caps.source = rdna4vrr::VrrSource::AmdFreeSyncVsdb;
		caps.vMinHz = c.edidMinHz;
		caps.vMaxHz = c.edidMaxHz;

		const auto b = rdna4vrr::computeVrrTimingBounds(c.timing, caps);
		assert(b.valid);
		assert(b.effectiveMinHz == c.expectEffMinHz);
		assert(b.effectiveMaxHz == c.expectEffMaxHz);
		assert(b.lfcEligible == c.expectLfc);
		assert(b.vTotalMin >= static_cast<uint32_t>(c.timing.vTotal()));
		assert(b.vTotalMax > b.vTotalMin);
		assert(b.vTotalMax <= rdna4vrr::kOtgVTotalMaxLines);
		assert(b.vTotalMinReg == b.vTotalMin - 1u);
		assert(b.vTotalMaxReg == b.vTotalMax - 1u);
		assert(b.achievedMinMilliHz < b.achievedMaxMilliHz);
	}

	// Interlaced timing and mode below vMinHz fail closed.
	rdna4vrr::VrrCaps caps {};
	caps.valid = true;
	caps.supported = true;
	caps.vMinHz = 48u;
	caps.vMaxHz = 144u;
	auto inter = makeTiming(1920u, 1080u, 280u, 45u, 148500000ULL);
	inter.interlaced = true;
	assert(!rdna4vrr::computeVrrTimingBounds(inter, caps).valid);

	auto low30 = makeTiming(1920u, 1080u, 280u, 45u, 74250000ULL); // 30 Hz < 48 Hz vMin
	assert(!rdna4vrr::computeVrrTimingBounds(low30, caps).valid);
}

void testPackets() {
	rdna4vrr::VrrTimingBounds b {};
	b.valid = true;
	b.effectiveMinHz = 48u;
	b.effectiveMaxHz = 144u;
	b.vTotalMin = 1525u;
	b.vTotalMax = 4575u;

	uint8_t asPkt[36] {};
	rdna4vrr::packDpAdaptiveSyncSdp(b, true, asPkt);
	assert(asPkt[0] == 0x00u && asPkt[1] == 0x22u && asPkt[2] == 0x02u && asPkt[3] == 0x08u);
	assert((static_cast<uint32_t>(asPkt[4]) | (static_cast<uint32_t>(asPkt[5]) << 8)) == 1525u);
	assert(asPkt[6] == 144u && (asPkt[7] & (1u << 2)) != 0u && asPkt[9] == 1u);

	uint8_t fsDp[36] {};
	rdna4vrr::packFreeSyncSpdSdp(b, true, true, true, fsDp);
	assert(fsDp[0] == 0x00u && fsDp[1] == 0x83u);
	assert(fsDp[6] == 0x1au && fsDp[7] == 0x00u && fsDp[8] == 0x00u);
	assert(fsDp[11] == 0x07u && fsDp[12] == 48u && fsDp[13] == 144u);

	uint8_t fsHdmi[36] {};
	rdna4vrr::packHdmiFreeSyncSpd(b, true, true, true, fsHdmi);
	assert(fsHdmi[0] == 0x83u && fsHdmi[1] == 0x01u && fsHdmi[2] == 0x09u);
	assert(fsHdmi[5] == 0x1au && fsHdmi[6] == 0x00u && fsHdmi[7] == 0x00u);
	assert(fsHdmi[10] == 0x07u && fsHdmi[11] == 48u && fsHdmi[12] == 144u);
	uint32_t sum = fsHdmi[0] + fsHdmi[1] + fsHdmi[2] + fsHdmi[4];
	for (size_t i = 5u; i <= 12u; ++i) sum += fsHdmi[i];
	assert((sum & 0xffu) == 0u);
}

struct MockVrrHw {
	std::unordered_map<uint32_t, uint32_t> regs;
	std::vector<uint32_t> writtenAbs;
	std::vector<uint32_t> vpgDataWords;
	bool vpgStuckAsleep { false };
	uint32_t failWriteSeg2Off { 0xffffffffu };
};

uint32_t mockRdSeg(void *c, uint32_t segIdx, uint32_t off) {
	auto *m = static_cast<MockVrrHw *>(c);
	assert(!rdna4modeset::is_read_hazard_seg(segIdx, off));
	const uint32_t absDw = dcn41_allow_expected_segs[segIdx] + off;
	// Simulate VPG SRAM power state bit 8.
	if (segIdx == 2u) {
		for (uint32_t d = 0u; d < 4u; ++d) {
			if (off == rdna4modeset::kSeg2Vpg0MemPwr + d * rdna4modeset::kSeg2DigStride) {
				if (m->vpgStuckAsleep) return rdna4modeset::kVpgMemPwrState;
				auto it = m->regs.find(absDw);
				return (it != m->regs.end()) ? (it->second & ~rdna4modeset::kVpgMemPwrState) : 0u;
			}
		}
	}
	auto it = m->regs.find(absDw);
	return (it != m->regs.end()) ? it->second : 0u;
}

bool mockWrSeg(void *c, uint32_t segIdx, uint32_t off, uint32_t val) {
	auto *m = static_cast<MockVrrHw *>(c);
	assert(segIdx >= 1u && segIdx <= 3u);
	if (segIdx == 2u && off == m->failWriteSeg2Off) return false;
	const uint32_t absDw = dcn41_allow_expected_segs[segIdx] + off;
	assert(absAllowed(absDw));
	m->regs[absDw] = val;
	m->writtenAbs.push_back(absDw);
	if (segIdx == 2u) {
		for (uint32_t d = 0u; d < 4u; ++d) {
			if (off == rdna4modeset::kSeg2Vpg0PacketData + d * rdna4modeset::kSeg2DigStride) {
				m->vpgDataWords.push_back(val);
			}
		}
	}
	return true;
}

void mockDelayUs(void *, uint32_t) {}

void testHardwareProgramTeardownAndVpgSafety() {
	// Pin exact dcn_4_1_0_offset.h & dcn_4_1_0_sh_mask.h register/bitfield constants.
	static_assert(rdna4vrr::kDpSecGsp4Enable == 0x01000000u, "DP_SEC_GSP4_ENABLE bit 24");
	static_assert(rdna4vrr::kDpSecGsp5Enable == 0x02000000u, "DP_SEC_GSP5_ENABLE bit 25");
	static_assert(rdna4vrr::kSeg2Dig0HdmiGenPktCtrl0 == 0x20a5u, "HDMI_GENERIC_PACKET_CONTROL0");
	static_assert(rdna4vrr::kHdmiGeneric4Send == 0x00010000u, "HDMI_GENERIC4_SEND bit 16");
	static_assert(rdna4vrr::kHdmiGeneric4Cont == 0x00020000u, "HDMI_GENERIC4_CONT bit 17");
	static_assert(rdna4vrr::kOtgForceLockOnEvent == 0x00000010u, "OTG_FORCE_LOCK_ON_EVENT bit 4");
	static_assert(rdna4vrr::kOtgSetVTotalMinMaskBits == 0xffff0000u, "OTG_SET_V_TOTAL_MIN_MASK [31:16]");

	const auto timing = rdna4edidmodes::makeCvtRb2Timing(2560u, 1440u, 144u);
	rdna4vrr::VrrCaps caps {};
	caps.valid = true;
	caps.supported = true;
	caps.source = rdna4vrr::VrrSource::AmdFreeSyncVsdb;
	caps.vMinHz = 48u;
	caps.vMaxHz = 144u;
	const auto bounds = rdna4vrr::computeVrrTimingBounds(timing, caps);
	assert(bounds.valid);

	// Test every OTG (0..3) paired with a distinct DIG (3 - otg) for both DP and HDMI.
	for (uint32_t otg = 0u; otg < 4u; ++otg) {
		const uint32_t dig = 3u - otg;
		for (int isDp = 0; isDp <= 1; ++isDp) {
			MockVrrHw mock {};
			const uint32_t ob = otg * rdna4vrr::kSeg2OtgStride;
			const uint32_t db = dig * rdna4vrr::kSeg2DigStride;
			const uint32_t base2 = dcn41_allow_expected_segs[2];
			// Preserve existing HDR10 + Audio + DSC bits in DP_SEC_CNTL.
			const uint32_t preSec = rdna4modeset::kDpSecStreamEnable |
			                        (1u << 4) | (1u << 8) | (1u << 12) |
			                        rdna4modeset::kDpSecGsp0Enable |
			                        rdna4modeset::kDpSecGsp3Enable;
			mock.regs[base2 + rdna4vrr::kSeg2Dp0SecCntl + db] = preSec;
			mock.regs[base2 + rdna4vrr::kSeg2Otg0VTotal + ob] =
			    (static_cast<uint32_t>(timing.vTotal()) - 1u);
			// Pre-populate unrelated OTG_V_TOTAL_CONTROL bits (bit 2 MID_REPLACING_MAX_EN, bits [15:5])
			// plus stale SET_V_TOTAL_MIN_MASK [31:16] to verify exact mask handling.
			const uint32_t unrelatedOtgBits = 0x00000504u;
			mock.regs[base2 + rdna4vrr::kSeg2Otg0VTotalControl + ob] = unrelatedOtgBits | 0x12340000u;

			rdna4modeset::Hw hw {};
			hw.cookie = &mock;
			hw.rdSeg = mockRdSeg;
			hw.wrSeg = mockWrSeg;
			hw.delayUs = mockDelayUs;

			rdna4aux::ActiveOutput out {};
			out.found = true;
			out.isDp = (isDp != 0);
			out.otg = otg;
			out.dig = dig;

			const auto r = rdna4vrr::configureVrrHardware(hw, out, bounds);
			assert(r.ok && r.otgProgrammed && r.sdpUploaded);
			assert(r.otg == otg && r.dig == dig);

			assert(mock.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMin + ob] == bounds.vTotalMinReg);
			assert(mock.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMax + ob] == bounds.vTotalMaxReg);
			const uint32_t ctrl = mock.regs[base2 + rdna4vrr::kSeg2Otg0VTotalControl + ob];
			assert(ctrl == (unrelatedOtgBits | rdna4vrr::kOtgVTotalMinSel | rdna4vrr::kOtgVTotalMaxSel));
			assert((ctrl & rdna4vrr::kOtgForceLockOnEvent) == 0u);
			assert((ctrl & 0xffff0000u) == 0u);

			if (isDp) {
				assert(mock.vpgDataWords.size() == 18u); // 2 VPG packets (slots 4 & 5) * 9 dwords
				const uint32_t sec = mock.regs[base2 + rdna4vrr::kSeg2Dp0SecCntl + db];
				assert((sec & preSec) == preSec);
				assert((sec & 0x03000000u) == 0x03000000u); // GSP4 (bit 24) & GSP5 (bit 25)
				assert((sec & 0x0c000000u) == 0u);          // Never touch GSP6/GSP7 (bits 26/27)
				// Verify VPG immediate update hit slots 4 & 5 ONLY (never slots 0/3/11..14).
				const uint32_t imm = mock.regs[base2 + rdna4modeset::kSeg2Vpg0ImmUpdate + db];
				assert((imm & ((1u << 4) | (1u << 5))) == ((1u << 4) | (1u << 5)));
				assert((imm & ((1u << 0) | (1u << 3) | (0xfu << 11))) == 0u);
			} else {
				assert(mock.vpgDataWords.size() == 9u); // 1 VPG packet (slot 4) * 9 dwords
				const uint32_t gen0 = mock.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl0 + db];
				assert((gen0 & 0x00030000u) == 0x00030000u); // HDMI_GENERIC4_SEND/CONT bits 16/17
				// Must NEVER write HDMI_GENERIC_PACKET_CONTROL2 (0x20aa).
				assert(mock.regs.find(base2 + 0x20aau + db) == mock.regs.end());
			}

			// Teardown must restore fixed VTotal, preserve unrelated OTG bits, and preserve preSec bits.
			assert(rdna4vrr::disableVrrHardware(hw, out, static_cast<uint32_t>(timing.vTotal())));
			assert(mock.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMin + ob] ==
			       static_cast<uint32_t>(timing.vTotal()) - 1u);
			assert(mock.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMax + ob] ==
			       static_cast<uint32_t>(timing.vTotal()) - 1u);
			assert(mock.regs[base2 + rdna4vrr::kSeg2Otg0VTotalControl + ob] == unrelatedOtgBits);
			if (isDp) {
				assert(mock.regs[base2 + rdna4vrr::kSeg2Dp0SecCntl + db] == preSec);
			} else {
				assert((mock.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl0 + db] &
				        rdna4vrr::kHdmiGeneric4Mask) == 0u);
			}
		}
	}

	// 1. VPG SRAM stuck asleep must fail closed BEFORE touching any OTG register.
	{
		MockVrrHw stuck {};
		stuck.vpgStuckAsleep = true;
		const uint32_t base2 = dcn41_allow_expected_segs[2];
		const uint32_t ob = 1u * rdna4vrr::kSeg2OtgStride;
		stuck.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMin + ob] = 1524u;
		stuck.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMax + ob] = 1524u;
		stuck.regs[base2 + rdna4vrr::kSeg2Otg0VTotalControl + ob] = 0u;
		rdna4modeset::Hw hw {};
		hw.cookie = &stuck;
		hw.rdSeg = mockRdSeg;
		hw.wrSeg = mockWrSeg;
		hw.delayUs = mockDelayUs;
		rdna4aux::ActiveOutput out {};
		out.found = true;
		out.isDp = true;
		out.otg = 1u;
		out.dig = 2u;
		const auto failRes = rdna4vrr::configureVrrHardware(hw, out, bounds);
		assert(!failRes.ok && !failRes.sdpUploaded && !failRes.otgProgrammed);
		assert(stuck.vpgDataWords.empty());
		// Zero OTG registers modified when VPG wake fails!
		assert(stuck.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMin + ob] == 1524u);
		assert(stuck.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMax + ob] == 1524u);
		assert(stuck.regs[base2 + rdna4vrr::kSeg2Otg0VTotalControl + ob] == 0u);
	}

	// 2. Partial failure when DP_SEC_CNTL write fails must roll back OTG DRR cleanly.
	{
		MockVrrHw partial {};
		const uint32_t base2 = dcn41_allow_expected_segs[2];
		const uint32_t ob = 2u * rdna4vrr::kSeg2OtgStride;
		const uint32_t db = 1u * rdna4vrr::kSeg2DigStride;
		partial.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMin + ob] = 2249u;
		partial.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMax + ob] = 2249u;
		partial.regs[base2 + rdna4vrr::kSeg2Otg0VTotalControl + ob] = 0x00000100u;
		partial.failWriteSeg2Off = rdna4vrr::kSeg2Dp0SecCntl + db;
		rdna4modeset::Hw hw {};
		hw.cookie = &partial;
		hw.rdSeg = mockRdSeg;
		hw.wrSeg = mockWrSeg;
		hw.delayUs = mockDelayUs;
		rdna4aux::ActiveOutput out {};
		out.found = true;
		out.isDp = true;
		out.otg = 2u;
		out.dig = 1u;
		const auto failRes = rdna4vrr::configureVrrHardware(hw, out, bounds);
		assert(!failRes.ok && !failRes.otgProgrammed);
		assert(partial.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMin + ob] == 2249u);
		assert(partial.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMax + ob] == 2249u);
		assert(partial.regs[base2 + rdna4vrr::kSeg2Otg0VTotalControl + ob] == 0x00000100u);
	}
}

}  // namespace

int main() {
	testBootArgGate();
	testMalformedEdidFailClosed();
	testEdidVrrSources();
	testVrrTimingBoundsMatrix();
	testPackets();
	testHardwareProgramTeardownAndVpgSafety();
	printf("dcn_vrr_test: ALL PASS\n");
	return 0;
}
