// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn_dp_dual_mode_pure.h: Freestanding VESA DisplayPort Dual-Mode Standard (DP++)
// v1.1 Type-1 and Type-2 passive adapter detection, TMDS output enable (TMDS_OEN),
// TMDS clock ceiling clamping, and HDMI 2.1 FRL exclusion policy.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace rdna4dppp {

// VESA DisplayPort Dual-Mode Standard v1.1 I2C slave address & register map.
// Verified against Linux drivers/gpu/drm/display/drm_dp_dual_mode_helper.h/.c.
constexpr uint8_t  kI2cSlaveAddr7       = 0x40u;
constexpr uint8_t  kI2cWireAddrW        = 0x80u;
constexpr uint8_t  kI2cWireAddrR        = 0x81u;

constexpr uint8_t  kRegHdmiId           = 0x00u; // 0x00..0x0F: "DP-HDMI ADAPTOR\x04"
constexpr uint32_t kHdmiIdLen           = 16u;
constexpr uint8_t  kRegAdapterId        = 0x10u; // [7:4]=type (0xA0=Type2), [2:0]=rev (0x00=Type2 rev)
constexpr uint8_t  kRegIeeeOui          = 0x11u; // 0x11..0x13
constexpr uint8_t  kRegDeviceId         = 0x14u; // 0x14..0x19
constexpr uint8_t  kRegHwRev            = 0x1Au;
constexpr uint8_t  kRegFwMajor          = 0x1Bu;
constexpr uint8_t  kRegFwMinor          = 0x1Cu;
constexpr uint8_t  kRegMaxTmdsClock     = 0x1Du; // Units of 2.5 MHz (Type 2 only)
constexpr uint8_t  kRegI2cSpeedCap      = 0x1Eu;
constexpr uint8_t  kRegTmdsOen          = 0x20u; // Bit 0: 0 = enabled, 1 = disabled (Type 2 only)
constexpr uint32_t kRegDumpLen          = 0x21u; // 33 bytes (0x00..0x20) read from offset 0x00

constexpr uint8_t  kAdapterTypeMask     = 0xF0u;
constexpr uint8_t  kAdapterType2        = 0xA0u;
constexpr uint8_t  kAdapterRevMask      = 0x07u;
constexpr uint8_t  kAdapterRevType2     = 0x00u;
constexpr uint8_t  kAdapterHasDpcdBit   = 0x08u; // LSPCON extension
constexpr uint8_t  kTmdsOenDisableBit   = 0x01u;

constexpr uint32_t kType1MaxTmdsKhz     = 165000u; // Single-link DVI / Type-1 DP++ ceiling
constexpr uint32_t kType2DefaultTmdsKhz = 300000u; // VESA DP++ v1.1 Type-2 default when reg == 0
constexpr uint32_t kMaxSafeTmdsKhz      = 600000u; // HDMI 2.0 TMDS ceiling
constexpr uint32_t kTmdsUnitKhz         = 2500u;   // 2.5 MHz per unit in reg 0x1D
constexpr uint32_t kTmdsOenRetries      = 3u;

enum class DpDualModeType : uint8_t {
	None               = 0u, // Native HDMI/DVI port (no DP++ adapter)
	UnknownLegacyType1 = 1u, // DP connector fell back to I2C EDID; I2C 0x40 NACKed (legacy Type-1 dongle)
	Type1Dvi           = 2u, // Type-1 DVI passive adapter (max 165 MHz, DVI only)
	Type1Hdmi          = 3u, // Type-1 HDMI passive adapter (max 165 MHz, HDMI 1.x TMDS)
	Type2Dvi           = 4u, // Type-2 DVI passive adapter (honor 0x1D, DVI only)
	Type2Hdmi          = 5u, // Type-2 HDMI passive adapter (honor 0x1D, typically 300 MHz, TMDS only)
	Lspcon             = 6u, // Type-2 + DPCD LSPCON adapter (treat conservatively as TMDS-only on I2C fallback)
};

