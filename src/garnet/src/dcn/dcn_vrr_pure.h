// dcn_vrr_pure.h: Pure-logic EDID Display Range Limits (0xFD) / AMD FreeSync VSDB /
// CTA-861 HDMI Forum VRR parser, generic integer OTG_V_TOTAL_MIN / OTG_V_TOTAL_MAX
// calculator, DP Adaptive-Sync SDP & FreeSync SPD InfoFrame encoders, and DCN 4.01
// OTG/VPG VRR hardware programming.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "dcn41_modeset.h"
#include "dp_edid_aux.h"
#include "edid_modes_pure.h"

namespace rdna4vrr {

// ---- Opt-in boot-arg policy (`garnet-vrr=1`, default OFF) ----
inline bool boot_arg_enabled(bool present, uint32_t value) {
	return present && value != 0u;
}

// ---- DCN 4.01 OTG / VPG / DP / HDMI VRR register offsets (DMU segment 2, dcn_4_1_0_offset.h) ----
constexpr uint32_t kMaxOtgInstances         = 4u;
constexpr uint32_t kMaxDigInstances         = 4u;
constexpr uint32_t kSeg2OtgStride           = rdna4modeset::kSeg2OtgStride;     // 0x0080u
constexpr uint32_t kSeg2DigStride           = rdna4modeset::kSeg2DigStride;     // 0x0124u
constexpr uint32_t kSeg2Otg0VTotal          = rdna4modeset::kSeg2Otg0VTotal;    // 0x1b2fu
constexpr uint32_t kSeg2Otg0VTotalMin       = rdna4modeset::kSeg2Otg0VTotalMin; // 0x1b30u
constexpr uint32_t kSeg2Otg0VTotalMax       = rdna4modeset::kSeg2Otg0VTotalMax; // 0x1b31u
constexpr uint32_t kSeg2Otg0VTotalControl   = 0x1b33u; // OTG0_OTG_V_TOTAL_CONTROL (abs 0x4ff3)
constexpr uint32_t kSeg2Dp0SecCntl          = rdna4modeset::kSeg2Dp0SecCntl;    // 0x2141u
constexpr uint32_t kSeg2Dig0HdmiGenPktCtrl0 = 0x20a5u; // DIG0_HDMI_GENERIC_PACKET_CONTROL0 (GSP4)

// OTG_V_TOTAL_MIN / OTG_V_TOTAL_MAX hardware field width (15-bit, 0-based count: max 32767 -> 32768 lines).
constexpr uint32_t kOtgVTotalRegMask        = 0x00007fffu;
constexpr uint32_t kOtgVTotalMaxLines       = 32768u;

// OTG_V_TOTAL_CONTROL bitfields (dcn_4_1_0_sh_mask.h).
constexpr uint32_t kOtgVTotalMinSel         = (1u << 0);  // OTG_V_TOTAL_MIN_SEL [0]
constexpr uint32_t kOtgVTotalMaxSel         = (1u << 1);  // OTG_V_TOTAL_MAX_SEL [1]
constexpr uint32_t kOtgForceLockOnEvent     = (1u << 4);  // OTG_FORCE_LOCK_ON_EVENT [4]
constexpr uint32_t kOtgSetVTotalMinMaskBits = 0xffff0000u; // OTG_SET_V_TOTAL_MIN_MASK [31:16]
constexpr uint32_t kOtgVrrCtrlManagedMask   = kOtgVTotalMinSel | kOtgVTotalMaxSel |
                                              kOtgForceLockOnEvent | kOtgSetVTotalMinMaskBits;

// VPG slots allocated to VRR (disjoint from HDR10 slots 0 & 3 and DSC PPS slots 11..14).
constexpr uint32_t kVpgSlotFreeSyncSpd      = 4u;
constexpr uint32_t kVpgSlotDpAdaptiveSync   = 5u;

// DP_SEC_CNTL bits for VPG slots 4 & 5 (dcn_4_1_0_sh_mask.h).
constexpr uint32_t kDpSecStreamEnable       = rdna4modeset::kDpSecStreamEnable; // bit 0
constexpr uint32_t kDpSecGsp4Enable         = (1u << 24); // DP_SEC_GSP4_ENABLE [24] (VPG slot 4)
constexpr uint32_t kDpSecGsp5Enable         = (1u << 25); // DP_SEC_GSP5_ENABLE [25] (VPG slot 5)
constexpr uint32_t kDpSecVrrBitsMask        = kDpSecGsp4Enable | kDpSecGsp5Enable;

// DIG_HDMI_GENERIC_PACKET_CONTROL0 bits for VPG generic packet 4 (dcn_4_1_0_sh_mask.h).
constexpr uint32_t kHdmiGeneric4Send        = (1u << 16); // HDMI_GENERIC4_SEND [16]
constexpr uint32_t kHdmiGeneric4Cont        = (1u << 17); // HDMI_GENERIC4_CONT [17]
constexpr uint32_t kHdmiGeneric4Mask        = kHdmiGeneric4Send | kHdmiGeneric4Cont;

// Sanity bounds for EDID VRR range validation (Hz).
constexpr uint32_t kVrrMinSaneHz            = 20u;
constexpr uint32_t kVrrMaxSaneHz            = 1000u;
constexpr uint32_t kVrrMinSpanHz            = 5u;

enum class VrrSource : uint32_t {
	None            = 0u,
	EdidRangeLimits = 1u,
	AmdFreeSyncVsdb = 2u,
	HdmiForumVsdb   = 3u,
};

struct VrrCaps {
	bool valid;
	bool supported;
	VrrSource source;
	uint32_t vMinHz;
	uint32_t vMaxHz;
	bool hasAmdVsdb;
	uint8_t amdVsdbVersion;
	uint8_t amdVsdbFlags;
	bool hasHdmiForumVrr;
	bool hasContinuousFreq;
	bool dpAdaptiveSyncCapable; // DPCD 0x0007 bit 6 (MSA_TIMING_PAR_IGNORE_EN)
};

struct VrrTimingBounds {
	bool valid;
	uint32_t nominalRefreshMilliHz;
	uint32_t effectiveMinHz;
	uint32_t effectiveMaxHz;
	uint32_t nominalVTotal;
	uint32_t vTotalMin;
	uint32_t vTotalMax;
	uint32_t vTotalMinReg;      // OTG_V_TOTAL_MIN (0-based: vTotalMin - 1)
	uint32_t vTotalMaxReg;      // OTG_V_TOTAL_MAX (0-based: vTotalMax - 1)
	uint32_t achievedMinMilliHz;
	uint32_t achievedMaxMilliHz;
	bool lfcEligible;           // effectiveMaxHz >= 2 * effectiveMinHz
};

inline bool vrrRangeSane(uint32_t minHz, uint32_t maxHz) {
	return minHz >= kVrrMinSaneHz && maxHz <= kVrrMaxSaneHz &&
	       maxHz > minHz && (maxHz - minHz) >= kVrrMinSpanHz;
}

inline const char *sourceName(VrrSource src) {
	switch (src) {
		case VrrSource::AmdFreeSyncVsdb: return "amd-freesync-vsdb";
		case VrrSource::HdmiForumVsdb:   return "hdmi-forum-vsdb";
		case VrrSource::EdidRangeLimits: return "edid-range-limits";
		default:                         return "none";
	}
}

// Parse EDID base block 0xFD Display Range Limits, CTA-861 AMD FreeSync VSDB (OUI 0x00001A),
// and CTA-861 HDMI Forum VSDB (OUI 0xC45DD8). Fails closed on null, truncated, or corrupt EDID.
inline bool parseEdidVrrCaps(const uint8_t *edid, size_t len, VrrCaps *out,
                             bool dpcdMsaTimingParIgnore = false) {
	if (!out) return false;
	*out = VrrCaps {};
	if (!edid || len < rdna4edidmodes::BlockSize || !rdna4edidmodes::baseBlockValid(edid)) {
		return false;
	}
	out->valid = true;
	out->dpAdaptiveSyncCapable = dpcdMsaTimingParIgnore;
	// EDID 1.4 Feature Support byte 24 bit 0 indicates continuous frequency display.
	out->hasContinuousFreq = (edid[24] & 0x01u) != 0u;

	// 1. Base block 0xFD Display Range Limits (supports EDID 1.4 byte-4 +255 Hz offsets).
	uint32_t rangeMinHz = 0u;
	uint32_t rangeMaxHz = 0u;
	rdna4edidmodes::Limits lim {};
	(void)rdna4edidmodes::parseBaseBlock(edid, nullptr, 0u, &lim);
	if (lim.valid) {
		const uint32_t mn = lim.minRefreshMilliHz / 1000u;
		const uint32_t mx = lim.maxRefreshMilliHz / 1000u;
		if (vrrRangeSane(mn, mx)) {
			rangeMinHz = mn;
			rangeMaxHz = mx;
		}
	}

	// 2. Scan all valid CTA-861 extension blocks for AMD FreeSync VSDB and HDMI Forum VSDB.
	uint32_t amdMinHz = 0u, amdMaxHz = 0u;
	uint32_t hfMinHz = 0u, hfMaxHz = 0u;
	size_t blockIndices[rdna4edidmodes::MaxBlocks] {};
	const size_t validBlocks = rdna4edidmodes::readExtensions(edid, len, blockIndices);

	for (size_t b = 1u; b < validBlocks; ++b) {
		const uint8_t *ext = edid + blockIndices[b] * rdna4edidmodes::BlockSize;
		if (ext[0] != 0x02u) continue; // CTA-861 extension only
		const size_t dtdStart = ext[2];
		if (dtdStart <= 4u || dtdStart > rdna4edidmodes::BlockSize - 1u) continue;
		size_t pos = 4u;
		while (pos < dtdStart) {
			const uint8_t hdr = ext[pos];
			const uint8_t tag = (hdr >> 5) & 0x07u;
			const size_t dbLen = hdr & 0x1fu;
			if (pos + 1u + dbLen > dtdStart) break;
			if (tag == 3u && dbLen >= 3u) { // Vendor-Specific Data Block
				const uint8_t *d = ext + pos + 1u;
				// AMD FreeSync VSDB: IEEE OUI 0x00001A (little-endian: 0x1A, 0x00, 0x00).
				if (d[0] == 0x1au && d[1] == 0x00u && d[2] == 0x00u && dbLen >= 7u) {
					const uint8_t ver = d[3];
					const uint8_t flags = d[4];
					const uint32_t mn = d[5];
					const uint32_t mx = d[6];
					if (ver >= 1u && vrrRangeSane(mn, mx)) {
						out->hasAmdVsdb = true;
						out->amdVsdbVersion = ver;
						out->amdVsdbFlags = flags;
						amdMinHz = mn;
						amdMaxHz = mx;
					}
				}
				// HDMI Forum VSDB (HDMI 2.1 VRR): IEEE OUI 0xC45DD8 (little-endian: 0xD8, 0x5D, 0xC4).
				if (d[0] == 0xd8u && d[1] == 0x5du && d[2] == 0xc4u && dbLen >= 10u) {
					const uint32_t vrrMin = d[8] & 0x3fu;
					const uint32_t vrrMax = ((static_cast<uint32_t>(d[8] & 0xc0u)) << 2) | d[9];
					if (vrrMin > 0u && vrrRangeSane(vrrMin, vrrMax)) {
						out->hasHdmiForumVrr = true;
						hfMinHz = vrrMin;
						hfMaxHz = vrrMax;
					}
				}
			}
			pos += 1u + dbLen;
		}
	}

	// Prioritize explicit VRR VSDBs over generic EDID 0xFD range limits.
	if (out->hasAmdVsdb) {
		out->supported = true;
		out->source = VrrSource::AmdFreeSyncVsdb;
		out->vMinHz = amdMinHz;
		out->vMaxHz = amdMaxHz;
	} else if (out->hasHdmiForumVrr) {
		out->supported = true;
		out->source = VrrSource::HdmiForumVsdb;
		out->vMinHz = hfMinHz;
		out->vMaxHz = hfMaxHz;
	} else if (rangeMinHz > 0u && rangeMaxHz > 0u &&
	           (out->hasContinuousFreq || out->dpAdaptiveSyncCapable)) {
		out->supported = true;
		out->source = VrrSource::EdidRangeLimits;
		out->vMinHz = rangeMinHz;
		out->vMaxHz = rangeMaxHz;
	}

	return true;
}

// Compute generic OTG_V_TOTAL_MIN / OTG_V_TOTAL_MAX integer bounds for any active display timing
// and monitor VRR range. Pure 64-bit integer arithmetic (zero floating point).
inline VrrTimingBounds computeVrrTimingBounds(const rdna4edidmodes::DetailedTiming &timing,
                                              const VrrCaps &caps) {
	VrrTimingBounds out {};
	if (!caps.valid || !caps.supported || !vrrRangeSane(caps.vMinHz, caps.vMaxHz)) return out;
	if (timing.interlaced || timing.pixelClockHz == 0ULL) return out;
	const uint64_t hTotal = timing.hTotal();
	const uint64_t vTotal = timing.vTotal();
	if (hTotal == 0ULL || vTotal < 2ULL || vTotal > kOtgVTotalMaxLines) return out;

	const uint32_t nomMilliHz = timing.refreshMilliHz();
	const uint32_t nomHz = (nomMilliHz + 500u) / 1000u;
	if (nomHz <= caps.vMinHz) return out;

	// Never exceed active mode's nominal refresh rate (vTotalMin must stay >= nominalVTotal).
	const uint32_t effMinHz = caps.vMinHz;
	const uint32_t effMaxHz = (caps.vMaxHz < nomHz) ? caps.vMaxHz : nomHz;
	if (!vrrRangeSane(effMinHz, effMaxHz)) return out;

	// vTotal = pixelClockHz / (hTotal * refreshHz).
	// For vTotalMin (fastest frame), round up and clamp >= nominal vTotal so active blanking never shrinks.
	const uint64_t denomMax = hTotal * static_cast<uint64_t>(effMaxHz);
	uint64_t vTotalMin64 = (timing.pixelClockHz + denomMax - 1ULL) / denomMax;
	if (vTotalMin64 < vTotal) vTotalMin64 = vTotal;
	if (vTotalMin64 > kOtgVTotalMaxLines) return out;

	// For vTotalMax (slowest frame), round down so we stay within monitor's minimum refresh rate,
	// and clamp to DCN 4.01 15-bit hardware ceiling (kOtgVTotalMaxLines = 32768 -> reg 0x7FFF).
	const uint64_t denomMin = hTotal * static_cast<uint64_t>(effMinHz);
	uint64_t vTotalMax64 = timing.pixelClockHz / denomMin;
	if (vTotalMax64 > kOtgVTotalMaxLines) vTotalMax64 = kOtgVTotalMaxLines;
	if (vTotalMax64 <= vTotalMin64) return out;

	auto milliHzForVTotal = [&](uint64_t vt) -> uint32_t {
		const uint64_t d = hTotal * vt;
		if (d == 0ULL) return 0u;
		const uint64_t q = timing.pixelClockHz / d;
		const uint64_t r = timing.pixelClockHz % d;
		return static_cast<uint32_t>(q * 1000ULL + ((r * 1000ULL + d / 2ULL) / d));
	};

	out.valid = true;
	out.nominalRefreshMilliHz = nomMilliHz;
	out.effectiveMinHz = effMinHz;
	out.effectiveMaxHz = effMaxHz;
	out.nominalVTotal = static_cast<uint32_t>(vTotal);
	out.vTotalMin = static_cast<uint32_t>(vTotalMin64);
	out.vTotalMax = static_cast<uint32_t>(vTotalMax64);
	out.vTotalMinReg = (out.vTotalMin - 1u) & kOtgVTotalRegMask;
	out.vTotalMaxReg = (out.vTotalMax - 1u) & kOtgVTotalRegMask;
	out.achievedMinMilliHz = milliHzForVTotal(vTotalMax64);
	out.achievedMaxMilliHz = milliHzForVTotal(vTotalMin64);
	out.lfcEligible = (effMaxHz >= effMinHz * 2u);
	return out;
}

// Pack 36-byte DP 1.4a / DP 2.0 Adaptive-Sync SDP (HB1 = 0x22, rev 2).
inline void packDpAdaptiveSyncSdp(const VrrTimingBounds &bounds, bool enabled, uint8_t out[36]) {
	if (!out) return;
	memset(out, 0, 36u);
	out[0] = 0x00u; // HB0: SDP ID
	out[1] = 0x22u; // HB1: DP_SDP_ADAPTIVE_SYNC
	out[2] = 0x02u; // HB2: Revision 2 (Adaptive-Sync SDP with target RR / operation mode)
	out[3] = 0x08u; // HB3: Payload length encoding (8 bytes DB0..DB7)
	const uint32_t vmin = bounds.valid ? bounds.vTotalMin : 0u;
	const uint32_t targetRr = bounds.valid ? bounds.effectiveMaxHz : 0u;
	out[4] = static_cast<uint8_t>(vmin & 0xffu);        // DB0: Min vTotal LSB
	out[5] = static_cast<uint8_t>((vmin >> 8) & 0xffu); // DB1: Min vTotal MSB
	out[6] = static_cast<uint8_t>(targetRr & 0xffu);    // DB2: Target RR LSB
	out[7] = static_cast<uint8_t>(((targetRr >> 8) & 0x03u) | (enabled ? (1u << 2) : 0u)); // DB3: RR MSB | mode
	out[8] = bounds.valid ? static_cast<uint8_t>(bounds.effectiveMinHz & 0xffu) : 0u; // DB4: Min RR hint
	out[9] = enabled ? 0x01u : 0x00u;                   // DB5: Operation mode (1=Adaptive-Sync active, 0=fixed)
}

// Pack 36-byte DP AMD FreeSync SPD InfoFrame SDP (VPG slot 4) or 31-byte HDMI SPD InfoFrame.
// AMD FreeSync SPD payload: IEEE OUI 0x00001A, flags (bit0=supported, bit1=enabled, bit2=active),
// minRefreshHz, maxRefreshHz.
inline void packFreeSyncSpdSdp(const VrrTimingBounds &bounds, bool supported, bool enabled,
                               bool active, uint8_t out[36]) {
	if (!out) return;
	memset(out, 0, 36u);
	const uint8_t flags = (supported ? 0x01u : 0x00u) |
	                      (enabled   ? 0x02u : 0x00u) |
	                      (active    ? 0x04u : 0x00u);
	const uint8_t minHz = bounds.valid ? static_cast<uint8_t>(bounds.effectiveMinHz & 0xffu) : 0u;
	const uint8_t maxHz = bounds.valid ? static_cast<uint8_t>(bounds.effectiveMaxHz & 0xffu) : 0u;

	out[0] = 0x00u; // HB0: SDP ID
	out[1] = 0x83u; // HB1: SPD InfoFrame SDP (0x80 | 0x03)
	out[2] = 0x1bu; // HB2: DP InfoFrame payload length
	out[3] = 0x44u; // HB3: DP 1.4 version (0x11 << 2)
	// DB0 = InfoFrame version (1), DB1 = payload length (9), DB2..4 = AMD OUI 0x00001A
	out[4]  = 0x01u;
	out[5]  = 0x09u;
	out[6]  = 0x1au;
	out[7]  = 0x00u;
	out[8]  = 0x00u;
	out[9]  = 0x00u; // Reserved
	out[10] = 0x00u; // Reserved
	out[11] = flags; // FreeSync supported / enabled / active
	out[12] = minHz;
	out[13] = maxHz;
}

inline void packHdmiFreeSyncSpd(const VrrTimingBounds &bounds, bool supported, bool enabled,
                                bool active, uint8_t out[36]) {
	if (!out) return;
	memset(out, 0, 36u);
	const uint8_t flags = (supported ? 0x01u : 0x00u) |
	                      (enabled   ? 0x02u : 0x00u) |
	                      (active    ? 0x04u : 0x00u);
	const uint8_t minHz = bounds.valid ? static_cast<uint8_t>(bounds.effectiveMinHz & 0xffu) : 0u;
	const uint8_t maxHz = bounds.valid ? static_cast<uint8_t>(bounds.effectiveMaxHz & 0xffu) : 0u;

	// HDMI Generic Packet format for VPG SRAM (HB0..HB2 + padding byte, then PB0=checksum + PB1..PB9).
	out[0] = 0x83u; // HB0: SPD InfoFrame type
	out[1] = 0x01u; // HB1: Version 1
	out[2] = 0x09u; // HB2: Length = 9
	out[3] = 0x00u; // HB3: reserved in VPG dword0
	// DB0 (out[4]) = checksum; DB1..DB3 = AMD OUI; DB6 = flags; DB7 = minHz; DB8 = maxHz.
	out[5]  = 0x1au;
	out[6]  = 0x00u;
	out[7]  = 0x00u;
	out[8]  = 0x00u;
	out[9]  = 0x00u;
	out[10] = flags;
	out[11] = minHz;
	out[12] = maxHz;

	uint32_t sum = out[0] + out[1] + out[2];
	for (size_t i = 5u; i <= 12u; ++i) sum += out[i];
	out[4] = static_cast<uint8_t>((256u - (sum & 0xffu)) & 0xffu);
}

struct VrrHwResult {
	bool ok;
	bool otgProgrammed;
	bool sdpUploaded;
	uint32_t otg;
	uint32_t dig;
};

// Program DCN 4.01 VPG Adaptive-Sync / FreeSync packets first, then OTG VRR timing bounds.
// Uploads VPG packets before enabling OTG DRR and rolls back OTG state on any mid-sequence failure
// so a partial failure never leaves live OTG DRR enabled.
inline VrrHwResult configureVrrHardware(const rdna4modeset::Hw &hw,
                                        const rdna4aux::ActiveOutput &out,
                                        const VrrTimingBounds &bounds,
                                        bool forceLockOnEvent = false) {
	VrrHwResult res {};
	if (!hw.rdSeg || !hw.wrSeg || !out.found || !bounds.valid ||
	    out.otg >= kMaxOtgInstances || out.dig >= kMaxDigInstances) {
		return res;
	}
	res.otg = out.otg;
	res.dig = out.dig;

	const uint32_t ob = out.otg * kSeg2OtgStride;
	const uint32_t db = out.dig * kSeg2DigStride;

	// 1. Upload VRR packets via VPG SRAM wake + conflict-checked write (slots 4 & 5) FIRST,
	// before modifying any OTG timing registers.
	if (out.isDp) {
		uint8_t fsPkt[36] {};
		uint8_t asPkt[36] {};
		packFreeSyncSpdSdp(bounds, /*supported=*/true, /*enabled=*/true, /*active=*/true, fsPkt);
		packDpAdaptiveSyncSdp(bounds, /*enabled=*/true, asPkt);

		if (!rdna4modeset::uploadVpgGenericPacket(hw, out.dig, kVpgSlotFreeSyncSpd, fsPkt)) return res;
		if (!rdna4modeset::uploadVpgGenericPacket(hw, out.dig, kVpgSlotDpAdaptiveSync, asPkt)) return res;
	} else {
		uint8_t hdmiFs[36] {};
		packHdmiFreeSyncSpd(bounds, /*supported=*/true, /*enabled=*/true, /*active=*/true, hdmiFs);
		if (!rdna4modeset::uploadVpgGenericPacket(hw, out.dig, kVpgSlotFreeSyncSpd, hdmiFs)) return res;
	}
	res.sdpUploaded = true;

	// 2. Snapshot prior OTG registers for rollback, then program OTG_V_TOTAL_MIN / MAX / CONTROL.
	const uint32_t prevMin  = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0VTotalMin + ob);
	const uint32_t prevMax  = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0VTotalMax + ob);
	const uint32_t ctrlPrev = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0VTotalControl + ob);
	if (prevMin == 0xffffffffu || prevMax == 0xffffffffu || ctrlPrev == 0xffffffffu) return res;

	auto rollbackOtg = [&]() {
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalControl + ob, ctrlPrev);
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalMin + ob, prevMin);
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalMax + ob, prevMax);
	};

	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalMin + ob, bounds.vTotalMinReg)) {
		rollbackOtg();
		return res;
	}
	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalMax + ob, bounds.vTotalMaxReg)) {
		rollbackOtg();
		return res;
	}
	const uint32_t ctrlNext = (ctrlPrev & ~kOtgVrrCtrlManagedMask) |
	                          kOtgVTotalMinSel | kOtgVTotalMaxSel |
	                          (forceLockOnEvent ? kOtgForceLockOnEvent : 0u);
	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalControl + ob, ctrlNext)) {
		rollbackOtg();
		return res;
	}

	// 3. Enable VRR packet transmission in DP_SEC_CNTL (GSP4/GSP5) or HDMI_GENERIC_PACKET_CONTROL0 (GSP4).
	if (out.isDp) {
		const uint32_t secPrev = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + db);
		if (secPrev == 0xffffffffu ||
		    !hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + db,
		              secPrev | kDpSecStreamEnable | kDpSecGsp4Enable | kDpSecGsp5Enable)) {
			rollbackOtg();
			return res;
		}
	} else {
		const uint32_t gen0Prev = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0HdmiGenPktCtrl0 + db);
		if (gen0Prev == 0xffffffffu ||
		    !hw.wrSeg(hw.cookie, 2u, kSeg2Dig0HdmiGenPktCtrl0 + db,
		              gen0Prev | kHdmiGeneric4Send | kHdmiGeneric4Cont)) {
			rollbackOtg();
			return res;
		}
	}

	res.otgProgrammed = true;
	res.ok = true;
	return res;
}

