// dcn_dp_dual_mode_test.cpp: Host ASan+UBSan tests for VESA DisplayPort Dual-Mode
// Standard (DP++) v1.1 Type-1 and Type-2 passive adapter detection (I2C slave 0x40),
// TMDS_OEN (0x20 bit 0) enabling, TMDS clock ceiling clamping, HDMI 2.1 FRL exclusion,
// legacy Type-1 fallback on NACK, native HDMI isolation, and DC_I2C 0x40 plan/flow.
#include "dcn/dcn_dp_dual_mode_pure.h"
#include "dcn/dcn41_hdmi_auto_pure.h"
#include "dcn/dcn_hdmi_modeset_pure.h"
#include "dcn/dispread_flow.h"
#include "dcn/primary_fb_pure.h"

#include <array>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

int gChecks = 0;
int gFailed = 0;

void expect(bool cond, const char *what) {
	++gChecks;
	if (!cond) {
		++gFailed;
		std::printf("FAIL: %s\n", what);
	}
}

void fixChecksum(uint8_t block[128]) {
	uint32_t sum = 0u;
	for (size_t i = 0u; i < 127u; ++i) sum += block[i];
	block[127] = static_cast<uint8_t>((256u - (sum & 0xFFu)) & 0xFFu);
}

void writeDtd(uint8_t *d, uint32_t pclk10k, uint32_t w, uint32_t hb,
              uint32_t h, uint32_t vb, uint32_t hso, uint32_t hsw,
              uint32_t vso, uint32_t vsw) {
	std::memset(d, 0, 18u);
	d[0] = static_cast<uint8_t>(pclk10k & 0xFFu);
	d[1] = static_cast<uint8_t>((pclk10k >> 8) & 0xFFu);
	d[2] = static_cast<uint8_t>(w & 0xFFu);
	d[3] = static_cast<uint8_t>(hb & 0xFFu);
	d[4] = static_cast<uint8_t>((((w >> 8) & 0x0Fu) << 4) | ((hb >> 8) & 0x0Fu));
	d[5] = static_cast<uint8_t>(h & 0xFFu);
	d[6] = static_cast<uint8_t>(vb & 0xFFu);
	d[7] = static_cast<uint8_t>((((h >> 8) & 0x0Fu) << 4) | ((vb >> 8) & 0x0Fu));
	d[8] = static_cast<uint8_t>(hso & 0xFFu);
	d[9] = static_cast<uint8_t>(hsw & 0xFFu);
	d[10] = static_cast<uint8_t>(((vso & 0x0Fu) << 4) | (vsw & 0x0Fu));
	d[11] = static_cast<uint8_t>((((hso >> 8) & 0x03u) << 6) |
	                             (((hsw >> 8) & 0x03u) << 4) |
	                             (((vso >> 4) & 0x03u) << 2) |
	                             ((vsw >> 4) & 0x03u));
	d[17] = 0x1Eu;
}