struct DpDualModeCaps {
	bool           detected { false };         // True when I2C 0x40 ACKed with valid DP++ ID (or DP fallback matched)
	bool           passiveDpPlus { false };    // True when passive DP++ constraints (TMDS cap + FRL ban) apply
	bool           i2cAcked { false };         // True when slave 0x40 responded to I2C read
	bool           signatureMatched { false }; // True when 0x00..0x0F == "DP-HDMI ADAPTOR\x04"
	DpDualModeType type { DpDualModeType::None };
	uint32_t       maxTmdsClockKhz { 0u };     // 0 when None; 165000 for Type 1; <= 600000 for Type 2
	bool           forceDvi { false };         // True for Type1Dvi / Type2Dvi (disable HDMI packets/audio)
	bool           tmdsOenWasDisabled { false };
	bool           tmdsOenEnabled { false };
	uint8_t        rawAdapterId { 0u };
	uint8_t        rawMaxTmdsReg { 0u };
	uint8_t        rawTmdsOen { 0u };
};

inline const char *dual_mode_type_name(DpDualModeType t) {
	switch (t) {
		case DpDualModeType::None:               return "none";
		case DpDualModeType::UnknownLegacyType1: return "legacy-type1";
		case DpDualModeType::Type1Dvi:           return "type1-dvi";
		case DpDualModeType::Type1Hdmi:          return "type1-hdmi";
		case DpDualModeType::Type2Dvi:           return "type2-dvi";
		case DpDualModeType::Type2Hdmi:          return "type2-hdmi";
		case DpDualModeType::Lspcon:             return "lspcon";
		default:                                 return "unknown";
	}
}

inline bool is_hdmi_adaptor_signature(const uint8_t bytes[kHdmiIdLen]) {
	if (!bytes) return false;
	static constexpr uint8_t kSig[kHdmiIdLen] = {
		'D', 'P', '-', 'H', 'D', 'M', 'I', ' ',
		'A', 'D', 'A', 'P', 'T', 'O', 'R', 0x04u,
	};
	for (uint32_t i = 0u; i < kHdmiIdLen; ++i) {
		if (bytes[i] != kSig[i]) return false;
	}
	return true;
}

inline bool is_type2_adapter_id(uint8_t adapterId) {
	return adapterId == static_cast<uint8_t>(kAdapterType2 | kAdapterRevType2);
}

inline bool is_lspcon_adapter_id(uint8_t adapterId) {
	return adapterId == static_cast<uint8_t>(kAdapterType2 | kAdapterHasDpcdBit);
}

inline bool is_type2_family(DpDualModeType t) {
	return t == DpDualModeType::Type2Dvi ||
	       t == DpDualModeType::Type2Hdmi ||
	       t == DpDualModeType::Lspcon;
}

// Compute safe Type-2 adapter TMDS ceiling from register 0x1D (2.5 MHz units):
//   - 0x00 -> 300 MHz (VESA Type-2 default when register omitted/zero)
//   - 0xFF -> 165 MHz (unprogrammed EEPROM/pull-up guard, fail conservatively)
//   - otherwise raw * 2500 kHz, clamped to [165000, 600000] kHz.
inline uint32_t decode_type2_max_tmds_khz(uint8_t rawReg) {
	if (rawReg == 0x00u) return kType2DefaultTmdsKhz;
	if (rawReg == 0xFFu) return kType1MaxTmdsKhz;
	uint32_t khz = static_cast<uint32_t>(rawReg) * kTmdsUnitKhz;
	if (khz < kType1MaxTmdsKhz) khz = kType1MaxTmdsKhz;
	if (khz > kMaxSafeTmdsKhz) khz = kMaxSafeTmdsKhz;
	return khz;
}

// Build conservative Type-1 fallback caps when a DisplayPort connector fell back from
// failed AUX to I2C EDID and slave 0x40 NACKed (legacy Type-1 passive dongle without
// dual-mode ID registers). Preserves sink HDMI capability (from EDID) while strictly
// capping TMDS to 165 MHz and disabling HDMI 2.1 FRL.
inline DpDualModeCaps make_legacy_type1_fallback() {
	DpDualModeCaps c {};
	c.detected = true;
	c.passiveDpPlus = true;
	c.i2cAcked = false;
	c.signatureMatched = false;
	c.type = DpDualModeType::UnknownLegacyType1;
	c.maxTmdsClockKhz = kType1MaxTmdsKhz;
	c.forceDvi = false;
	c.tmdsOenWasDisabled = false;
	c.tmdsOenEnabled = true;
	return c;
}

