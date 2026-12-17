// Golden oracle tests for VESA DSC 1.2a (bpc {8,10,12} x bpp {8,10,12,15}) RC & 128 B PPS,
// DP 1.4 VSC SDP rev5, HDR Static Metadata SDP, and ordered DCN 4.01 HDR10 enter/exit/rollback.

#include "dcn/dcn41_modeset.h"
#include "dcn41_allow_ranges.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unordered_map>
#include <vector>

namespace {

// ---- Independent reference oracle of Linux drm_dsc_helper.c (SPDX-License-Identifier: MIT) ----
struct RefRange {
	uint8_t minQp;
	uint8_t maxQp;
	int8_t bpgOff;
};

struct RefRcRow {
	uint16_t bppX16;
	uint8_t bpc;
	uint16_t initXmitDelay;
	uint8_t firstLineBpg;
	uint16_t initOffset;
	uint8_t flatMin;
	uint8_t flatMax;
	uint8_t qLim0;
	uint8_t qLim1;
	RefRange r[15];
};

// Direct transcription of Linux drm_dsc_helper.c rc_parameters_1_2_444 for {8,10,12} bpc x {8,10,12,15} bpp.
constexpr RefRcRow kRefRc12_444[] = {
	{ 128u, 8u, 512u, 12u, 6144u, 3u, 12u, 11u, 11u, {
		{0,4,2},{0,4,0},{1,5,0},{1,6,-2},{3,7,-4},{3,7,-6},{3,7,-8},{3,8,-8},
		{3,9,-8},{3,10,-10},{5,10,-10},{5,11,-12},{5,11,-12},{9,12,-12},{12,13,-12}
	}},
	{ 128u, 10u, 512u, 12u, 6144u, 7u, 16u, 15u, 15u, {
		{0,8,2},{4,8,0},{5,9,0},{5,10,-2},{7,11,-4},{7,11,-6},{7,11,-8},{7,12,-8},
		{7,13,-8},{7,14,-10},{9,14,-10},{9,15,-12},{9,15,-12},{13,16,-12},{16,17,-12}
	}},
	{ 128u, 12u, 512u, 12u, 6144u, 11u, 20u, 19u, 19u, {
		{0,12,2},{4,12,0},{9,13,0},{9,14,-2},{11,15,-4},{11,15,-6},{11,15,-8},{11,16,-8},
		{11,17,-8},{11,18,-10},{13,18,-10},{13,19,-12},{13,19,-12},{17,20,-12},{20,21,-12}
	}},
	{ 160u, 8u, 410u, 15u, 5632u, 3u, 12u, 11u, 11u, {
		{0,3,2},{0,4,0},{1,5,0},{2,6,-2},{3,7,-4},{3,7,-6},{3,7,-8},{3,8,-8},
		{3,9,-8},{3,9,-10},{5,10,-10},{5,10,-10},{5,11,-12},{7,11,-12},{11,12,-12}
	}},
	{ 160u, 10u, 410u, 15u, 5632u, 7u, 16u, 15u, 15u, {
		{0,7,2},{4,8,0},{5,9,0},{6,10,-2},{7,11,-4},{7,11,-6},{7,11,-8},{7,12,-8},
		{7,13,-8},{7,13,-10},{9,14,-10},{9,14,-10},{9,15,-12},{11,15,-12},{15,16,-12}
	}},
	{ 160u, 12u, 410u, 15u, 5632u, 11u, 20u, 19u, 19u, {
		{0,11,2},{4,12,0},{9,13,0},{10,14,-2},{11,15,-4},{11,15,-6},{11,15,-8},{11,16,-8},
		{11,17,-8},{11,17,-10},{13,18,-10},{13,18,-10},{13,19,-12},{15,19,-12},{19,20,-12}
	}},
	{ 192u, 8u, 341u, 15u, 2048u, 3u, 12u, 11u, 11u, {
		{0,2,2},{0,4,0},{1,5,0},{1,6,-2},{3,7,-4},{3,7,-6},{3,7,-8},{3,8,-8},
		{3,8,-8},{3,9,-10},{5,9,-10},{5,9,-12},{5,9,-12},{7,10,-12},{10,11,-12}
	}},
	{ 192u, 10u, 341u, 15u, 2048u, 7u, 16u, 15u, 15u, {
		{0,2,2},{2,5,0},{3,7,0},{4,8,-2},{6,9,-4},{7,10,-6},{7,11,-8},{7,12,-8},
		{7,12,-8},{7,13,-10},{9,13,-10},{9,13,-12},{9,13,-12},{11,14,-12},{14,15,-12}
	}},
	{ 192u, 12u, 341u, 15u, 2048u, 11u, 20u, 19u, 19u, {
		{0,6,2},{4,9,0},{7,11,0},{8,12,-2},{10,13,-4},{11,14,-6},{11,15,-8},{11,16,-8},
		{11,16,-8},{11,17,-10},{13,17,-10},{13,17,-12},{13,17,-12},{15,18,-12},{18,19,-12}
	}},
	{ 240u, 8u, 273u, 15u, 2048u, 3u, 12u, 11u, 11u, {
		{0,0,10},{0,1,8},{0,1,6},{0,2,4},{1,2,2},{1,3,0},{1,3,-2},{2,4,-4},
		{2,5,-6},{3,5,-8},{4,6,-10},{4,7,-10},{5,7,-12},{7,8,-12},{8,9,-12}
	}},
	{ 240u, 10u, 273u, 15u, 2048u, 7u, 16u, 15u, 15u, {
		{0,2,10},{2,5,8},{3,5,6},{4,6,4},{5,6,2},{5,7,0},{5,7,-2},{6,8,-4},
		{6,9,-6},{7,9,-8},{8,10,-10},{8,11,-10},{9,11,-12},{11,12,-12},{12,13,-12}
	}},
	{ 240u, 12u, 273u, 15u, 2048u, 11u, 20u, 19u, 19u, {
		{0,4,10},{2,7,8},{4,9,6},{6,11,4},{9,11,2},{9,11,0},{9,12,-2},{10,12,-4},
		{11,13,-6},{11,13,-8},{12,14,-10},{13,15,-10},{13,15,-12},{15,16,-12},{16,17,-12}
	}},
};

uint64_t divRoundUp(uint64_t n, uint64_t d) { return (n + d - 1ULL) / d; }

void refComputeAndPack(uint32_t picW, uint32_t picH, uint32_t slicesH, uint32_t sliceH,
                       uint32_t sinkLb, uint32_t bpc, uint32_t bppX16, bool blockPred,
                       uint32_t verMinor, uint8_t ppsOut[128], uint32_t *rcBitsOut) {
	const RefRcRow *row = nullptr;
	for (const auto &e : kRefRc12_444) {
		if (e.bpc == bpc && e.bppX16 == bppX16) { row = &e; break; }
	}
	assert(row != nullptr);
	const uint32_t lb = (sinkLb > 13u) ? 13u : sinkLb;
	const uint32_t sliceW = picW / slicesH;
	const uint64_t groupsPerLine = divRoundUp(sliceW, 3u);
	const uint64_t chunkSize = divRoundUp(static_cast<uint64_t>(sliceW) * bppX16, 8u * 16u);
	const uint32_t muxWord = (bpc <= 10u) ? 48u : 64u;
	uint64_t extraMux = 3ULL * (muxWord + (4u * bpc + 4u) - 2u);
	const uint64_t sliceBits = 8ULL * chunkSize * sliceH;
	while (extraMux > 0ULL && ((sliceBits - extraMux) % muxWord) != 0ULL) --extraMux;

	const uint64_t rcModel = 8192ULL;
	uint64_t initScale = (8ULL * rcModel) / (rcModel - row->initOffset);
	if (groupsPerLine < initScale - 8ULL) initScale = groupsPerLine + 8ULL;
	const uint64_t scaleDec = (initScale > 8ULL) ? (groupsPerLine / (initScale - 8ULL)) : 4095ULL;
	const uint64_t finalOff = rcModel - (static_cast<uint64_t>(row->initXmitDelay) * bppX16 + 8ULL) / 16ULL + extraMux;
	assert(finalOff < rcModel);
	const uint64_t finalScale = (rcModel * 8ULL) / (rcModel - finalOff);
	const uint64_t nflBpg = (sliceH > 1u) ? divRoundUp(static_cast<uint64_t>(row->firstLineBpg) << 11, sliceH - 1u) : 0ULL;
	const uint64_t groupsTotal = groupsPerLine * sliceH;
	const uint64_t sliceBpg = divRoundUp((rcModel - row->initOffset + extraMux) << 11, groupsTotal);
	const uint64_t scaleInc = (finalScale > 9ULL)
	                              ? ((finalOff << 11) / ((nflBpg + sliceBpg) * (finalScale - 9ULL)))
	                              : 0ULL;
	const uint64_t rbsMin = (rcModel - row->initOffset) +
	                        divRoundUp(static_cast<uint64_t>(row->initXmitDelay) * bppX16, 16ULL) +
	                        groupsPerLine * row->firstLineBpg;
	const uint64_t hrdDelay = divRoundUp(rbsMin * 16ULL, bppX16);
	const uint64_t rcBits = (hrdDelay * bppX16) / 16ULL;
	const uint64_t initDecDelay = hrdDelay - row->initXmitDelay;
	*rcBitsOut = static_cast<uint32_t>(rcBits);

	memset(ppsOut, 0, 128u);
	auto be16 = [&](size_t o, uint64_t v) {
		ppsOut[o] = static_cast<uint8_t>((v >> 8) & 0xffu);
		ppsOut[o + 1] = static_cast<uint8_t>(v & 0xffu);
	};
	ppsOut[0] = static_cast<uint8_t>((1u << 4) | (verMinor & 0xfu));
	ppsOut[3] = static_cast<uint8_t>(((bpc & 0xfu) << 4) | ((lb == 16u) ? 0u : (lb & 0xfu)));
	ppsOut[4] = static_cast<uint8_t>(((bppX16 >> 8) & 3u) | (1u << 4) | (blockPred ? (1u << 5) : 0u));
	ppsOut[5] = static_cast<uint8_t>(bppX16 & 0xffu);
	be16(6u, picH);
	be16(8u, picW);
	be16(10u, sliceH);
	be16(12u, sliceW);
	be16(14u, chunkSize);
	be16(16u, row->initXmitDelay & 0x3ffu);
	be16(18u, initDecDelay);
	ppsOut[21] = static_cast<uint8_t>(initScale & 0x3fu);
	be16(22u, scaleInc);
	be16(24u, scaleDec & 0xfffu);
	ppsOut[27] = static_cast<uint8_t>(row->firstLineBpg & 0x1fu);
	be16(28u, nflBpg);
	be16(30u, sliceBpg);
	be16(32u, row->initOffset);
	be16(34u, finalOff);
	ppsOut[36] = row->flatMin;
	ppsOut[37] = row->flatMax;
	be16(38u, rcModel);
	ppsOut[40] = 6u;
	ppsOut[41] = row->qLim0;
	ppsOut[42] = row->qLim1;
	ppsOut[43] = 0x33u;
	static constexpr uint8_t kThresh[14] = { 14, 28, 42, 56, 70, 84, 98, 105, 112, 119, 121, 123, 125, 126 };
	memcpy(ppsOut + 44u, kThresh, 14u);
	for (size_t i = 0u; i < 15u; ++i) {
		const uint16_t word = static_cast<uint16_t>((static_cast<uint32_t>(row->r[i].minQp) << 11) |
		                                            (static_cast<uint32_t>(row->r[i].maxQp) << 6) |
		                                            (static_cast<uint32_t>(row->r[i].bpgOff) & 0x3fu));
		be16(58u + i * 2u, word);
	}
}

void testDscOracleMatrix() {
	struct Geom { uint32_t w, h, slicesH; };
	static constexpr Geom kGeoms[] = {
		{ 3840u, 2160u, 4u },
		{ 3840u, 2160u, 2u },
		{ 2560u, 1440u, 2u },
		{ 2560u, 1440u, 1u },
		{ 5120u, 2880u, 4u },
	};
	static constexpr uint32_t kBpcs[3] = { 8u, 10u, 12u };
	static constexpr uint32_t kBpps[4] = { 8u, 10u, 12u, 15u };
	static constexpr uint32_t kLbs[3]  = { 9u, 13u, 16u };

	uint32_t checked = 0u;
	for (const auto &g : kGeoms) {
		const uint32_t sliceH = rdna4modeset::chooseDscSliceHeight(g.h);
		for (uint32_t bpc : kBpcs) {
			for (uint32_t bpp : kBpps) {
				for (uint32_t lb : kLbs) {
					for (int bp = 0; bp <= 1; ++bp) {
						rdna4modeset::DscParams got {};
						assert(rdna4modeset::computeDscParams(
						    g.w, g.h, g.slicesH, sliceH, lb, &got, bp != 0, 2u, bpc, bpp * 16u));
						uint8_t gotPps[128] {}, refPps[128] {};
						rdna4modeset::packDscPps128(got, gotPps);
						uint32_t refRcBits = 0u;
						refComputeAndPack(g.w, g.h, g.slicesH, sliceH, lb, bpc, bpp * 16u,
						                  bp != 0, 2u, refPps, &refRcBits);
						assert(got.rcBufferModelSize == refRcBits);
						assert(memcmp(gotPps, refPps, 128u) == 0);
						++checked;
					}
				}
			}
		}
	}
	assert(checked == 5u * 3u * 4u * 3u * 2u);

	// Reject unsupported bpp / bpc / bad geometry cleanly.
	rdna4modeset::DscParams bad {};
	assert(!rdna4modeset::computeDscParams(3840u, 2160u, 4u, 108u, 13u, &bad, true, 2u, 8u, 6u * 16u));
	assert(!rdna4modeset::computeDscParams(3840u, 2160u, 4u, 108u, 13u, &bad, true, 2u, 10u, 11u * 16u));
	assert(!rdna4modeset::computeDscParams(3840u, 2160u, 4u, 108u, 13u, &bad, true, 2u, 10u, 16u * 16u));
	assert(!rdna4modeset::computeDscParams(3840u, 2160u, 4u, 108u, 13u, &bad, true, 2u, 6u, 12u * 16u));
	assert(!rdna4modeset::computeDscParams(3840u, 2160u, 4u, 108u, 13u, &bad, true, 2u, 14u, 12u * 16u));
	assert(!rdna4modeset::computeDscParams(3841u, 2160u, 4u, 108u, 13u, &bad, true, 2u, 10u, 12u * 16u));
}

void testVscAndHdrSmdGoldenBytes() {
	// VSC SDP rev5 derivation (DP 1.4a Table 2-116 / 2-117, Linux drm_dp_vsc_sdp_pack):
	//   HB0..HB3 = 0x00, 0x07 (VSC), 0x05 (rev 5), 0x13 (valid bytes DB0..DB18)
	//   DB0..DB15 = 0x00
	//   DB16 (byte 20) = (RGB=0 << 4) | colorimetry (0x06 = BT.2020 RGB, 0x00 = sRGB)
	//   DB17 (byte 21) = (VESA_FULL=0 << 7) | bpc_code (8->1, 10->2, 12->3)
	//   DB18..DB31 = 0x00
	uint8_t got[36] {}, want[36] {};
	want[0] = 0x00u; want[1] = 0x07u; want[2] = 0x05u; want[3] = 0x13u;

	want[20] = 0x06u; want[21] = 0x02u; // BT.2020 RGB, 10 bpc, VESA full range
	rdna4modeset::packVscSdpRev5(10u, rdna4modeset::kDpColorimetryBt2020Rgb, got);
	assert(memcmp(got, want, 36u) == 0);

	want[20] = 0x06u; want[21] = 0x03u; // BT.2020 RGB, 12 bpc, VESA full range
	rdna4modeset::packVscSdpRev5(12u, rdna4modeset::kDpColorimetryBt2020Rgb, got);
	assert(memcmp(got, want, 36u) == 0);

	want[20] = 0x00u; want[21] = 0x01u; // sRGB, 8 bpc, VESA full range
	rdna4modeset::packVscSdpRev5(8u, rdna4modeset::kDpColorimetrySrgb, got);
	assert(memcmp(got, want, 36u) == 0);

	// HDR Static Metadata SDP derivation (CTA-861-G Table 45, Linux amdgpu_dm fill_hdr_info_packet):
	//   HB0..HB3 = 0x00, 0x87 (DRM InfoFrame SDP), 0x1D (len 29), 0x4C (0x13 << 2)
	//   DB0 = 0x01 (ver 1), DB1 = 0x1A (len 26), DB2 = EOTF (2=ST.2084 PQ, 0=SDR), DB3 = 0x00 (Type 1)
	//   DB4..15 = primaries G/B/R (LE16 x,y), DB16..19 = white (LE16 x,y)
	//   DB20..21 = maxLum, DB22..23 = minLum, DB24..25 = maxCLL, DB26..27 = maxFALL, DB28..31 = 0.
	// Also verifies Apple IOFBHDRMetaDataV1 (R/G/B order, Avg before Max) -> CTA (G/B/R, MaxCLL before MaxFALL).
	uint8_t appleV1[64] {};
	auto put16 = [&](size_t off, uint16_t v) {
		appleV1[off] = static_cast<uint8_t>(v & 0xffu);
		appleV1[off + 1] = static_cast<uint8_t>((v >> 8) & 0xffu);
	};
	put16(0u, 35400u); put16(2u, 14600u);  // Apple X0,Y0 = Red (0x8a48, 0x3908)
	put16(4u, 8500u);  put16(6u, 39850u);  // Apple X1,Y1 = Green (0x2134, 0x9baa)
	put16(8u, 6550u);  put16(10u, 2300u);  // Apple X2,Y2 = Blue (0x1996, 0x08fc)
	put16(12u, 15635u); put16(14u, 16450u); // White D65 (0x3d13, 0x4042)
	put16(16u, 1000u); // desiredLuminance_Max (0x03e8)
	put16(18u, 50u);   // desiredLuminance_Min (0x0032)
	put16(20u, 400u);  // desiredLightLevel_Avg -> CTA MaxFALL (0x0190)
	put16(22u, 1000u); // desiredLightLevel_Max -> CTA MaxCLL (0x03e8)

	rdna4modeset::HdrMeta meta {};
	uint32_t refWhite = 0u;
	rdna4modeset::hdrMetaFromAppleV1(appleV1, &meta, &refWhite);
	assert(refWhite == 203u);
	rdna4modeset::packHdrSmdSdp(meta, got);

	static constexpr uint8_t kWantHdrPq[36] = {
		0x00u, 0x87u, 0x1du, 0x4cu,             // HB0..HB3
		0x01u, 0x1au, 0x02u, 0x00u,             // DB0..DB3 (v1, len 26, PQ, Type1)
		0x34u, 0x21u, 0xaau, 0x9bu,             // DB4..DB7: Green (8500, 39850)
		0x96u, 0x19u, 0xfcu, 0x08u,             // DB8..DB11: Blue (6550, 2300)
		0x48u, 0x8au, 0x08u, 0x39u,             // DB12..DB15: Red (35400, 14600)
		0x13u, 0x3du, 0x42u, 0x40u,             // DB16..DB19: White (15635, 16450)
		0xe8u, 0x03u, 0x32u, 0x00u,             // DB20..DB23: maxL=1000, minL=50
		0xe8u, 0x03u, 0x90u, 0x01u,             // DB24..DB27: MaxCLL=1000, MaxFALL=400
		0x00u, 0x00u, 0x00u, 0x00u,             // DB28..DB31
	};
	assert(memcmp(got, kWantHdrPq, 36u) == 0);

	// Zeroed primaries in Apple V1 cleanly fall back to BT.2020/D65 primaries.
	uint8_t zeroPrim[64] {};
	zeroPrim[16] = 0xe8u; zeroPrim[17] = 0x03u;
	zeroPrim[18] = 0x32u; zeroPrim[19] = 0x00u;
	zeroPrim[20] = 0x90u; zeroPrim[21] = 0x01u;
	zeroPrim[22] = 0xe8u; zeroPrim[23] = 0x03u;
	rdna4modeset::hdrMetaFromAppleV1(zeroPrim, &meta, &refWhite);
	rdna4modeset::packHdrSmdSdp(meta, got);
	assert(memcmp(got, kWantHdrPq, 36u) == 0);

	// SDR exit packet: EOTF=0, metadataType=0, all fields zero.
	rdna4modeset::HdrMeta sdr {};
	sdr.eotf = rdna4modeset::kHdrEotfSdr;
	rdna4modeset::packHdrSmdSdp(sdr, got);
	uint8_t wantSdr[36] {};
	wantSdr[0] = 0x00u; wantSdr[1] = 0x87u; wantSdr[2] = 0x1du; wantSdr[3] = 0x4cu;
	wantSdr[4] = 0x01u; wantSdr[5] = 0x1au; wantSdr[6] = 0x00u; wantSdr[7] = 0x00u;
	assert(memcmp(got, wantSdr, 36u) == 0);
}

void testSdrExitOrderingAndAllowlist() {
	constexpr uint32_t kSeg1 = 0x00c0u;
	constexpr uint32_t kSeg2 = 0x34c0u;
	struct Event { enum Kind { Write, Delay } kind; uint32_t off; uint32_t val; };
	struct TraceHw {
		std::unordered_map<uint32_t, uint32_t> regs;
		std::vector<Event> events;
		uint32_t denied = 0u;
		uint32_t vpgIdx = 0u;
		uint8_t slotData[15][36] {};
		bool ppsTouched = false;
		uint32_t sramWakePollsRemaining = 0u;
		uint32_t conflictPollsRemaining = 0u;
		bool sramStuck = false;
		bool conflictStuck = false;
		bool dataWrittenBeforeWake = false;
	} st;

	const uint32_t dig = 1u;
	const uint32_t db = dig * rdna4modeset::kSeg2DigStride;
	constexpr uint32_t kPreExistingPpsImm = (1u << 11) | (1u << 12) | (1u << 13) | (1u << 14);
	constexpr uint32_t kPreExistingAccHi  = 0xAB00u;
	st.regs[kSeg2 + rdna4modeset::kSeg2Dp0SecCntl + db] = rdna4modeset::kDpSecStreamEnable; // DSC PPS active
	st.regs[kSeg2 + rdna4modeset::kSeg2Dp0MsaMisc + db] = 0x00000001u;
	// Start VPG SRAM in light sleep with PWR_STATE bit 8 = 1; wake clears after 2 polls.
	st.regs[kSeg2 + rdna4modeset::kSeg2Vpg0MemPwr + db] = rdna4modeset::kVpgMemLightSleepForce | rdna4modeset::kVpgMemPwrState;
	st.sramWakePollsRemaining = 2u;
	// Bit 0 (LOCK_STATUS) stays 1 while bit 1 (CONFLICT_OCCURED) clears after 2 polls.
	st.regs[kSeg2 + rdna4modeset::kSeg2Vpg0Status + db] = (1u << 0) | rdna4modeset::kVpgGenericConflictOcc;
	st.conflictPollsRemaining = 2u;
	st.regs[kSeg2 + rdna4modeset::kSeg2Vpg0ImmUpdate + db] = kPreExistingPpsImm;
	st.regs[kSeg2 + rdna4modeset::kSeg2Vpg0AccessCtrl + db] = kPreExistingAccHi;

	auto allowed = [](uint32_t absDw) -> bool {
		for (uint32_t i = 0u; i < DCN41_HARD_DENY_COUNT; ++i)
			if (absDw >= dcn41_hard_deny[i].abs_lo && absDw <= dcn41_hard_deny[i].abs_hi) return false;
		for (uint32_t i = 0u; i < DCN41_DENY_BLOCK_COUNT; ++i)
			if (absDw >= dcn41_deny_blocks[i].abs_lo && absDw <= dcn41_deny_blocks[i].abs_hi) return false;
		for (uint32_t i = 0u; i < DCN41_ALLOW_RANGE_COUNT; ++i)
			if (absDw >= dcn41_allow_ranges[i].abs_lo && absDw <= dcn41_allow_ranges[i].abs_hi) return true;
		return false;
	};
	(void)allowed;

	rdna4modeset::Hw hw {};
	hw.cookie = &st;
	hw.rdSeg = [](void *c, uint32_t seg, uint32_t off) -> uint32_t {
		auto *s = static_cast<TraceHw *>(c);
		const uint32_t digB = rdna4modeset::kSeg2DigStride;
		const uint32_t a = (seg == 1u ? kSeg1 : kSeg2) + off;
		uint32_t v = s->regs.count(a) ? s->regs[a] : 0u;
		if (seg == 2u && off == rdna4modeset::kSeg2Vpg0MemPwr + digB) {
			if (!s->sramStuck && (v & rdna4modeset::kVpgMemLightSleepDis) != 0u &&
			    (v & rdna4modeset::kVpgMemLightSleepForce) == 0u &&
			    (v & rdna4modeset::kVpgMemPwrState) != 0u) {
				if (s->sramWakePollsRemaining > 0u) {
					--s->sramWakePollsRemaining;
				} else {
					v &= ~rdna4modeset::kVpgMemPwrState;
					s->regs[a] = v;
				}
			}
		} else if (seg == 2u && off == rdna4modeset::kSeg2Vpg0Status + digB) {
			if (!s->conflictStuck && (v & rdna4modeset::kVpgGenericConflictOcc) != 0u) {
				if (s->conflictPollsRemaining > 0u) {
					--s->conflictPollsRemaining;
				} else {
					v &= ~rdna4modeset::kVpgGenericConflictOcc;
					s->regs[a] = v;
				}
			}
		}
		return v;
	};
	hw.wrSeg = [](void *c, uint32_t seg, uint32_t off, uint32_t val) -> bool {
		auto *s = static_cast<TraceHw *>(c);
		const uint32_t a = (seg == 1u ? kSeg1 : kSeg2) + off;
		bool ok = false;
		for (uint32_t i = 0u; i < DCN41_ALLOW_RANGE_COUNT; ++i)
			if (a >= dcn41_allow_ranges[i].abs_lo && a <= dcn41_allow_ranges[i].abs_hi) ok = true;
		if (!ok) { ++s->denied; return false; }
		s->events.push_back({ Event::Write, off, val });
		const uint32_t digB = rdna4modeset::kSeg2DigStride;
		if (seg == 2u && off == rdna4modeset::kSeg2Vpg0AccessCtrl + digB) {
			const uint32_t idx = val & rdna4modeset::kVpgGenericDataIndexMask;
			s->vpgIdx = idx;
			if (idx / 9u >= 11u) s->ppsTouched = true;
		} else if (seg == 2u && off == rdna4modeset::kSeg2Vpg0PacketData + digB) {
			const uint32_t memPwr = s->regs[kSeg2 + rdna4modeset::kSeg2Vpg0MemPwr + digB];
			if ((memPwr & rdna4modeset::kVpgMemPwrState) != 0u) s->dataWrittenBeforeWake = true;
			const uint32_t pkt = s->vpgIdx / 9u;
			const uint32_t w = s->vpgIdx % 9u;
			if (pkt >= 11u) s->ppsTouched = true;
			if (pkt < 15u && w < 9u) {
				s->slotData[pkt][w * 4u + 0u] = static_cast<uint8_t>(val & 0xffu);
				s->slotData[pkt][w * 4u + 1u] = static_cast<uint8_t>((val >> 8) & 0xffu);
				s->slotData[pkt][w * 4u + 2u] = static_cast<uint8_t>((val >> 16) & 0xffu);
				s->slotData[pkt][w * 4u + 3u] = static_cast<uint8_t>((val >> 24) & 0xffu);
			}
			++s->vpgIdx;
		}
		s->regs[a] = val;
		return true;
	};
	hw.delayUs = [](void *c, uint32_t us) {
		static_cast<TraceHw *>(c)->events.push_back({ Event::Delay, 0u, us });
	};

	rdna4aux::ActiveOutput out {};
	out.found = true; out.isDp = true; out.otg = 0u; out.dig = dig; out.link = dig;
	rdna4aux::DpcdCaps dpcd {};
	dpcd.valid = true; dpcd.dprxFeature = 0x08u;

	bool usedVsc = false;
	assert(rdna4modeset::enterHdr10Signaling(hw, out, dpcd, 10u, rdna4modeset::defaultBt2020HdrMeta(), &usedVsc));
	assert(usedVsc && !st.ppsTouched && !st.dataWrittenBeforeWake && st.denied == 0u);
	assert((st.regs[kSeg2 + rdna4modeset::kSeg2Vpg0MemPwr + db] & rdna4modeset::kVpgMemPwrState) == 0u);
	// RMW preserves pre-existing DSC PPS slots 11..14 alongside HDR SMD slot 3 and VSC slot 0.
	assert(st.regs[kSeg2 + rdna4modeset::kSeg2Vpg0ImmUpdate + db] == (kPreExistingPpsImm | (1u << 3) | (1u << 0)));
	// RMW preserves upper bits of VPG_GENERIC_PACKET_ACCESS_CTRL while setting slot 0 index.
	assert(st.regs[kSeg2 + rdna4modeset::kSeg2Vpg0AccessCtrl + db] == (kPreExistingAccHi | 0u));
	assert(st.regs[kSeg2 + rdna4modeset::kSeg2Dp0MsaMisc + db] == 0x00000041u); // bit 0 preserved, bit 6 set

	// Verify uploadVpgGenericPacket refuses PPS slots 11..14 fail-closed.
	uint8_t dummy[36] {};
	for (uint32_t ppsSlot = 11u; ppsSlot <= 14u; ++ppsSlot) {
		assert(!rdna4modeset::uploadVpgGenericPacket(hw, dig, ppsSlot, dummy));
	}
	assert(!st.ppsTouched);

	// Fail-closed: stuck VPG_GSP_MEM_PWR_STATE (bit 8) aborts before any packet data write.
	st.regs[kSeg2 + rdna4modeset::kSeg2Vpg0MemPwr + db] = rdna4modeset::kVpgMemLightSleepForce | rdna4modeset::kVpgMemPwrState;
	st.sramStuck = true;
	assert(!rdna4modeset::uploadVpgGenericPacket(hw, dig, 3u, dummy));
	assert(!st.dataWrittenBeforeWake);
	st.sramStuck = false;
	st.regs[kSeg2 + rdna4modeset::kSeg2Vpg0MemPwr + db] = rdna4modeset::kVpgMemLightSleepDis;

	// Fail-closed: stuck VPG_GENERIC_CONFLICT_OCCURED (bit 1) times out and refuses upload.
	st.regs[kSeg2 + rdna4modeset::kSeg2Vpg0Status + db] = rdna4modeset::kVpgGenericConflictOcc;
	st.conflictStuck = true;
	assert(!rdna4modeset::uploadVpgGenericPacket(hw, dig, 3u, dummy));
	st.conflictStuck = false;
	// Bit 0 (LOCK_STATUS) alone must NOT block upload when bit 1 (CONFLICT_OCCURED) is clear.
	st.regs[kSeg2 + rdna4modeset::kSeg2Vpg0Status + db] = (1u << 0);

	// Trace SDR exit: slot 3 EOTF=0 immediate update + delay MUST precede MISC1[6] clear, which MUST precede GSP3/GSP0 clear.
	st.events.clear();
	assert(rdna4modeset::exitHdr10Signaling(hw, out, 25000u));
	assert(!st.ppsTouched && st.denied == 0u);
	assert(st.slotData[3][6] == 0x00u); // EOTF=0
	assert(st.regs[kSeg2 + rdna4modeset::kSeg2Vpg0ImmUpdate + db] == (kPreExistingPpsImm | (1u << 3) | (1u << 0)));
	assert(st.regs[kSeg2 + rdna4modeset::kSeg2Dp0MsaMisc + db] == 0x00000001u); // bit 0 preserved, bit 6 cleared
	assert(st.regs[kSeg2 + rdna4modeset::kSeg2Dp0SecCntl + db] == rdna4modeset::kDpSecStreamEnable);

	int idxImm3 = -1, idxDelay = -1, idxMiscClr = -1, idxSecClr = -1;
	for (int i = 0; i < static_cast<int>(st.events.size()); ++i) {
		const auto &ev = st.events[static_cast<size_t>(i)];
		if (ev.kind == Event::Write && ev.off == rdna4modeset::kSeg2Vpg0ImmUpdate + db &&
		    (ev.val & (1u << 3)) != 0u && (ev.val & kPreExistingPpsImm) == kPreExistingPpsImm)
			idxImm3 = i;
		if (ev.kind == Event::Delay && ev.val == 25000u)
			idxDelay = i;
		if (ev.kind == Event::Write && ev.off == rdna4modeset::kSeg2Dp0MsaMisc + db &&
		    (ev.val & rdna4modeset::kDpMsaMiscVscColorimetry) == 0u)
			idxMiscClr = i;
		if (ev.kind == Event::Write && ev.off == rdna4modeset::kSeg2Dp0SecCntl + db &&
		    (ev.val & (rdna4modeset::kDpSecGsp3Enable | rdna4modeset::kDpSecGsp0Enable)) == 0u)
			idxSecClr = i;
	}
	assert(idxImm3 >= 0 && idxDelay > idxImm3 && idxMiscClr > idxDelay && idxSecClr > idxMiscClr);

	// Two-phase lock-free deferred HDR10 exit: beginHdr10Exit() emits zero delayUs calls, uploads EOTF=0,
	// clears MISC1[6] and GSP0, and ensures STREAM_ENABLE + GSP3 are armed even if an 8-bpc modeset
	// already cleared GSP3 first.
	assert(rdna4modeset::enterHdr10Signaling(hw, out, dpcd, 10u, rdna4modeset::defaultBt2020HdrMeta(), &usedVsc) && usedVsc);
	st.regs[kSeg2 + rdna4modeset::kSeg2Dp0SecCntl + db] = 0u;
	st.events.clear();
	assert(rdna4modeset::beginHdr10Exit(hw, out));
	assert(!st.ppsTouched && st.denied == 0u);
	for (const auto &ev : st.events) {
		assert(ev.kind != Event::Delay);
	}
	assert(st.slotData[3][6] == 0x00u); // EOTF=0 SDR HDR-SMD
	assert(st.regs[kSeg2 + rdna4modeset::kSeg2Dp0MsaMisc + db] == 0x00000001u);
	assert(st.regs[kSeg2 + rdna4modeset::kSeg2Dp0SecCntl + db] ==
	       (rdna4modeset::kDpSecStreamEnable | rdna4modeset::kDpSecGsp3Enable));

	rdna4modeset::HdrExitGsp3DeferState defer {};
	const uint32_t g1 = defer.arm(dig);
	assert(defer.pending && defer.holdMs == rdna4modeset::kHdrExitGsp3HoldMs);
	assert(defer.shouldDisable(g1, dig, /*hdrActive=*/false, /*dpmsBlanked=*/false, /*stopping=*/false));
	assert(!defer.shouldDisable(g1, dig, /*hdrActive=*/true, false, false));
	assert(!defer.shouldDisable(g1, dig, false, /*dpmsBlanked=*/true, false));
	assert(!defer.shouldDisable(g1, dig, false, false, /*stopping=*/true));
	assert(!defer.shouldDisable(g1, dig ^ 1u, false, false, false));
	assert(!defer.shouldDisable(g1 + 1u, dig, false, false, false));

	// Cancel (e.g., HDR re-entry / modeset / DPMS) invalidates prior generation.
	defer.cancel();
	assert(!defer.pending && !defer.shouldDisable(g1, dig, false, false, false));
	assert(!defer.complete(g1));

	// Re-arm and complete Phase 2: clears GSP3 while preserving STREAM_ENABLE and PPS.
	const uint32_t g2 = defer.arm(dig, 1500u);
	assert(g2 != g1 && defer.holdMs == 1500u);
	assert(defer.shouldDisable(g2, dig, false, false, false));
	assert(rdna4modeset::finishHdr10ExitGsp3Disable(hw, dig));
	assert(defer.complete(g2) && !defer.pending);
	assert(st.regs[kSeg2 + rdna4modeset::kSeg2Dp0SecCntl + db] == rdna4modeset::kDpSecStreamEnable);
	assert(!st.ppsTouched && st.denied == 0u);
}

void testOdm8SliceDscBlankingEnvelope() {
	// Single-engine 4-slice blanking tolerance on >4-slice sink vs strict cap on <=4-slice sink.
	assert(rdna4modeset::singleEngineDscPeakHz(340u, 4u, 4u) == 1360000000ULL);
	assert(rdna4modeset::singleEngineDscPeakHz(340u, 4u, 8u) == 1496000000ULL);

	// 2:1 ODM dual-DSCC 8-slice envelope: strict 8*peakMps on 8-slice sink (2720 MHz at 340 MP/s),
	// 10% blanking tolerance on >8-slice sinks (12/16 slices) capped at total sink throughput,
	// fail-closed on odd/zero/>8 slice counts.
	assert(rdna4modeset::odmDscPeakHz(340u, 8u, 8u) == 2720000000ULL);
	assert(rdna4modeset::odmDscPeakHz(340u, 8u, 12u) == 2992000000ULL);
	assert(rdna4modeset::odmDscPeakHz(340u, 4u, 8u) == 1360000000ULL);
	assert(rdna4modeset::odmDscPeakHz(340u, 0u, 8u) == 0ULL);
	assert(rdna4modeset::odmDscPeakHz(340u, 3u, 8u) == 0ULL);
	assert(rdna4modeset::odmDscPeakHz(340u, 10u, 12u) == 0ULL);

	// Construct an 8-slice, 340 MP/s/slice HBR3 4-lane DSC 1.2a + FEC sink (e.g. 4K@240 display).
	rdna4aux::DpcdCaps dpcd {};
	dpcd.valid = true;
	dpcd.maxLinkRate = 0x1eu;      // HBR3
	dpcd.maxLaneCount = 4u;
	dpcd.curLinkBwSet = 0x1eu;
	dpcd.curLaneCountSet = 4u;
	dpcd.fecCap = 0x01u;
	dpcd.dscSupported = true;
	dpcd.dscRev = 0x21u;           // DSC 1.2 (major=1 [3:0], minor=2 [7:4])
	dpcd.dscRcBufBlkSize = 0x02u;  // 16 KiB block
	dpcd.dscRcBufSize = 0x03u;     // 4 blocks = 64 KiB
	dpcd.dscSliceCap1 = 0x3bu;     // 1, 2, 4, 6, 8 slices
	dpcd.dscLineBufDepth = 0x04u;  // 13-bit
	dpcd.dscBlockPred = 0x01u;
	dpcd.dscColorFormatCap = 0x01u; // RGB
	dpcd.dscColorDepthCap = 0x06u;  // 8 + 10 bpc
	dpcd.dscPeakThroughput0 = 0x01u; // 340 MP/s per slice
	dpcd.dscMaxSliceWidth = 0x08u; // 2560 px
	dpcd.dscMinBppInc = 0x00u;     // 1/16 bpp

	// 4K@160 (1408 MHz): fits on 1 DSCC 4-slice with 10% blanking tolerance (no ODM required).
	rdna4edidmodes::DetailedTiming t4k160 {};
	t4k160.width = 3840u; t4k160.height = 2160u; t4k160.pixelClockHz = 1408000000ULL;
	const auto plan160 = rdna4modeset::planMode(t4k160, dpcd, 1600000u, 1600000u,
	                                            /*allowRetrain=*/true, /*allowDsc=*/true,
	                                            10u, 10u, /*allowOdmCombine=*/true);
	assert(plan160.tier == rdna4modeset::LinkTier::Hbr3_Dsc12);
	assert(plan160.useDsc && !plan160.useOdmCombine && plan160.dscSlicesH == 4u);

	// 4K@240 (2100 MHz, >1500 MHz): exceeds single-engine 4-slice cap (1496 MHz) and cleanly upgrades
	// to 2:1 ODM 8-slice DSC without failing.
	rdna4edidmodes::DetailedTiming t4k240 {};
	t4k240.width = 3840u; t4k240.height = 2160u; t4k240.pixelClockHz = 2100000000ULL;
	assert(rdna4modeset::chooseDscSlicesH(3840u, dpcd, t4k240.pixelClockHz) == 0u);
	assert(rdna4modeset::chooseOdmDscSlicesH(3840u, dpcd, t4k240.pixelClockHz) == 8u);
	const auto plan240 = rdna4modeset::planMode(t4k240, dpcd, 1600000u, 1600000u,
	                                            /*allowRetrain=*/true, /*allowDsc=*/true,
	                                            10u, 10u, /*allowOdmCombine=*/true);
	assert(plan240.tier == rdna4modeset::LinkTier::Hbr3_Dsc12);
	assert(plan240.useDsc && plan240.useOdmCombine && plan240.dscSlicesH == 8u);

	// maxSupportedPixelClockHz reflects >1500 MHz ceiling when ODM combine is enabled.
	const uint64_t maxSingle = rdna4modeset::maxSupportedPixelClockHz(dpcd, 1600000u, 1600000u, true, true, false);
	const uint64_t maxOdm    = rdna4modeset::maxSupportedPixelClockHz(dpcd, 1600000u, 1600000u, true, true, true);
	assert(maxSingle == 1496000000ULL);
	assert(maxOdm > 2000000000ULL);
}

void testOdmDualDscPpsAndOptcVsync() {
	constexpr uint32_t kSeg1 = 0x00c0u;
	constexpr uint32_t kSeg2 = 0x34c0u;
	struct DualDscHw {
		std::unordered_map<uint32_t, uint32_t> regs;
		uint32_t vpgIdx { 0u };
		uint8_t slotData[15][36] {};
		uint32_t dig { 2u };
	} st;
	const uint32_t otg = 2u;
	const uint32_t partner = 3u;
	const uint32_t dig = 2u;
	const uint32_t odmOff = otg * rdna4modeset::kSeg2OdmStride;
	const uint32_t otgOff = otg * rdna4modeset::kSeg2OtgStride;
	st.regs[kSeg2 + rdna4modeset::kSeg2OptcWidthCtrl + odmOff] = 1920u;
	st.regs[kSeg2 + rdna4modeset::kSeg2Otg0VSyncACntl + otgOff] = 0x00000001u;
	st.regs[kSeg2 + rdna4modeset::kSeg2Vpg0MemPwr + dig * rdna4modeset::kSeg2DigStride] = 0u;
	st.regs[kSeg1 + rdna4modeset::kSeg1DscClkDtoCtrl] = 0u;

	rdna4modeset::Hw hw {};
	hw.cookie = &st;
	hw.rdSeg = [](void *c, uint32_t seg, uint32_t off) -> uint32_t {
		auto *s = static_cast<DualDscHw *>(c);
		const uint32_t a = (seg == 1u ? kSeg1 : kSeg2) + off;
		return s->regs.count(a) ? s->regs[a] : 0u;
	};
	hw.wrSeg = [](void *c, uint32_t seg, uint32_t off, uint32_t val) -> bool {
		auto *s = static_cast<DualDscHw *>(c);
		const uint32_t a = (seg == 1u ? kSeg1 : kSeg2) + off;
		s->regs[a] = val;
		const uint32_t db = s->dig * rdna4modeset::kSeg2DigStride;
		if (seg == 2u && off == rdna4modeset::kSeg2Vpg0AccessCtrl + db) {
			s->vpgIdx = val & rdna4modeset::kVpgGenericDataIndexMask;
		} else if (seg == 2u && off == rdna4modeset::kSeg2Vpg0PacketData + db) {
			const uint32_t slot = s->vpgIdx / 9u;
			const uint32_t dw = s->vpgIdx % 9u;
			if (slot < 15u && dw < 9u) {
				s->slotData[slot][dw * 4u + 0u] = static_cast<uint8_t>(val & 0xFFu);
				s->slotData[slot][dw * 4u + 1u] = static_cast<uint8_t>((val >> 8u) & 0xFFu);
				s->slotData[slot][dw * 4u + 2u] = static_cast<uint8_t>((val >> 16u) & 0xFFu);
				s->slotData[slot][dw * 4u + 3u] = static_cast<uint8_t>((val >> 24u) & 0xFFu);
			}
			++s->vpgIdx;
		}
		return true;
	};
	hw.delayUs = [](void *, uint32_t) {};

	rdna4aux::ActiveOutput out {};
	out.found = true;
	out.isDp = true;
	out.otg = otg;
	out.dig = dig;
	out.link = dig;
	out.aux = 2u;
	out.hpd = 2u;

	rdna4modeset::DscParams dp8 {};
	assert(rdna4modeset::computeDscParams(3840u, 2160u, 8u, 108u, 13u, &dp8, true, 2u, 10u, 128u));
	// Per-engine DSCC programming in 2:1 ODM Dual-DSC uses picWidth/2 (1920) while wire PPS keeps full 3840.
	assert(rdna4modeset::configureSingleDscEngine(hw, otg, otg, true, &dp8, 4u, dp8.picWidth / 2u));
	assert(rdna4modeset::configureSingleDscEngine(hw, partner, partner, true, &dp8, 4u, dp8.picWidth / 2u));
	assert((st.regs[kSeg2 + rdna4modeset::kSeg2Dscc0Pps0 + otg * rdna4modeset::kSeg2DscStride + 2u] & 0xFFFFu) == 1920u);
	assert((st.regs[kSeg2 + rdna4modeset::kSeg2Dscc0Pps0 + partner * rdna4modeset::kSeg2DscStride + 2u] & 0xFFFFu) == 1920u);
	uint8_t wirePps[128] {};
	rdna4modeset::packDscPps128(dp8, wirePps);
	const uint32_t dpWirePicW = (static_cast<uint32_t>(wirePps[8]) << 8u) | static_cast<uint32_t>(wirePps[9]);
	assert(dpWirePicW == 3840u);

	// Odd picWidth fails closed for 2:1 ODM Dual-DSC before touching AUX.
	rdna4modeset::DscParams oddPic = dp8;
	oddPic.picWidth = 3841u;
	assert(!rdna4modeset::configureDscHardware(hw, out, true, &oddPic, partner, otg));

	// DP configureOptcDsc (isHdmiFrl=false): preserves OPTC_SEGMENT_WIDTH=1920, sets sliceWidth=480, V_SYNC_MODE=0.
	rdna4modeset::configureOptcDsc(hw, otg, true, &dp8, /*isHdmiFrl=*/false);
	assert(st.regs[kSeg2 + rdna4modeset::kSeg2OptcWidthCtrl + odmOff] == (1920u | (480u << 16u)));
	assert((st.regs[kSeg2 + rdna4modeset::kSeg2Otg0VSyncACntl + otgOff] & (1u << 8u)) == 0u);

	// HDMI FRL configureOptcDsc (isHdmiFrl=true): sets V_SYNC_MODE=1, preserves OPTC_SEGMENT_WIDTH=1920; disable clears both.
	rdna4modeset::configureOptcDsc(hw, otg, true, &dp8, /*isHdmiFrl=*/true);
	assert(st.regs[kSeg2 + rdna4modeset::kSeg2OptcWidthCtrl + odmOff] == (1920u | (480u << 16u)));
	assert((st.regs[kSeg2 + rdna4modeset::kSeg2Otg0VSyncACntl + otgOff] & (1u << 8u)) != 0u);
	rdna4modeset::configureOptcDsc(hw, otg, false, nullptr, /*isHdmiFrl=*/true);
	assert(st.regs[kSeg2 + rdna4modeset::kSeg2OptcWidthCtrl + odmOff] == 1920u);
	assert((st.regs[kSeg2 + rdna4modeset::kSeg2Otg0VSyncACntl + otgOff] & (1u << 8u)) == 0u);
}

} // namespace

int main() {
	testDscOracleMatrix();
	testVscAndHdrSmdGoldenBytes();
	testSdrExitOrderingAndAllowlist();
	testOdm8SliceDscBlankingEnvelope();
	testOdmDualDscPpsAndOptcVsync();
	printf("dcn_dsc_hdr_test: ALL PASS\n");
	return 0;
}