void initBaseEdid(uint8_t edid[256], uint8_t extCount) {
	std::memset(edid, 0, 256u);
	static constexpr uint8_t kHdr[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
	std::memcpy(edid, kHdr, 8u);
	edid[18] = 1u;
	edid[19] = 4u;
	edid[20] = 0xA5u;
	edid[126] = extCount;
}

void initCtaExt(uint8_t ext[128], const std::vector<uint8_t> &db) {
	std::memset(ext, 0, 128u);
	ext[0] = 0x02u;
	ext[1] = 0x03u;
	ext[2] = static_cast<uint8_t>(4u + db.size());
	ext[3] = 0x01u;
	if (!db.empty()) std::memcpy(ext + 4u, db.data(), db.size());
	fixChecksum(ext);
}

void appendHdmi14Vsdb(std::vector<uint8_t> &db, uint8_t maxTmdsDiv5Mhz) {
	db.push_back(static_cast<uint8_t>((3u << 5) | 7u));
	db.push_back(0x03u);
	db.push_back(0x0Cu);
	db.push_back(0x00u);
	db.push_back(0x10u);
	db.push_back(0x00u);
	db.push_back(0x00u);
	db.push_back(maxTmdsDiv5Mhz);
}

void appendHfVsdb(std::vector<uint8_t> &db, uint8_t maxTmdsDiv5Mhz, bool scdc,
                  uint8_t frlCode, uint8_t b7Flags = 0u, bool dsc12 = false) {
	const uint8_t len = dsc12 ? 13u : 7u;
	db.push_back(static_cast<uint8_t>((3u << 5) | len));
	db.push_back(0xD8u);
	db.push_back(0x5Du);
	db.push_back(0xC4u);
	db.push_back(0x01u); // body[0] = version 1
	db.push_back(maxTmdsDiv5Mhz); // body[1]
	db.push_back(scdc ? 0x80u : 0x00u); // body[2]
	db.push_back(static_cast<uint8_t>(((frlCode & 0x0Fu) << 4) | (b7Flags & 0x0Fu))); // body[3]
	if (dsc12) {
		db.push_back(0x00u); // body[4]
		db.push_back(0x00u); // body[5]
		db.push_back(0x00u); // body[6]
		db.push_back(0x80u); // body[7] (b11): DSC 1.2a supported
		db.push_back(0x34u); // body[8] (b12): max FRL=3, slices=4
		db.push_back(0x04u); // body[9] (b13): total chunk KB
	}
}

void appendCtaVics(std::vector<uint8_t> &db, const std::vector<uint8_t> &vics) {
	db.push_back(static_cast<uint8_t>((2u << 5) | static_cast<uint8_t>(vics.size())));
	for (uint8_t v : vics) db.push_back(v);
}

void appendY420Cmdb(std::vector<uint8_t> &db, const std::vector<uint8_t> &bitmap) {
	db.push_back(static_cast<uint8_t>((7u << 5) | static_cast<uint8_t>(1u + bitmap.size())));
	db.push_back(0x0Fu);
	for (uint8_t b : bitmap) db.push_back(b);
}

void fillDpPlusSignature(uint8_t regs[rdna4dppp::kRegDumpLen]) {
	std::memset(regs, 0, rdna4dppp::kRegDumpLen);
	static constexpr uint8_t kSig[16] = {
		'D', 'P', '-', 'H', 'D', 'M', 'I', ' ',
		'A', 'D', 'A', 'P', 'T', 'O', 'R', 0x04u,
	};
	std::memcpy(regs, kSig, 16u);
}

struct FakeDualModeBus {
	uint8_t regs[rdna4dppp::kRegDumpLen] {};
	bool ackFull { true };
	bool ackShort16 { false };
	bool writeOk { true };
	uint32_t stickyOenReads { 0u }; // keep bit 0 set on first N post-write reads
	uint32_t readCalls { 0u };
	uint32_t writeCalls { 0u };
	uint8_t lastWriteReg { 0xFFu };
	uint8_t lastWriteVal { 0xFFu };
	uint32_t lastLine { 0xFFFFFFFFu };

	static bool rdCb(void *cookie, uint32_t ddcLine, uint8_t *dst, uint32_t len) {
		auto *s = static_cast<FakeDualModeBus *>(cookie);
		s->lastLine = ddcLine;
		++s->readCalls;
		if (len > rdna4dppp::kRegDumpLen) return false;
		if (len == rdna4dppp::kRegDumpLen) {
			if (!s->ackFull) return false;
		} else if (len == rdna4dppp::kHdmiIdLen) {
			if (!s->ackFull && !s->ackShort16) return false;
		}
		std::memcpy(dst, s->regs, len);
		if (s->writeCalls > 0u && s->stickyOenReads > 0u && len > rdna4dppp::kRegTmdsOen) {
			--s->stickyOenReads;
			dst[rdna4dppp::kRegTmdsOen] |= rdna4dppp::kTmdsOenDisableBit;
		}
		return true;
	}

	static bool wrCb(void *cookie, uint32_t ddcLine, uint8_t regOff, uint8_t val) {
		auto *s = static_cast<FakeDualModeBus *>(cookie);
		s->lastLine = ddcLine;
		++s->writeCalls;
		s->lastWriteReg = regOff;
		s->lastWriteVal = val;
		if (!s->writeOk) return false;
		if (regOff < rdna4dppp::kRegDumpLen) s->regs[regOff] = val;
		return true;
	}

	rdna4dppp::DualModeIo io() {
		rdna4dppp::DualModeIo out {};
		out.cookie = this;
		out.readFromZero = &rdCb;
		out.writeReg = &wrCb;
		return out;
	}
};

void test_signature_and_type_parsing() {
	uint8_t regs[rdna4dppp::kRegDumpLen] {};
	fillDpPlusSignature(regs);
	expect(rdna4dppp::is_hdmi_adaptor_signature(regs), "valid DP-HDMI ADAPTOR\\x04 signature accepted");
	regs[15] = 0x03u;
	expect(!rdna4dppp::is_hdmi_adaptor_signature(regs), "corrupt trailing signature byte rejected");
	expect(!rdna4dppp::is_hdmi_adaptor_signature(nullptr), "null signature rejected");

	// Type-1 HDMI (adapter ID 0x00, even if reg 0x1D has nonzero garbage -> must stay 165 MHz).
	fillDpPlusSignature(regs);
	regs[rdna4dppp::kRegAdapterId] = 0x00u;
	regs[rdna4dppp::kRegMaxTmdsClock] = 0x78u; // ignored on Type-1
	{
		const auto c = rdna4dppp::parse_dp_dual_mode_regs(regs, sizeof(regs), /*isDpFallback=*/true);
		expect(c.detected && c.passiveDpPlus && c.signatureMatched, "Type-1 HDMI detected");
		expect(c.type == rdna4dppp::DpDualModeType::Type1Hdmi, "Type-1 HDMI enum");
		expect(c.maxTmdsClockKhz == 165000u, "Type-1 HDMI strictly capped to 165 MHz");
		expect(!c.forceDvi, "Type-1 HDMI preserves HDMI mode");
		expect(std::strcmp(rdna4dppp::dual_mode_type_name(c.type), "type1-hdmi") == 0, "Type-1 HDMI name");
	}

	// Type-1 DVI (no HDMI signature, DP fallback).
	std::memset(regs, 0, sizeof(regs));
	regs[rdna4dppp::kRegAdapterId] = 0x00u;
	{
		const auto c = rdna4dppp::parse_dp_dual_mode_regs(regs, sizeof(regs), /*isDpFallback=*/true);
		expect(c.detected && c.passiveDpPlus && !c.signatureMatched, "Type-1 DVI detected on DP fallback");
		expect(c.type == rdna4dppp::DpDualModeType::Type1Dvi, "Type-1 DVI enum");
		expect(c.maxTmdsClockKhz == 165000u, "Type-1 DVI capped to 165 MHz");
		expect(c.forceDvi, "Type-1 DVI forces DVI mode");
	}

	// Type-2 HDMI with explicit 300 MHz (0x78 * 2.5 MHz), 340 MHz (0x88), 0x00 default, 0xFF guard, clamping.
	fillDpPlusSignature(regs);
	regs[rdna4dppp::kRegAdapterId] = 0xA0u;
	regs[rdna4dppp::kRegMaxTmdsClock] = 0x78u; // 120 * 2.5 = 300 MHz
	{
		const auto c = rdna4dppp::parse_dp_dual_mode_regs(regs, sizeof(regs), /*isDpFallback=*/true);
		expect(c.type == rdna4dppp::DpDualModeType::Type2Hdmi, "Type-2 HDMI enum");
		expect(c.maxTmdsClockKhz == 300000u, "Type-2 HDMI 0x78 -> 300 MHz");
		expect(!c.forceDvi, "Type-2 HDMI preserves HDMI mode");
	}
	expect(rdna4dppp::decode_type2_max_tmds_khz(0x88u) == 340000u, "Type-2 0x88 -> 340 MHz");
	expect(rdna4dppp::decode_type2_max_tmds_khz(0x00u) == 300000u, "Type-2 0x00 -> 300 MHz default");
	expect(rdna4dppp::decode_type2_max_tmds_khz(0xFFu) == 165000u, "Type-2 0xFF -> 165 MHz unprogrammed guard");
	expect(rdna4dppp::decode_type2_max_tmds_khz(0x20u) == 165000u, "Type-2 low reg clamped to 165 MHz");
	expect(rdna4dppp::decode_type2_max_tmds_khz(0xF8u) == 600000u, "Type-2 high reg clamped to 600 MHz");

	// Type-2 DVI (adapter ID 0xA0, no HDMI signature, DP fallback).
	std::memset(regs, 0, sizeof(regs));
	regs[rdna4dppp::kRegAdapterId] = 0xA0u;
	regs[rdna4dppp::kRegMaxTmdsClock] = 0x78u;
	{
		const auto c = rdna4dppp::parse_dp_dual_mode_regs(regs, sizeof(regs), /*isDpFallback=*/true);
		expect(c.type == rdna4dppp::DpDualModeType::Type2Dvi, "Type-2 DVI enum");
		expect(c.maxTmdsClockKhz == 300000u, "Type-2 DVI honors 0x1D");
		expect(c.forceDvi, "Type-2 DVI forces DVI mode");
	}

	// LSPCON (adapter ID 0xA8 + HDMI signature).
	fillDpPlusSignature(regs);
	regs[rdna4dppp::kRegAdapterId] = 0xA8u;
	regs[rdna4dppp::kRegMaxTmdsClock] = 0xF0u; // 600 MHz
	{
		const auto c = rdna4dppp::parse_dp_dual_mode_regs(regs, sizeof(regs), /*isDpFallback=*/true);
		expect(c.type == rdna4dppp::DpDualModeType::Lspcon, "LSPCON enum");
		expect(c.maxTmdsClockKhz == 600000u, "LSPCON honors 0x1D up to 600 MHz");
		expect(c.passiveDpPlus, "LSPCON on I2C fallback stays TMDS-only (FRL banned)");
	}

	// Native HDMI isolation: random non-DP++ bytes at 0x40 when isDpFallback=false must NOT trigger DP++.
	std::memset(regs, 0x5Au, sizeof(regs));
	{
		const auto c = rdna4dppp::parse_dp_dual_mode_regs(regs, sizeof(regs), /*isDpFallback=*/false);
		expect(!c.detected && !c.passiveDpPlus && c.type == rdna4dppp::DpDualModeType::None,
		       "Native HDMI ignores unrelated I2C device at 0x40");
	}
}

void test_probe_tmds_oen_and_fallbacks() {
	// 1. Type-2 adapter with TMDS_OEN disabled (bit 0 = 1, upper bits = 0x04 preserved).
	{
		FakeDualModeBus bus {};
		fillDpPlusSignature(bus.regs);
		bus.regs[rdna4dppp::kRegAdapterId] = 0xA0u;
		bus.regs[rdna4dppp::kRegMaxTmdsClock] = 0x78u;
		bus.regs[rdna4dppp::kRegTmdsOen] = 0x05u; // bit 0 disabled, bit 2 set
		bus.stickyOenReads = 1u;                  // first verify readback still disabled -> retries
		const auto c = rdna4dppp::probe_dp_dual_mode(bus.io(), 2u, /*isDpFallback=*/true);
		expect(c.type == rdna4dppp::DpDualModeType::Type2Hdmi, "Type-2 OEN probe detected Type2Hdmi");
		expect(c.tmdsOenWasDisabled && c.tmdsOenEnabled, "Type-2 TMDS_OEN cleared & verified after retry");
		expect(bus.writeCalls == 2u, "TMDS_OEN retried until readback bit 0 cleared");
		expect(bus.lastWriteReg == rdna4dppp::kRegTmdsOen && bus.lastWriteVal == 0x04u,
		       "TMDS_OEN RMW preserved upper bits while clearing bit 0");
		expect(bus.lastLine == 2u, "probe routed to requested DDC line");
	}

	// 2. Type-1 dongle that only implements 16 bytes (0x00..0x0F) and NACKs 33-byte reads.
	{
		FakeDualModeBus bus {};
		fillDpPlusSignature(bus.regs);
		bus.ackFull = false;
		bus.ackShort16 = true;
		const auto c = rdna4dppp::probe_dp_dual_mode(bus.io(), 1u, /*isDpFallback=*/true);
		expect(c.detected && c.passiveDpPlus && c.signatureMatched, "16-byte short read fallback detected Type-1 HDMI");
		expect(c.type == rdna4dppp::DpDualModeType::Type1Hdmi, "16-byte short read classified Type1Hdmi");
		expect(c.maxTmdsClockKhz == 165000u, "16-byte short read capped at 165 MHz");
		expect(bus.writeCalls == 0u, "Type-1 never writes TMDS_OEN");
	}

	// 3. Legacy Type-1 dongle where slave 0x40 completely NACKs on DP fallback.
	{
		FakeDualModeBus bus {};
		bus.ackFull = false;
		bus.ackShort16 = false;
		const auto c = rdna4dppp::probe_dp_dual_mode(bus.io(), 0u, /*isDpFallback=*/true);
		expect(c.detected && c.passiveDpPlus && !c.i2cAcked, "legacy DP++ fallback on 0x40 NACK");
		expect(c.type == rdna4dppp::DpDualModeType::UnknownLegacyType1, "legacy fallback enum");
		expect(c.maxTmdsClockKhz == 165000u && !c.forceDvi, "legacy fallback caps 165 MHz and preserves EDID HDMI");
	}

	// 4. Native HDMI monitor where slave 0x40 NACKs (isDpFallback=false) -> completely untouched.
	{
		FakeDualModeBus bus {};
		bus.ackFull = false;
		bus.ackShort16 = false;
		const auto c = rdna4dppp::probe_dp_dual_mode(bus.io(), 3u, /*isDpFallback=*/false);
		expect(!c.detected && !c.passiveDpPlus && c.type == rdna4dppp::DpDualModeType::None &&
		           c.maxTmdsClockKhz == 0u,
		       "native HDMI NACK leaves DP++ inactive");
	}
}

void test_hdmi_caps_and_modeset_policy() {
	// Build a full HDMI 2.1 FRL + DSC + Y420 4K@60Hz / 4K@30Hz / 1080p@60Hz EDID.
	uint8_t edid[256] {};
	initBaseEdid(edid, 1u);
	// DTD0: 3840x2160@60Hz (594 MHz, VIC 97)
	writeDtd(edid + 54u, 59400u, 3840u, 560u, 2160u, 90u, 176u, 88u, 8u, 10u);
	// DTD1: 3840x2160@30Hz (297 MHz, VIC 95)
	writeDtd(edid + 72u, 29700u, 3840u, 560u, 2160u, 90u, 176u, 88u, 8u, 10u);
	// DTD2: 1920x1080@60Hz (148.5 MHz, VIC 16)
	writeDtd(edid + 90u, 14850u, 1920u, 280u, 1080u, 45u, 88u, 44u, 4u, 5u);
	fixChecksum(edid);

	std::vector<uint8_t> db;
	appendCtaVics(db, { 97u, 95u, 16u });
	appendY420Cmdb(db, { 0x01u }); // SVD 0 (VIC 97) also supports YCbCr 4:2:0
	appendHdmi14Vsdb(db, 68u);     // 340 MHz
	appendHfVsdb(db, 120u, /*scdc=*/true, /*frlCode=*/6u, /*b7Flags=*/0x01u, /*dsc12=*/true);
	initCtaExt(edid + 128u, db);

	rdna4hdmiauto::ScdcProbe scdc {};
	scdc.attempted = true;
	scdc.readable = true;
	scdc.sinkVersion = 1u;

	rdna4edidmodes::DetailedTiming m4k60 {};
	m4k60.width = 3840u; m4k60.height = 2160u; m4k60.hBlank = 560u; m4k60.vBlank = 90u;
	m4k60.hSyncOffset = 176u; m4k60.hSyncWidth = 88u; m4k60.vSyncOffset = 8u; m4k60.vSyncWidth = 10u;
	m4k60.pixelClockHz = 594000000ULL; m4k60.hPositive = true; m4k60.vPositive = true;

	rdna4edidmodes::DetailedTiming m4k30 = m4k60;
	m4k30.pixelClockHz = 297000000ULL;

	rdna4edidmodes::DetailedTiming m1080p60 {};
	m1080p60.width = 1920u; m1080p60.height = 1080u; m1080p60.hBlank = 280u; m1080p60.vBlank = 45u;
	m1080p60.hSyncOffset = 88u; m1080p60.hSyncWidth = 44u; m1080p60.vSyncOffset = 4u; m1080p60.vSyncWidth = 5u;
	m1080p60.pixelClockHz = 148500000ULL; m1080p60.hPositive = true; m1080p60.vPositive = true;

	// Case A: Type-1 passive DP++ HDMI adapter (165 MHz cap, FRL & DSC banned).
	{
		rdna4dppp::DpDualModeCaps dm = rdna4dppp::make_legacy_type1_fallback();
		dm.type = rdna4dppp::DpDualModeType::Type1Hdmi;
		dm.signatureMatched = true;
		dm.i2cAcked = true;

		rdna4hdmiauto::HdmiSinkCaps caps {};
		expect(rdna4hdmiauto::parse_hdmi_cta_caps(edid, sizeof(edid), &caps), "parse_hdmi_cta_caps ok (A)");
		rdna4dppp::apply_dp_dual_mode_to_hdmi_caps(&caps, dm);
		expect(caps.passiveDpPlus && caps.maxTmdsClockKhz == 165000u, "Type-1 caps clamped to 165 MHz");
		expect(caps.maxFrlRateCode == 0u && !caps.dsc12Supported, "Type-1 strips FRL and DSC");

		const auto p4k60 = rdna4hdmi::plan_hdmi_mode(
		    m4k60, caps, scdc, 8u, false, /*allowFrl=*/true, 0u, false, 0u, true, /*allowY420=*/true);
		expect(p4k60.status != rdna4hdmi::HdmiPlanStatus::Ok,
		       "Type-1 DP++ rejects 4K60 even with Y420 (297 MHz > 165 MHz) and FRL enabled");

		const auto p4k30 = rdna4hdmi::plan_hdmi_mode(
		    m4k30, caps, scdc, 8u, false, /*allowFrl=*/true, 0u, false, 0u, true, /*allowY420=*/true);
		expect(p4k30.status != rdna4hdmi::HdmiPlanStatus::Ok,
		       "Type-1 DP++ rejects 4K30 RGB (297 MHz > 165 MHz)");

		const auto p1080 = rdna4hdmi::plan_hdmi_mode(
		    m1080p60, caps, scdc, 8u, false, /*allowFrl=*/true, 0u, false, 0u, true, /*allowY420=*/true);
		expect(p1080.status == rdna4hdmi::HdmiPlanStatus::Ok &&
		           p1080.transport == rdna4hdmi::HdmiTransport::HdmiTmds &&
		           p1080.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::Rgb444 &&
		           !p1080.scrambling,
		       "Type-1 DP++ accepts 1080p60 RGB TMDS (148.5 MHz <= 165 MHz)");

		// Fallback ladder must step down past 4K60 & 4K30 and pick 1080p60!
		const auto ladder = rdna4hdmiauto::build_hdmi_fallback_ladder(
		    edid, sizeof(edid), scdc, false, &dm, /*allowY420=*/true);
		expect(ladder.count >= 1u && ladder.modes[0].ok, "Type-1 DP++ ladder produces valid mode");
		expect(ladder.modes[0].timing.width == 1920u && ladder.modes[0].timing.height == 1080u,
		       "Type-1 DP++ ladder selects 1080p60 (<=165 MHz), skipping 4K");

		// Mode table admission limits: Type-1 never advertises FRL or 4K60.
		uint64_t maxPclk = 0ULL, bwBps = 0ULL;
		bool dscCap = true;
		rdna4fbprimary::hdmiFrlTimingLimits(caps, 0u, 0u, /*allowFrl=*/true, /*allowDsc=*/true,
		                                    /*allowDualDsc=*/true, &maxPclk, &bwBps, &dscCap, true);
		expect(!dscCap, "Type-1 DP++ disables DSC in timing limits");
		expect(maxPclk <= 330000000ULL, "Type-1 DP++ maxPclk stays well below 4K60 (594 MHz)");
	}

	// Case B: Type-2 passive DP++ HDMI adapter (300 MHz cap, FRL banned).
	{
		uint8_t regs[rdna4dppp::kRegDumpLen] {};
		fillDpPlusSignature(regs);
		regs[rdna4dppp::kRegAdapterId] = 0xA0u;
		regs[rdna4dppp::kRegMaxTmdsClock] = 0x78u; // 300 MHz
		const auto dm = rdna4dppp::parse_dp_dual_mode_regs(regs, sizeof(regs), true);

		rdna4hdmiauto::HdmiSinkCaps caps {};
		expect(rdna4hdmiauto::parse_hdmi_cta_caps(edid, sizeof(edid), &caps), "parse_hdmi_cta_caps ok (B)");
		rdna4dppp::apply_dp_dual_mode_to_hdmi_caps(&caps, dm);
		expect(caps.passiveDpPlus && caps.maxTmdsClockKhz == 300000u && caps.maxFrlRateCode == 0u,
		       "Type-2 caps clamped to 300 MHz and FRL stripped");

		// 4K60 over Type-2 300 MHz DP++ -> YCbCr 4:2:0 at 297 MHz TMDS (<= 300 MHz, no FRL, no scrambling)!
		const auto p4k60 = rdna4hdmi::plan_hdmi_mode(
		    m4k60, caps, scdc, 8u, false, /*allowFrl=*/true, 0u, false, 0u, true, /*allowY420=*/true);
		expect(p4k60.status == rdna4hdmi::HdmiPlanStatus::Ok &&
		           p4k60.transport == rdna4hdmi::HdmiTransport::HdmiTmds &&
		           p4k60.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420 &&
		           p4k60.tmdsCharRateKhz == 297000u && !p4k60.scrambling,
		       "Type-2 300 MHz DP++ runs 4K60 via 8-bpc YCbCr 4:2:0 (297 MHz TMDS, no FRL)");

		// With Y420 disabled (garnet-hdmi-y420=0), 4K60 is rejected on Type-2 300 MHz, 4K30 RGB passes.
		const auto p4k60NoY420 = rdna4hdmi::plan_hdmi_mode(
		    m4k60, caps, scdc, 8u, false, /*allowFrl=*/true, 0u, false, 0u, true, /*allowY420=*/false);
		expect(p4k60NoY420.status != rdna4hdmi::HdmiPlanStatus::Ok,
		       "Type-2 300 MHz DP++ rejects 4K60 when Y420 is disabled");
		const auto p4k30 = rdna4hdmi::plan_hdmi_mode(
		    m4k30, caps, scdc, 8u, false, /*allowFrl=*/true, 0u, false, 0u, true, /*allowY420=*/false);
		expect(p4k30.status == rdna4hdmi::HdmiPlanStatus::Ok &&
		           p4k30.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::Rgb444 &&
		           p4k30.tmdsCharRateKhz == 297000u,
		       "Type-2 300 MHz DP++ accepts 4K30 RGB TMDS (297 MHz)");

		// Secondary route helper attaches DP++ metadata cleanly.
		rdna4hdmiauto::SecondaryRoute dpRoute {};
		dpRoute.isDp = true; dpRoute.ddcLine = 1u; dpRoute.auxLine = 1u;
		const auto hdmiRoute = rdna4hdmiauto::route_as_passive_dp_plus_hdmi(dpRoute, &dm);
		expect(!hdmiRoute.isDp && hdmiRoute.isPassiveDpPlus &&
		           hdmiRoute.dpDualMode.maxTmdsClockKhz == 300000u,
		       "route_as_passive_dp_plus_hdmi populates isPassiveDpPlus & dpDualMode");
	}

	// Case C: Native HDMI 2.1 port (no DP++ adapter) remains 100% untouched.
	{
		rdna4hdmiauto::HdmiSinkCaps caps {};
		expect(rdna4hdmiauto::parse_hdmi_cta_caps(edid, sizeof(edid), &caps), "parse_hdmi_cta_caps ok (C)");
		expect(!caps.passiveDpPlus && caps.maxFrlRateCode == 6u && caps.dsc12Supported &&
		           caps.maxTmdsClockKhz == 600000u,
		       "Native HDMI 2.1 caps retain full FRL/DSC/600 MHz");
		uint64_t maxPclk = 0ULL, bwBps = 0ULL;
		bool dscCap = false;
		rdna4fbprimary::hdmiFrlTimingLimits(caps, 0u, 0u, /*allowFrl=*/true, /*allowDsc=*/true,
		                                    /*allowDualDsc=*/true, &maxPclk, &bwBps, &dscCap, true);
		expect(dscCap && bwBps > 40000000000ULL, "Native HDMI 2.1 keeps full FRL+DSC timing limits");
	}
}

// Test DC_I2C generic slave reader plan + transaction flow for DP++ slave 0x40 (33 bytes).
struct FakeI2cEngine {
	uint8_t slaveRegs[rdna4dppp::kRegDumpLen] {};
	uint32_t lastAddrW { 0u };
	uint32_t lastAddrR { 0u };
	uint32_t lastOff { 0xFFu };
	uint32_t dataPos { 0u };
	bool nack { false };
	bool swGranted { false };
	std::vector<uint32_t> dataWrites;

	bool refused() const { return false; }

	uint32_t rd(uint32_t seg, uint32_t off) {
		if (seg == 1u && off == RDNA4DR_MICROSECOND_TIME_BASE_DIV) return 100u | (2u << 8);
		if (seg == 2u && off == RDNA4DR_I2C_ARBITRATION) {
			return swGranted ? (1u << RDNA4DR_ARB_RW_STATUS_SHIFT) : 0u;
		}
		if (seg == 2u && off == RDNA4DR_I2C_SW_STATUS) {
			return nack ? RDNA4DR_ST_NACK : RDNA4DR_ST_DONE;
		}
		if (seg == 2u && off == RDNA4DR_I2C_DATA) {
			const uint8_t b = (dataPos < rdna4dppp::kRegDumpLen) ? slaveRegs[dataPos++] : 0xFFu;
			return static_cast<uint32_t>(b) << RDNA4DR_DATA_SHIFT;
		}
		return 0u;
	}

	void wr2(uint32_t off, uint32_t val) {
		if (off == RDNA4DR_I2C_ARBITRATION) {
			if (val & RDNA4DR_ARB_SW_USE_REQ) swGranted = true;
			if (val & RDNA4DR_ARB_SW_DONE_USING) swGranted = false;
		} else if (off == RDNA4DR_I2C_DATA) {
			if ((val & RDNA4DR_DATA_READ) != 0u) {
				dataPos = 0u;
			} else {
				dataWrites.push_back(val);
				if (dataWrites.size() == 1u) lastAddrW = (val >> RDNA4DR_DATA_SHIFT) & 0xFFu;
				if (dataWrites.size() == 2u) lastOff = (val >> RDNA4DR_DATA_SHIFT) & 0xFFu;
				if (dataWrites.size() == 3u) lastAddrR = (val >> RDNA4DR_DATA_SHIFT) & 0xFFu;
			}
		}
	}

	void delay_us(uint32_t) {}
};

void test_dc_i2c_0x40_plan_and_flow() {
	rdna4dr_plan p {};
	expect(rdna4dr_plan_i2c_reg_read_any_line(2u, rdna4dppp::kI2cSlaveAddr7, 0x00u,
	                                          rdna4dppp::kRegDumpLen, &p) == 0u,
	       "rdna4dr_plan_i2c_reg_read_any_line succeeds for slave 0x40 len 33");
	expect(p.ntxn == 2u, "DP++ read plan uses 2 transactions (write offset + read data)");
	expect(p.t[0].addr8 == 0x80u && p.t[0].wlen == 1u && p.t[0].wdata == 0x00u,
	       "DP++ txn 0 writes offset 0x00 to wire addr 0x80");
	expect(p.t[1].addr8 == 0x81u && p.t[1].is_read == 1u && p.t[1].rlen == 33u && p.t[1].stop == 1u,
	       "DP++ txn 1 reads 33 bytes from wire addr 0x81 with STOP");

	// Reject out-of-range arguments cleanly.
	expect(rdna4dr_plan_i2c_reg_read_any_line(99u, 0x40u, 0u, 33u, &p) == RDNA4DR_BAD_ARG,
	       "invalid DDC line rejected");
	expect(rdna4dr_plan_i2c_reg_read_any_line(0u, 0x80u, 0u, 33u, &p) == RDNA4DR_BAD_ARG,
	       "8-bit slave addr > 0x7F rejected");
	expect(rdna4dr_plan_i2c_reg_read_any_line(0u, 0x40u, 0u, 0u, &p) == RDNA4DR_BAD_ARG,
	       "zero length rejected");

	FakeI2cEngine eng {};
	fillDpPlusSignature(eng.slaveRegs);
	eng.slaveRegs[rdna4dppp::kRegAdapterId] = 0xA0u;
	eng.slaveRegs[rdna4dppp::kRegMaxTmdsClock] = 0x78u;
	eng.slaveRegs[rdna4dppp::kRegTmdsOen] = 0x00u;

	const rdna4dr::DdcResult r = rdna4dr::i2c_reg_read_any_line(
	    eng, 2u, rdna4dppp::kI2cSlaveAddr7, 0x00u, rdna4dppp::kRegDumpLen);
	expect(r.status == RDNA4DR_OK && r.granted && r.released && !eng.swGranted,
	       "i2c_reg_read_any_line succeeded and released DC_I2C arbitration");
	expect(eng.lastAddrW == 0x80u && eng.lastOff == 0x00u && eng.lastAddrR == 0x81u,
	       "DC_I2C FIFO transmitted 0x80, 0x00, 0x81");
	expect(eng.dataPos == rdna4dppp::kRegDumpLen, "DC_I2C read all 33 DP++ bytes");

	const auto dm = rdna4dppp::parse_dp_dual_mode_regs(r.data, rdna4dppp::kRegDumpLen, true);
	expect(dm.type == rdna4dppp::DpDualModeType::Type2Hdmi && dm.maxTmdsClockKhz == 300000u,
	       "end-to-end DC_I2C 0x40 read parses Type-2 HDMI 300 MHz");
}

} // namespace

int main() {
	test_signature_and_type_parsing();
	test_probe_tmds_oen_and_fallbacks();
	test_hdmi_caps_and_modeset_policy();
	test_dc_i2c_0x40_plan_and_flow();

	std::printf("dcn_dp_dual_mode_test: %d checks, %d failed\n", gChecks, gFailed);
	return gFailed == 0 ? 0 : 1;
}