// Parse a 33-byte register dump (0x00..0x20) read from I2C address 0x40.
// When `isDpFallback` is false (probing a port that may be native HDMI), require the
// 16-byte "DP-HDMI ADAPTOR\x04" signature before classifying as passive DP++ so an
// unrelated I2C peripheral at 0x40 on a native HDMI bus can never throttle native HDMI.
inline DpDualModeCaps parse_dp_dual_mode_regs(const uint8_t regs[kRegDumpLen],
                                              size_t regLen,
                                              bool isDpFallback) {
	DpDualModeCaps c {};
	if (!regs || regLen < kHdmiIdLen) {
		return isDpFallback ? make_legacy_type1_fallback() : c;
	}
	c.i2cAcked = true;
	const bool sigOk = is_hdmi_adaptor_signature(regs);
	c.signatureMatched = sigOk;

	if (!sigOk && !isDpFallback) {
		// Native HDMI/DVI probe saw non-DP++ bytes at 0x40: do not misclassify as DP++.
		return c;
	}

	const bool haveAdapterId = (regLen > kRegAdapterId);
	const bool haveMaxTmds   = (regLen > kRegMaxTmdsClock);
	const bool haveTmdsOen   = (regLen > kRegTmdsOen);
	c.rawAdapterId  = haveAdapterId ? regs[kRegAdapterId] : 0x00u;
	c.rawMaxTmdsReg = haveMaxTmds ? regs[kRegMaxTmdsClock] : 0x00u;
	c.rawTmdsOen    = haveTmdsOen ? regs[kRegTmdsOen] : 0x00u;

	c.detected = true;
	c.passiveDpPlus = true;

	if (haveAdapterId && sigOk && is_lspcon_adapter_id(c.rawAdapterId)) {
		c.type = DpDualModeType::Lspcon;
		c.maxTmdsClockKhz = haveMaxTmds ? decode_type2_max_tmds_khz(c.rawMaxTmdsReg) : kType2DefaultTmdsKhz;
		c.forceDvi = false;
	} else if (haveAdapterId && is_type2_adapter_id(c.rawAdapterId)) {
		c.type = sigOk ? DpDualModeType::Type2Hdmi : DpDualModeType::Type2Dvi;
		c.maxTmdsClockKhz = haveMaxTmds ? decode_type2_max_tmds_khz(c.rawMaxTmdsReg) : kType2DefaultTmdsKhz;
		c.forceDvi = !sigOk;
	} else {
		// Type 1 (adapterId == 0x00, 0xFF, or unrecognized non-Type-2): strictly 165 MHz cap.
		c.type = sigOk ? DpDualModeType::Type1Hdmi : DpDualModeType::Type1Dvi;
		c.maxTmdsClockKhz = kType1MaxTmdsKhz;
		c.forceDvi = !sigOk;
	}

	if (is_type2_family(c.type) && haveTmdsOen) {
		c.tmdsOenWasDisabled = (c.rawTmdsOen & kTmdsOenDisableBit) != 0u;
		c.tmdsOenEnabled = !c.tmdsOenWasDisabled;
	} else {
		c.tmdsOenWasDisabled = false;
		c.tmdsOenEnabled = true;
	}
	return c;
}

// Injectable I2C bus callbacks for probing I2C slave 0x40 (always reading from offset 0x00
// so adapters without sub-addressing work reliably, matching Linux drm_dp_dual_mode_read).
struct DualModeIo {
	void *cookie { nullptr };
	bool (*readFromZero)(void *cookie, uint32_t ddcLine, uint8_t *dst, uint32_t len) { nullptr };
	bool (*writeReg)(void *cookie, uint32_t ddcLine, uint8_t regOff, uint8_t val) { nullptr };
};