// Cleanly disable VRR on modeset, DPMS off, sleep, or driver stop:
// restores fixed OTG_V_TOTAL_MIN/MAX = nominal VTotal - 1, clears OTG_V_TOTAL_CONTROL DRR bits,
// and clears VRR packet enable bits without disturbing DSC PPS, HDR10, or Audio secondary packets.
inline bool disableVrrHardware(const rdna4modeset::Hw &hw,
                               const rdna4aux::ActiveOutput &out,
                               uint32_t nominalVTotal) {
	if (!hw.rdSeg || !hw.wrSeg || !out.found ||
	    out.otg >= kMaxOtgInstances || out.dig >= kMaxDigInstances) {
		return false;
	}
	const uint32_t ob = out.otg * kSeg2OtgStride;
	const uint32_t db = out.dig * kSeg2DigStride;
	bool ok = true;

	// Determine safe fixed vTotal (fall back to live OTG_V_TOTAL register if nominalVTotal == 0).
	uint32_t fixedReg = 0u;
	if (nominalVTotal >= 2u && nominalVTotal <= kOtgVTotalMaxLines) {
		fixedReg = (nominalVTotal - 1u) & kOtgVTotalRegMask;
	} else {
		const uint32_t curVt = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0VTotal + ob);
		if (curVt != 0xffffffffu) fixedReg = curVt & kOtgVTotalRegMask;
	}

	// 1. Clear OTG DRR selectors first, then restore fixed V_TOTAL_MIN / V_TOTAL_MAX.
	const uint32_t ctrlPrev = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0VTotalControl + ob);
	if (ctrlPrev != 0xffffffffu) {
		ok = hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalControl + ob,
		              ctrlPrev & ~kOtgVrrCtrlManagedMask) && ok;
	}
	if (fixedReg > 0u) {
		ok = hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalMin + ob, fixedReg) && ok;
		ok = hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalMax + ob, fixedReg) && ok;
	}

	// 2. Disable VRR packet transmission without touching DP_SEC_STREAM_ENABLE / HDR / Audio / DSC.
	if (out.isDp) {
		const uint32_t secPrev = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + db);
		if (secPrev != 0xffffffffu) {
			ok = hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + db, secPrev & ~kDpSecVrrBitsMask) && ok;
		}
	} else {
		const uint32_t gen0Prev = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0HdmiGenPktCtrl0 + db);
		if (gen0Prev != 0xffffffffu) {
			ok = hw.wrSeg(hw.cookie, 2u, kSeg2Dig0HdmiGenPktCtrl0 + db,
			              gen0Prev & ~kHdmiGeneric4Mask) && ok;
		}
	}
	return ok;
}

}  // namespace rdna4vrr
