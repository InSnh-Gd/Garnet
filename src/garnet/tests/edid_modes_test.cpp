// edid_modes_test.cpp — Host tests for EDID 1.4 / CTA-861 / DisplayID mode extraction.
#include <cstdint>
#include <cstring>
#include <cstdio>

#include "dcn/edid_modes_pure.h"

namespace {

int gRun = 0;
int gFail = 0;

void expect(bool cond, const char *what) {
	++gRun;
	if (!cond) {
		++gFail;
		std::printf("FAIL: %s\n", what);
	}
}

void expect_u(const char *what, uint64_t got, uint64_t want) {
	++gRun;
	if (got != want) {
		++gFail;
		std::printf("FAIL: %s (got=%llu want=%llu)\n", what,
		            static_cast<unsigned long long>(got),
		            static_cast<unsigned long long>(want));
	}
}

void fix_checksum(uint8_t blk[128]) {
	uint32_t sum = 0u;
	for (size_t i = 0u; i < 127u; ++i) sum += blk[i];
	blk[127] = static_cast<uint8_t>(0u - sum);
}

void write_dtd(uint8_t *dtd, uint32_t pixClockKhz, uint32_t hActive, uint32_t hBlank,
               uint32_t hSyncOff, uint32_t hSyncW, uint32_t vActive, uint32_t vBlank,
               uint32_t vSyncOff, uint32_t vSyncW, bool hPos, bool vPos) {
	const uint16_t clk10 = static_cast<uint16_t>(pixClockKhz / 10u);
	dtd[0] = static_cast<uint8_t>(clk10 & 0xffu);
	dtd[1] = static_cast<uint8_t>((clk10 >> 8) & 0xffu);
	dtd[2] = static_cast<uint8_t>(hActive & 0xffu);
	dtd[3] = static_cast<uint8_t>(hBlank & 0xffu);
	dtd[4] = static_cast<uint8_t>(((hActive >> 8) << 4) | ((hBlank >> 8) & 0xfu));
	dtd[5] = static_cast<uint8_t>(vActive & 0xffu);
	dtd[6] = static_cast<uint8_t>(vBlank & 0xffu);
	dtd[7] = static_cast<uint8_t>(((vActive >> 8) << 4) | ((vBlank >> 8) & 0xfu));
	dtd[8] = static_cast<uint8_t>(hSyncOff & 0xffu);
	dtd[9] = static_cast<uint8_t>(hSyncW & 0xffu);
	dtd[10] = static_cast<uint8_t>(((vSyncOff & 0xfu) << 4) | (vSyncW & 0xfu));
	dtd[11] = static_cast<uint8_t>((((hSyncOff >> 8) & 0x3u) << 6) |
	                               (((hSyncW >> 8) & 0x3u) << 4) |
	                               (((vSyncOff >> 4) & 0x3u) << 2) |
	                               ((vSyncW >> 4) & 0x3u));
	dtd[17] = static_cast<uint8_t>(0x18u | (vPos ? 0x04u : 0u) | (hPos ? 0x02u : 0u));
}

void make_base_edid(uint8_t edid[256], uint8_t extCount) {
	std::memset(edid, 0, 256);
	static constexpr uint8_t kHdr[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
	std::memcpy(edid, kHdr, 8);
	edid[18] = 1;
	edid[19] = 4;
	// DTD #0: 2560x1440@60 (241.5 MHz, 2720x1481)
	write_dtd(edid + 54, 241500u, 2560u, 160u, 48u, 32u, 1440u, 41u, 3u, 5u, true, false);
	// DTD #1: 1920x1080@60 (148.5 MHz, 2200x1125)
	write_dtd(edid + 72, 148500u, 1920u, 280u, 88u, 44u, 1080u, 45u, 4u, 5u, true, true);
	edid[126] = extCount;
	fix_checksum(edid);
}

bool contains_mode(const rdna4edidmodes::ModeList &list, uint32_t w, uint32_t h) {
	for (size_t i = 0u; i < list.count; ++i) {
		if (list.modes[i].timing.width == w && list.modes[i].timing.height == h) return true;
	}
	return false;
}

}  // namespace

int main() {
	// Null / short / corrupt EDID falls back cleanly to console geometry.
	{
		rdna4edidmodes::ModeList list {};
		const size_t n = rdna4edidmodes::build(nullptr, 0u, 2560u, 1440u, 10240u, list);
		expect_u("null EDID yields single console fallback mode", n, 1u);
		expect_u("fallback mode width", list.modes[0].timing.width, 2560u);
		expect_u("fallback mode height", list.modes[0].timing.height, 1440u);
		expect_u("fallback refresh1616 == 60Hz", list.modes[0].timing.refresh1616(), 60u << 16);
	}

	// Corrupt checksum fails baseBlockValid and triggers console fallback.
	{
		uint8_t bad[256] {};
		make_base_edid(bad, 0u);
		bad[127] ^= 0x01u;
		expect(!rdna4edidmodes::baseBlockValid(bad), "bad checksum rejected");
		rdna4edidmodes::ModeList list {};
		const size_t n = rdna4edidmodes::build(bad, 128u, 1920u, 1080u, 7680u, list);
		expect_u("bad checksum falls back to console mode", n, 1u);
		expect_u("bad checksum fallback width", list.modes[0].timing.width, 1920u);
	}

	// Base EDID 1.4 DTDs + CTA-861 DTD extraction + console bounds enforcement.
	{
		uint8_t edid[256] {};
		make_base_edid(edid, 1u);
		edid[128] = 0x02u;
		edid[129] = 0x03u;
		edid[130] = 4u;  // DTD start
		// CTA DTD #0: 1280x720@60 (fits inside 2560x1440 console)
		write_dtd(edid + 132, 74250u, 1280u, 370u, 110u, 40u, 720u, 30u, 5u, 5u, true, true);
		// CTA DTD #1: 3840x2160@60 (exceeds 2560x1440 console -> filtered out)
		write_dtd(edid + 150, 533250u, 3840u, 160u, 48u, 32u, 2160u, 62u, 3u, 5u, true, false);
		fix_checksum(edid + 128);

		rdna4edidmodes::ModeList list {};
		const size_t n = rdna4edidmodes::build(edid, 256u, 2560u, 1440u, 10240u, list);
		expect_u("EDID + CTA yields 3 bounded DTD modes", n, 3u);
		expect(contains_mode(list, 2560u, 1440u), "contains 2560x1440 preferred DTD");
		expect(contains_mode(list, 1920u, 1080u), "contains 1920x1080 base DTD #1");
		expect(contains_mode(list, 1280u, 720u), "contains 1280x720 CTA DTD");
		expect(!contains_mode(list, 3840u, 2160u), "3840x2160 exceeding console bounds filtered out");
		expect(list.modes[0].timing.preferred, "first DTD marked preferred");
		expect_u("2560x1440 hActive", list.modes[0].timing.width, 2560u);
		expect_u("2560x1440 hBlank", list.modes[0].timing.hBlank, 160u);
		expect(list.modes[0].timing.hPositive && !list.modes[0].timing.vPositive,
		       "2560x1440 sync polarities preserved");
	}

	// DisplayID 1.2/1.3 extension block Type I detailed timing (1440x900@60).
	{
		uint8_t edid[256] {};
		make_base_edid(edid, 1u);
		uint8_t *did = edid + 128;
		did[0] = 0x70u;  // DisplayID extension tag
		did[1] = 0x12u;  // version 1.2
		did[2] = 23u;    // payload bytes (end = 5 + 23 = 28)
		did[3] = 0x00u;  // display product type
		did[4] = 0x00u;  // extension count
		// Data block: Type I timing (tag=0x03, rev=0, len=20)
		did[5] = 0x03u;
		did[6] = 0x00u;
		did[7] = 20u;
		uint8_t *t = did + 8;
		const uint32_t clkMinus1 = 10649u;  // 106.50 MHz
		t[0] = static_cast<uint8_t>(clkMinus1 & 0xffu);
		t[1] = static_cast<uint8_t>((clkMinus1 >> 8) & 0xffu);
		t[2] = static_cast<uint8_t>((clkMinus1 >> 16) & 0xffu);
		t[3] = 0x80u;  // preferred
		auto put16m1 = [](uint8_t *p, uint16_t v) {
			const uint16_t m = static_cast<uint16_t>(v - 1u);
			p[0] = static_cast<uint8_t>(m & 0xffu);
			p[1] = static_cast<uint8_t>(m >> 8);
		};
		put16m1(t + 4, 1440u);   // hActive
		put16m1(t + 6, 464u);    // hBlank
		put16m1(t + 8, 80u);     // hSyncOffset (+hPol in bit 15)
		t[9] |= 0x80u;
		put16m1(t + 10, 152u);   // hSyncWidth
		put16m1(t + 12, 900u);   // vActive
		put16m1(t + 14, 34u);    // vBlank
		put16m1(t + 16, 3u);     // vSyncOffset
		put16m1(t + 18, 6u);     // vSyncWidth
		// Inner DisplayID checksum at did[28] covering did[1..27] (so sum(did[1..28]) == 0 mod 256)
		uint32_t inner = 0u;
		for (size_t i = 1u; i < 28u; ++i) inner += did[i];
		did[28] = static_cast<uint8_t>(0u - inner);
		fix_checksum(did);

		rdna4edidmodes::ModeList list {};
		(void)rdna4edidmodes::build(edid, 256u, 2560u, 1440u, 10240u, list);
		expect(contains_mode(list, 1440u, 900u), "DisplayID Type I detailed timing extracted");
	}

	// DisplayID 2.0 extension block with Type VII rev 2 (3840x2160@160Hz, 1408 MHz high-refresh profile) + zero padding.
	{
		uint8_t did[128] {};
		did[0] = 0x70u; // DisplayID extension tag
		did[1] = 0x20u; // version 2.0
		did[2] = 0x79u; // 121 payload bytes (end = 126, zero-padded to end!)
		did[3] = 0x05u;
		did[4] = 0x00u;
		// Type VII timing (tag=0x22, rev=0x02, len=20) — 3840x2160@160Hz, 1408 MHz CVT-RB2 descriptor
		static constexpr uint8_t kType7[23] = {
			0x22u, 0x02u, 0x14u,
			0xffu, 0x7bu, 0x15u, 0x04u,
			0xffu, 0x0eu, 0x9fu, 0x00u,
			0x2fu, 0x80u, 0x1fu, 0x00u,
			0x6fu, 0x08u, 0x27u, 0x00u,
			0x02u, 0x00u, 0x04u, 0x00u,
		};
		memcpy(did + 5, kType7, sizeof(kType7));
		uint32_t inner = 0u;
		for (size_t i = 1u; i < 126u; ++i) inner += did[i];
		did[126] = static_cast<uint8_t>(0u - inner);
		fix_checksum(did);

		rdna4edidmodes::DetailedTiming out[4] {};
		const size_t n = rdna4edidmodes::parseDisplayIdBlock(did, out, 4u);
		expect_u("DisplayID 2.0 zero-padded block extracts 1 timing", n, 1u);
		expect_u("DisplayID 2.0 4K width", out[0].width, 3840u);
		expect_u("DisplayID 2.0 4K height", out[0].height, 2160u);
		expect_u("DisplayID 2.0 4K@160Hz exact mHz", out[0].refreshMilliHz(), 160000u);
		expect(out[0].pixelClockHz == 1408000000ULL, "DisplayID 2.0 1408 MHz pixel clock");
	}

	// Exhaustive 256-value EDID byte 20 color bit depth decode + malformed fallbacks.
	{
		expect_u("edidMaxBpc null -> 8", rdna4edidmodes::edidMaxBpc(nullptr, 0u), 8u);
		uint8_t base[128] {};
		base[0] = 0x00u;
		for (size_t i = 1u; i <= 6u; ++i) base[i] = 0xffu;
		base[7] = 0x00u;
		base[20] = 0x80u | (3u << 4);
		expect_u("edidMaxBpc short buffer -> 8", rdna4edidmodes::edidMaxBpc(base, 127u), 8u);
		base[127] = 0x55u; // bad checksum
		expect_u("edidMaxBpc bad checksum -> 8", rdna4edidmodes::edidMaxBpc(base, 128u), 8u);

		static constexpr uint8_t kExpectedDigital[8] = { 8u, 6u, 8u, 10u, 12u, 14u, 16u, 8u };
		for (uint32_t v = 0u; v < 256u; ++v) {
			base[20] = static_cast<uint8_t>(v);
			fix_checksum(base);
			const uint8_t want = ((v & 0x80u) == 0u) ? 8u : kExpectedDigital[(v >> 4) & 7u];
			const uint8_t got = rdna4edidmodes::edidMaxBpc(base, 128u);
			expect(got == want, "edidMaxBpc matches EDID 1.4 byte 20 spec for every byte value");
		}
	}

	// CTA-861 extended data blocks 0x05 (Colorimetry) and 0x06 (HDR Static Metadata).
	{
		rdna4edidmodes::CtaColorCaps caps {};
		rdna4edidmodes::parseCtaColorCaps(nullptr, 0u, &caps);
		expect(!caps.bt2020rgb && caps.eotfMask == 0u && caps.smdMask == 0u, "null EDID yields zero CTA color caps");

		uint8_t edid[256] {};
		edid[0] = 0x00u;
		for (size_t i = 1u; i <= 6u; ++i) edid[i] = 0xffu;
		edid[7] = 0x00u;
		edid[126] = 1u;
		fix_checksum(edid);

		// 1-block EDID only -> zero caps.
		rdna4edidmodes::parseCtaColorCaps(edid, 128u, &caps);
		expect(!caps.bt2020rgb && caps.eotfMask == 0u, "base-only EDID yields zero CTA color caps");

		// Valid CTA block with 0x05 (BT2020_RGB + BT2020_YCC = 0xc0) and 6-byte 0x06 (PQ + Type1 + lum).
		uint8_t *cta = edid + 128u;
		cta[0] = 0x02u;
		cta[1] = 0x03u;
		size_t p = 4u;
		// Colorimetry DB: tag=7, len=3, ext=0x05, flags=0xc0 (BT2020RGB|BT2020YCC), md=0x00
		cta[p++] = 0xe3u; cta[p++] = 0x05u; cta[p++] = 0xc0u; cta[p++] = 0x00u;
		// HDR Static Metadata DB: tag=7, len=6, ext=0x06, eotf=0x05 (SDR|PQ), smd=0x01, lum=0x60/0x60/0x04
		cta[p++] = 0xe6u; cta[p++] = 0x06u; cta[p++] = 0x05u; cta[p++] = 0x01u;
		cta[p++] = 0x60u; cta[p++] = 0x60u; cta[p++] = 0x04u;
		cta[2] = static_cast<uint8_t>(p);
		fix_checksum(cta);

		rdna4edidmodes::parseCtaColorCaps(edid, sizeof(edid), &caps);
		expect(caps.bt2020rgb, "CTA 0x05 byte2 bit7 sets bt2020rgb");
		expect_u("CTA 0x06 eotfMask", caps.eotfMask, 0x05u);
		expect_u("CTA 0x06 smdMask", caps.smdMask, 0x01u);
		expect_u("CTA 0x06 maxLum", caps.maxLum, 0x60u);
		expect_u("CTA 0x06 maxFall", caps.maxFall, 0x60u);
		expect_u("CTA 0x06 minLum", caps.minLum, 0x04u);

		// Bad CTA checksum must be rejected fail-closed.
		cta[127] ^= 0x01u;
		rdna4edidmodes::parseCtaColorCaps(edid, sizeof(edid), &caps);
		expect(!caps.bt2020rgb && caps.eotfMask == 0u && caps.smdMask == 0u, "bad CTA checksum yields zero caps");

		// BT2020_YCC only (0x40) without BT2020_RGB + minimal 3-byte HDR DB (no optional lum bytes).
		memset(cta, 0, 128u);
		cta[0] = 0x02u;
		cta[1] = 0x03u;
		p = 4u;
		cta[p++] = 0xe3u; cta[p++] = 0x05u; cta[p++] = 0x40u; cta[p++] = 0x00u;
		cta[p++] = 0xe3u; cta[p++] = 0x06u; cta[p++] = 0x04u; cta[p++] = 0x01u;
		cta[2] = static_cast<uint8_t>(p);
		fix_checksum(cta);
		rdna4edidmodes::parseCtaColorCaps(edid, sizeof(edid), &caps);
		expect(!caps.bt2020rgb, "BT2020_YCC without BT2020_RGB keeps bt2020rgb false");
		expect_u("minimal 3B CTA 0x06 eotfMask", caps.eotfMask, 0x04u);
		expect_u("minimal 3B CTA 0x06 smdMask", caps.smdMask, 0x01u);
		expect_u("minimal 3B CTA 0x06 optional lum stay 0", caps.maxLum | caps.maxFall | caps.minLum, 0u);

		// Truncated data block (declares len overflowing dtdStart) stops cleanly without OOB read.
		cta[2] = 7u; // cuts mid-block
		fix_checksum(cta);
		rdna4edidmodes::parseCtaColorCaps(edid, sizeof(edid), &caps);
		expect(!caps.bt2020rgb && caps.eotfMask == 0u, "truncated CTA block fails closed safely");
	}

	// K-P1-8: Malformed EDID DTDs with zero sync width or sync overflowing blanking are rejected.
	{
		uint8_t dtd[18] {};
		rdna4edidmodes::DetailedTiming out {};

		// Zero hSyncW rejected
		write_dtd(dtd, 148500u, 1920u, 280u, 88u, 0u, 1080u, 45u, 4u, 5u, true, true);
		expect(!rdna4edidmodes::parseDtd(dtd, true, out), "K-P1-8: DTD with hSyncW==0 rejected");

		// Zero vSyncW rejected
		write_dtd(dtd, 148500u, 1920u, 280u, 88u, 44u, 1080u, 45u, 4u, 0u, true, true);
		expect(!rdna4edidmodes::parseDtd(dtd, true, out), "K-P1-8: DTD with vSyncW==0 rejected");

		// hSyncOff + hSyncW > hBlank rejected
		write_dtd(dtd, 148500u, 1920u, 280u, 250u, 44u, 1080u, 45u, 4u, 5u, true, true);
		expect(!rdna4edidmodes::parseDtd(dtd, true, out), "K-P1-8: DTD with hSyncOff+hSyncW > hBlank rejected");

		// vSyncOff + vSyncW > vBlank rejected
		write_dtd(dtd, 148500u, 1920u, 280u, 88u, 44u, 1080u, 45u, 42u, 5u, true, true);
		expect(!rdna4edidmodes::parseDtd(dtd, true, out), "K-P1-8: DTD with vSyncOff+vSyncW > vBlank rejected");

		// Exact boundary hSyncOff + hSyncW == hBlank && vSyncOff + vSyncW == vBlank accepted
		write_dtd(dtd, 148500u, 1920u, 280u, 236u, 44u, 1080u, 45u, 40u, 5u, true, true);
		expect(rdna4edidmodes::parseDtd(dtd, true, out), "K-P1-8: DTD at exact sync==blank boundary accepted");
	}

	// K-P1-5: Uncapped build() keeps 4K and ultrawide modes even when boot console is 1024x768.
	{
		uint8_t edid[256] {};
		make_base_edid(edid, 1u);
		edid[128] = 0x02u; edid[129] = 0x03u; edid[130] = 4u;
		write_dtd(edid + 132, 533250u, 3840u, 160u, 48u, 32u, 2160u, 62u, 3u, 5u, true, false);
		write_dtd(edid + 150, 319750u, 3440u, 160u, 48u, 32u, 1440u, 41u, 3u, 10u, true, false);
		fix_checksum(edid + 128);

		rdna4edidmodes::ModeList uncapped {};
		(void)rdna4edidmodes::build(edid, 256u, 1024u, 768u, 4096u, uncapped,
		                            rdna4edidmodes::MaxPixelClockHz, false, false, /*capToFramebuffer=*/false);
		expect(contains_mode(uncapped, 3840u, 2160u) && contains_mode(uncapped, 3440u, 1440u) &&
		       contains_mode(uncapped, 2560u, 1440u),
		       "K-P1-5: capToFramebuffer=false retains 4K, 3440x1440, and 2560x1440 on 1024x768 console");
	}

	// DisplayID 1.2/1.3 Type I rev=1 timing acceptance (and rev=2 rejection).
	{
		uint8_t did[128] {};
		did[0] = 0x70u; // DisplayID extension tag
		did[1] = 0x13u; // version 1.3
		did[2] = 23u;   // payload bytes
		did[3] = 0x00u;
		did[4] = 0x00u;
		did[5] = 0x03u; // Type I timing
		did[6] = 0x01u; // rev=1 (same 20-byte layout as rev=0)
		did[7] = 20u;
		uint8_t *t = did + 8;
		// 3840x2160@144Hz CVT-RB2: hTotal=3920, vTotal=2254, pclk=1272.30 MHz (127230 * 10 kHz)
		const uint32_t clkMinus1 = 127230u - 1u;
		t[0] = static_cast<uint8_t>(clkMinus1 & 0xffu);
		t[1] = static_cast<uint8_t>((clkMinus1 >> 8) & 0xffu);
		t[2] = static_cast<uint8_t>((clkMinus1 >> 16) & 0xffu);
		t[3] = 0x80u;
		auto put16m1 = [](uint8_t *p, uint16_t v) {
			const uint16_t m = static_cast<uint16_t>(v - 1u);
			p[0] = static_cast<uint8_t>(m & 0xffu);
			p[1] = static_cast<uint8_t>(m >> 8);
		};
		put16m1(t + 4, 3840u);
		put16m1(t + 6, 80u);
		put16m1(t + 8, 8u);
		t[9] |= 0x80u;
		put16m1(t + 10, 32u);
		put16m1(t + 12, 2160u);
		put16m1(t + 14, 94u);
		put16m1(t + 16, 3u);
		put16m1(t + 18, 8u);
		uint32_t inner = 0u;
		for (size_t i = 1u; i < 28u; ++i) inner += did[i];
		did[28] = static_cast<uint8_t>(0u - inner);
		fix_checksum(did);

		rdna4edidmodes::DetailedTiming out[4] {};
		const size_t n = rdna4edidmodes::parseDisplayIdBlock(did, out, 4u);
		expect_u("DisplayID 1.3 Type I rev=1 extracts 1 timing", n, 1u);
		expect_u("DisplayID 1.3 Type I rev=1 width", out[0].width, 3840u);
		expect_u("DisplayID 1.3 Type I rev=1 height", out[0].height, 2160u);
		expect(out[0].refreshMilliHz() >= 143500u && out[0].refreshMilliHz() <= 144500u,
		       "DisplayID 1.3 Type I rev=1 ~144 Hz timing preserved");

		// rev=2 remains rejected on DisplayID 1.x.
		did[6] = 0x02u;
		inner = 0u;
		for (size_t i = 1u; i < 28u; ++i) inner += did[i];
		did[28] = static_cast<uint8_t>(0u - inner);
		fix_checksum(did);
		expect_u("DisplayID 1.3 Type I rev=2 rejected", rdna4edidmodes::parseDisplayIdBlock(did, out, 4u), 0u);
	}

	// EDID 0xFD Range Limits: 0xFF/0xFF without H-rate offset bits must not cap high-refresh modes at 255 kHz.
	{
		uint8_t edid[128] {};
		static constexpr uint8_t kHdr[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
		std::memcpy(edid, kHdr, 8);
		edid[18] = 1;
		edid[19] = 4;
		write_dtd(edid + 54, 533250u, 3840u, 160u, 48u, 32u, 2160u, 62u, 3u, 5u, true, false);
		// Descriptor #1: 0xFD Range Limits, 48..160 Hz, saturated H-rate 0xFF/0xFF with d[4]=0x00
		uint8_t *fd = edid + 72;
		fd[3] = 0xFDu;
		fd[4] = 0x00u;
		fd[5] = 48u;
		fd[6] = 160u;
		fd[7] = 0xFFu;
		fd[8] = 0xFFu;
		fd[9] = 160u; // 1600 MHz
		fix_checksum(edid);

		rdna4edidmodes::DetailedTiming dtds[4] {};
		rdna4edidmodes::Limits lim {};
		(void)rdna4edidmodes::parseBaseBlock(edid, dtds, 4u, &lim);
		expect(lim.valid, "0xFD range limits valid when H-rate saturated");
		expect_u("0xFD saturated minHHz unconstrained (0)", lim.minHHz, 0u);
		expect_u("0xFD saturated maxHHz unconstrained (0)", lim.maxHHz, 0u);
		expect_u("0xFD saturated preserves maxRefreshMilliHz", lim.maxRefreshMilliHz, 160000u);

		// Synthesized refresh steps above 100 Hz (e.g. 120/144 Hz at 3840x2160) are retained.
		rdna4edidmodes::ModeList list {};
		(void)rdna4edidmodes::build(edid, sizeof(edid), 3840u, 2160u, 3840u * 4u, list,
		                            1600000000ULL, /*sameSizeOnly=*/true, /*synthesizeRefreshSteps=*/true);
		bool has120 = false, has144 = false;
		for (size_t i = 0u; i < list.count; ++i) {
			const uint32_t mhz = list.modes[i].timing.refreshMilliHz();
			if (mhz >= 119500u && mhz <= 120500u) has120 = true;
			if (mhz >= 143500u && mhz <= 144500u) has144 = true;
		}
		expect(has120 && has144, "0xFD 0xFF/0xFF saturation does not cap synthesized high-refresh modes at 100 Hz");

		// Explicit H-rate offset bit (d[4] & 0x0c != 0) or non-0xFF bounds are still honored.
		fd[4] = 0x0Cu; // +255 kHz offset on both minH and maxH
		fd[7] = 0xFFu;
		fd[8] = 0xFFu;
		fix_checksum(edid);
		(void)rdna4edidmodes::parseBaseBlock(edid, dtds, 4u, &lim);
		expect_u("0xFD with H-rate offset bits keeps 510 kHz maxHHz", lim.maxHHz, 510000u);

		fd[4] = 0x00u;
		fd[7] = 30u;
		fd[8] = 200u;
		fix_checksum(edid);
		(void)rdna4edidmodes::parseBaseBlock(edid, dtds, 4u, &lim);
		expect_u("0xFD normal minHHz preserved", lim.minHHz, 30000u);
		expect_u("0xFD normal maxHHz preserved", lim.maxHHz, 200000u);
	}

	std::printf("edid_modes_test: %d checks, %d failed\n", gRun, gFail);
	return gFail ? 1 : 0;
}