// Probe DP++ adapter at I2C 0x40 on `ddcLine`.
//   - On Type 2 adapters whose TMDS output buffer is disabled (reg 0x20 bit 0 == 1),
//     writes 0x00 to reg 0x20 with readback verification (up to 3 retries).
//   - On NACK: returns make_legacy_type1_fallback() if `isDpFallback == true`, or
//     DpDualModeCaps{None} if `isDpFallback == false` (native HDMI untouched).
inline DpDualModeCaps probe_dp_dual_mode(const DualModeIo &io,
                                         uint32_t ddcLine,
                                         bool isDpFallback) {
	if (!io.readFromZero) {
		return isDpFallback ? make_legacy_type1_fallback() : DpDualModeCaps {};
	}

	uint8_t regs[kRegDumpLen] {};
	bool readOk = io.readFromZero(io.cookie, ddcLine, regs, kRegDumpLen);
	size_t readLen = readOk ? kRegDumpLen : 0u;
	if (!readOk) {
		// Some Type-1 HDMI dongles only implement 0x00..0x0F (16 bytes) and NACK >= 0x10.
		if (io.readFromZero(io.cookie, ddcLine, regs, kHdmiIdLen)) {
			readOk = true;
			readLen = kHdmiIdLen;
		}
	}
	if (!readOk) {
		return isDpFallback ? make_legacy_type1_fallback() : DpDualModeCaps {};
	}

	DpDualModeCaps caps = parse_dp_dual_mode_regs(regs, readLen, isDpFallback);
	if (caps.passiveDpPlus && is_type2_family(caps.type) &&
	    caps.tmdsOenWasDisabled && io.writeReg) {
		const uint8_t nextOen = static_cast<uint8_t>(caps.rawTmdsOen & ~kTmdsOenDisableBit);
		for (uint32_t attempt = 0u; attempt < kTmdsOenRetries; ++attempt) {
			if (!io.writeReg(io.cookie, ddcLine, kRegTmdsOen, nextOen)) {
				break;
			}
			uint8_t verify[kRegDumpLen] {};
			if (io.readFromZero(io.cookie, ddcLine, verify, kRegDumpLen) &&
			    (verify[kRegTmdsOen] & kTmdsOenDisableBit) == 0u) {
				caps.rawTmdsOen = verify[kRegTmdsOen];
				caps.tmdsOenEnabled = true;
				break;
			}
		}
	}
	return caps;
}

// Apply detected passive DP++ adapter limits to an HdmiSinkCaps-like struct.
// Clamps maxTmdsClockKhz to the adapter ceiling, clears HDMI 2.1 FRL + DSC capabilities
// (passive DP++ bridges are TMDS-only), and forces DVI mode on Type-1/Type-2 DVI dongles.
template <typename HdmiCapsT>
inline void apply_dp_dual_mode_to_hdmi_caps(HdmiCapsT *caps, const DpDualModeCaps &dm) {
	if (!caps || !dm.passiveDpPlus) return;
	caps->passiveDpPlus = true;
	caps->dpDualModeType = static_cast<uint8_t>(dm.type);
	caps->dpDualModeMaxTmdsKhz = dm.maxTmdsClockKhz;
	if (dm.maxTmdsClockKhz > 0u) {
		if (caps->maxTmdsClockKhz == 0u || caps->maxTmdsClockKhz > dm.maxTmdsClockKhz) {
			caps->maxTmdsClockKhz = dm.maxTmdsClockKhz;
		}
	}
	// Passive DP++ adapters are TMDS level-shifters and cannot carry HDMI 2.1 FRL.
	caps->maxFrlRateCode = 0u;
	caps->dsc12Supported = false;
	caps->dscMaxFrlRateCode = 0u;
	caps->dscMaxSlicesCode = 0u;
	caps->dscTotalChunkKBytes = 0u;
	caps->dscTotalChunkKBytesValid = false;
	if (dm.forceDvi) {
		caps->isHdmi = false;
	}
}

} // namespace rdna4dppp
