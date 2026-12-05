// primary_fb_pure.h — mode, pixel-format, DDC, and aperture helpers for GarnetPrimaryFramebuffer.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "dcn41_gamma_pure.h"
#include "display_state_pure.h"
#include "edid_modes_pure.h"

namespace rdna4fbprimary {

struct ModeTable {
	rdna4edidmodes::ModeList list;
	uint32_t activeModeId;
	uint32_t consoleWidth;
	uint32_t consoleHeight;
	uint32_t consoleRowBytes;
	uint16_t imageWidthMm;
	uint16_t imageHeightMm;
	bool fromEdid;
};

struct ModeInfoSummary {
	uint32_t nominalWidth;
	uint32_t nominalHeight;
	uint32_t refreshFixed16_16;
	uint32_t maxDepthIndex;
	uint32_t flags;
	uint16_t imageWidthMm;
	uint16_t imageHeightMm;
};

struct PixelSpec {
	uint32_t bytesPerRow;
	uint32_t bytesPerPlane;
	uint32_t bitsPerPixel;
	uint32_t pixelType;
	uint32_t componentCount;
	uint32_t bitsPerComponent;
	uint32_t componentMasks[3];
	char pixelFormat[64];
	uint32_t activeWidth;
	uint32_t activeHeight;
};

struct TimingSpec {
	uint64_t pixelClockHz;
	uint32_t hActive;
	uint32_t hBlank;
	uint32_t hSyncOffset;
	uint32_t hSyncWidth;
	uint32_t vActive;
	uint32_t vBlank;
	uint32_t vSyncOffset;
	uint32_t vSyncWidth;
	bool hPositive;
	bool vPositive;
};

struct TimingColorInfo {
	uint16_t pixelEncoding;
	uint16_t bitsPerColorComponent;
	uint16_t colorimetry;
	uint16_t dynamicRange;
};

struct PlaneFormatSpec {
	uint32_t hubpFmt;
	uint32_t cnvcFmt;
	bool is2bit;
};

// IOFramebuffer gamma contract read by IOFramebuffer::start() and CoreDisplay:
// raw 16-bit RGB samples, one entry per DCN PWL knot, no legacy GammaTbl header,
// and a neutral 16.16 per-channel scale until WindowServer programs one.
struct GammaPublication {
	uint32_t dataWidthBits;
	uint32_t entryCount;
	uint32_t headerBytes;
	uint32_t scaleOneQ16;
};

constexpr GammaPublication gammaPublication() {
	return { DCN41_GAMMA_IOFB_WIDTH_BITS, DCN41_GAMMA_IOFB_ENTRY_COUNT,
	         DCN41_GAMMA_IOFB_HEADER_BYTES, DCN41_GAMMA_IOFB_SCALE_ONE_Q16 };
}

// Exact IOGraphicsTypes.h pixel format strings: IO32BitDirectPixels (depth 0) and kIO30BitDirectPixels (depth 1).
inline constexpr char kPixelFmt32[] = "--------RRRRRRRRGGGGGGGGBBBBBBBB";
inline constexpr char kPixelFmt30[] = "--RRRRRRRRRRGGGGGGGGGGBBBBBBBBBB";

inline const char *pixelFormatsList(bool allow30) {
	static constexpr char kOnly32[] = "--------RRRRRRRRGGGGGGGGBBBBBBBB\0";
	static constexpr char kWith30[] =
	    "--------RRRRRRRRGGGGGGGGBBBBBBBB\0--RRRRRRRRRRGGGGGGGGGGBBBBBBBBBB\0";
	return allow30 ? kWith30 : kOnly32;
}

inline uint64_t consolePhysicalAddress(uint64_t baseAddress) {
	return baseAddress & ~3ull;
}

// Boot-arg `garnet-synth-modes` (default ON unless explicitly set to 0):
// when disabled, only explicit EDID/CTA/DisplayID timings are exposed.
constexpr bool synth_modes_enabled(bool present, uint32_t value) {
	return !present || value != 0u;
}

// Boot-arg `garnet-linkbpc` (default 10; 8 restores 8 bpc kill-switch, 12 opts into 12 bpc).
constexpr uint8_t link_bpc_cap(bool present, uint32_t value) {
	if (!present) return 10u;
	if (value <= 8u) return 8u;
	if (value >= 12u) return 12u;
	return 10u;
}

// Boot-arg `garnet-fb30` (default OFF until paired with 30-bit Metal scanout classify).
constexpr bool fb30_enabled(bool present, uint32_t value) {
	return present && value != 0u;
}

// Boot-arg `garnet-hdradv` (default OFF: opt-in IOFBTimingRange + 'hdrm' acceptance).
constexpr bool hdradv_enabled(bool present, uint32_t value) {
	return present && value != 0u;
}

// Boot-arg `garnet-hdr10` (default OFF: opt-in DCN VSC rev5 + HDR Static Metadata SDP signaling).
constexpr bool hdr10_enabled(bool present, uint32_t value) {
	return present && value != 0u;
}

// Expose depth index 1 (ARGB2101010) only when gated on and both sink and live/upgradable link carry >=10 bpc.
constexpr bool fb30_allowed(bool gateOn, uint8_t sinkMaxBpc, uint8_t linkBpc) {
	return gateOn && sinkMaxBpc >= 10u && linkBpc >= 10u;
}

// On DP outputs where modeset can upgrade the link from GOP 8 bpc up to linkBpcCap,
// use linkBpcCap so 30-bit depth is advertised before the first 10-bit modeset.
constexpr uint8_t effective30BitLinkBpc(bool canUpgradeDpLink, uint8_t activeLinkBpc, uint8_t linkBpcCap) {
	if (canUpgradeDpLink) return linkBpcCap;
	return (activeLinkBpc < linkBpcCap) ? activeLinkBpc : linkBpcCap;
}

// Exact-size validation for privileged OSData HDR static metadata ("Garnet,HdrMetaV1", 64-byte IOFBHDRMetaDataV1).
enum class HdrMetaPayloadAction : uint8_t {
	Invalid = 0,
	Clear   = 1,
	Apply   = 2,
};

constexpr HdrMetaPayloadAction classifyHdrMetaPayload(bool isData, size_t dataLen, bool isBoolFalse) {
	if (isBoolFalse) return HdrMetaPayloadAction::Clear;
	if (!isData) return HdrMetaPayloadAction::Invalid;
	if (dataLen == 0u) return HdrMetaPayloadAction::Clear;
	if (dataLen == 64u) return HdrMetaPayloadAction::Apply;
	return HdrMetaPayloadAction::Invalid;
}

// All preconditions required to drive live DP 1.4 HDR10 signaling (PQ + optional VSC BT.2020).
constexpr bool hdr10_preconditions_met(bool hdr10Gate, const rdna4edidmodes::CtaColorCaps &cta,
                                       uint8_t linkBpc, int32_t depth, bool hdrRequested) {
	return hdr10Gate && ((cta.eotfMask & 0x04u) != 0u) && linkBpc >= 10u && depth == 1 && hdrRequested;
}

inline bool planeFormatForDepth(int32_t depth, PlaneFormatSpec *out) {
	if (!out) return false;
	if (depth == 0) {
		*out = PlaneFormatSpec { 8u, 8u, false };
		return true;
	}
	if (depth == 1) {
		*out = PlaneFormatSpec { 10u, 10u, true };
		return true;
	}
	return false;
}

// IODetailedTimingInformationV2 color fields matching IOGraphicsTypes.h enums.
constexpr TimingColorInfo timingColorInfoForBpc(uint8_t bpc, bool hdrActive = false) {
	const uint16_t bpcMask = (bpc >= 12u) ? 0x0008u
	                       : (bpc >= 10u) ? 0x0004u
	                       : (bpc <= 6u)  ? 0x0001u
	                                      : 0x0002u;
	return TimingColorInfo {
		0x0001u,                                 // kIOPixelEncodingRGB444
		bpcMask,
		hdrActive ? uint16_t(0x0100u) : uint16_t(0x0002u), // kIOColorimetryBT2020 : kIOColorimetrysRGB
		hdrActive ? uint16_t(0x0002u) : uint16_t(0x0001u), // kIODynamicRangeHDR10 : kIODynamicRangeSDR
	};
}

// Pure capability masks for IODisplayTimingRangeV2 ("IOFBTimingRange") matching IOGraphicsTypes.h.
struct TimingRangeCaps {
	uint16_t supportedPixelEncoding;
	uint16_t supportedBitsPerColorComponent;
	uint16_t supportedColorimetryModes;
	uint16_t supportedDynamicRangeModes;
	uint64_t maxPixelClockHz;
	uint64_t maxBandwidthBps;
};

inline TimingRangeCaps buildTimingRangeCaps(uint8_t sinkMaxBpc, uint8_t linkBpcCap,
                                            const rdna4edidmodes::CtaColorCaps &cta,
                                            uint64_t maxPixelClockHz, uint64_t maxBandwidthBps) {
	const uint8_t effBpc = (sinkMaxBpc < linkBpcCap) ? sinkMaxBpc : linkBpcCap;
	uint16_t bpcMask = 0x0002u; // kIORangeBitsPerColorComponent8
	if (effBpc >= 10u) bpcMask |= 0x0004u; // kIORangeBitsPerColorComponent10
	if (effBpc >= 12u) bpcMask |= 0x0008u; // kIORangeBitsPerColorComponent12
	uint16_t colorMask = 0x0002u; // kIORangeColorimetrysRGB
	if (cta.bt2020rgb) colorMask |= 0x0100u; // kIORangeColorimetryBT2020
	uint16_t dynMask = 0x0001u; // kIORangeDynamicRangeSDR
	if ((cta.eotfMask & 0x04u) != 0u) dynMask |= 0x0002u; // kIORangeDynamicRangeHDR10
	return TimingRangeCaps {
		0x0001u, // kIORangePixelEncodingRGB444
		bpcMask,
		colorMask,
		dynMask,
		maxPixelClockHz,
		maxBandwidthBps,
	};
}

// ---- Behavior-neutral telemetry rings (exported read-only as Garnet,FbAttrSeen / Garnet,AgdcSeen) ----
struct FbAttrRecord {
	uint8_t op;       // 'G'=getAttr, 'S'=setAttr, 'g'=getConnAttr, 's'=setConnAttr
	uint32_t selector;
	uint32_t count;
	uint64_t lastValue;
};

struct FbTimingColorRecord {
	uint8_t op; // 'V'=validateDetailedTiming, 'D'=setDetailedTimings
	uint16_t pixelEncoding;
	uint16_t bpc;
	uint16_t colorimetry;
	uint16_t dynamicRange;
	uint32_t width;
	uint32_t height;
	uint32_t pclkKhz;
	uint32_t count;
};

struct FbGammaRecord {
	uint32_t calls;
	uint32_t channelCount;
	uint32_t dataCount;
	uint32_t dataWidth;
	uint32_t firstSample;
	uint32_t lastSample;
	bool syncToVbl;
};

struct FbTelemetryState {
	static constexpr size_t kMaxAttrs = 32u;
	static constexpr size_t kMaxTimings = 8u;
	FbAttrRecord attrs[kMaxAttrs];
	size_t attrCount;
	size_t attrNext;
	uint32_t hdrmCount;
	bool hdrmValid;
	FbTimingColorRecord timings[kMaxTimings];
	size_t timingCount;
	size_t timingNext;
	FbGammaRecord gamma;
};

inline void fbTelemetryRecordAttr(FbTelemetryState &s, uint8_t op, uint32_t selector, uint64_t value) {
	for (size_t i = 0u; i < s.attrCount; ++i) {
		if (s.attrs[i].op == op && s.attrs[i].selector == selector) {
			++s.attrs[i].count;
			s.attrs[i].lastValue = value;
			return;
		}
	}
	const size_t idx = (s.attrCount < FbTelemetryState::kMaxAttrs) ? s.attrCount++ : s.attrNext;
	s.attrs[idx] = FbAttrRecord { op, selector, 1u, value };
	s.attrNext = (idx + 1u) % FbTelemetryState::kMaxAttrs;
}

inline void fbTelemetryRecordHdrm(FbTelemetryState &s, bool validatedV1) {
	++s.hdrmCount;
	if (validatedV1) s.hdrmValid = true;
}

inline void fbTelemetryRecordTiming(FbTelemetryState &s, uint8_t op, uint32_t w, uint32_t h,
                                    uint32_t pclkKhz, uint16_t enc, uint16_t bpc,
                                    uint16_t colorim, uint16_t dynRange) {
	for (size_t i = 0u; i < s.timingCount; ++i) {
		auto &r = s.timings[i];
		if (r.op == op && r.width == w && r.height == h && r.pixelEncoding == enc &&
		    r.bpc == bpc && r.colorimetry == colorim && r.dynamicRange == dynRange) {
			++r.count;
			r.pclkKhz = pclkKhz;
			return;
		}
	}
	const size_t idx = (s.timingCount < FbTelemetryState::kMaxTimings) ? s.timingCount++ : s.timingNext;
	s.timings[idx] = FbTimingColorRecord { op, enc, bpc, colorim, dynRange, w, h, pclkKhz, 1u };
	s.timingNext = (idx + 1u) % FbTelemetryState::kMaxTimings;
}

inline void fbTelemetryRecordGamma(FbTelemetryState &s, uint32_t channels, uint32_t count,
                                   uint32_t width, bool syncToVbl, uint32_t firstSample,
                                   uint32_t lastSample) {
	++s.gamma.calls;
	s.gamma.channelCount = channels;
	s.gamma.dataCount = count;
	s.gamma.dataWidth = width;
	s.gamma.syncToVbl = syncToVbl;
	s.gamma.firstSample = firstSample;
	s.gamma.lastSample = lastSample;
}

struct AgdcUnknownRecord {
	uint32_t cmd;
	uint32_t count;
	uint32_t inSize;
	uint32_t outSize;
	uint8_t inHead[16];
	uint8_t inHeadLen;
};

struct AgdcUnknownRing {
	static constexpr size_t kMaxEntries = 16u;
	AgdcUnknownRecord entries[kMaxEntries];
	size_t count;
	size_t next;
};

inline void agdcRecordUnknown(AgdcUnknownRing &r, uint32_t cmd, uint32_t inSize, uint32_t outSize,
                              const uint8_t *inBytes, size_t inAvail) {
	const size_t copyLen = (inBytes && inAvail > 0u) ? ((inAvail < 16u) ? inAvail : 16u) : 0u;
	for (size_t i = 0u; i < r.count; ++i) {
		if (r.entries[i].cmd == cmd) {
			++r.entries[i].count;
			r.entries[i].inSize = inSize;
			r.entries[i].outSize = outSize;
			r.entries[i].inHeadLen = static_cast<uint8_t>(copyLen);
			if (copyLen) memcpy(r.entries[i].inHead, inBytes, copyLen);
			return;
		}
	}
	const size_t idx = (r.count < AgdcUnknownRing::kMaxEntries) ? r.count++ : r.next;
	AgdcUnknownRecord rec {};
	rec.cmd = cmd;
	rec.count = 1u;
	rec.inSize = inSize;
	rec.outSize = outSize;
	rec.inHeadLen = static_cast<uint8_t>(copyLen);
	if (copyLen) memcpy(rec.inHead, inBytes, copyLen);
	r.entries[idx] = rec;
	r.next = (idx + 1u) % AgdcUnknownRing::kMaxEntries;
}

namespace detail {
inline void appendChar(char *buf, size_t cap, size_t &pos, char c) {
	if (pos + 1u < cap) buf[pos++] = c;
}
inline void appendStr(char *buf, size_t cap, size_t &pos, const char *s) {
	while (s && *s && pos + 1u < cap) buf[pos++] = *s++;
}
inline void appendHex(char *buf, size_t cap, size_t &pos, uint64_t v, unsigned digits) {
	static constexpr char kHex[] = "0123456789abcdef";
	for (unsigned i = digits; i > 0u; --i) {
		appendChar(buf, cap, pos, kHex[(v >> ((i - 1u) * 4u)) & 0xfu]);
	}
}
inline void appendDec(char *buf, size_t cap, size_t &pos, uint64_t v) {
	char tmp[24];
	size_t n = 0u;
	do {
		tmp[n++] = static_cast<char>('0' + (v % 10u));
		v /= 10u;
	} while (v > 0u && n < sizeof(tmp));
	while (n > 0u) appendChar(buf, cap, pos, tmp[--n]);
}
inline void append4cc(char *buf, size_t cap, size_t &pos, uint32_t sel) {
	bool printable = true;
	char cc[4];
	for (int i = 0; i < 4; ++i) {
		const unsigned char c = static_cast<unsigned char>((sel >> (24 - i * 8)) & 0xffu);
		if (c < 0x20u || c > 0x7eu) printable = false;
		cc[i] = static_cast<char>(c);
	}
	if (printable) {
		appendChar(buf, cap, pos, '\'');
		for (int i = 0; i < 4; ++i) appendChar(buf, cap, pos, cc[i]);
		appendChar(buf, cap, pos, '\'');
	} else {
		appendStr(buf, cap, pos, "0x");
		appendHex(buf, cap, pos, sel, 8u);
	}
}
} // namespace detail

inline size_t formatFbAttrSeen(const FbTelemetryState &s, char *buf, size_t cap) {
	if (!buf || cap == 0u) return 0u;
	size_t pos = 0u;
	detail::appendStr(buf, cap, pos, "attrs=");
	for (size_t i = 0u; i < s.attrCount; ++i) {
		if (i > 0u) detail::appendChar(buf, cap, pos, ',');
		detail::appendChar(buf, cap, pos, static_cast<char>(s.attrs[i].op));
		detail::appendChar(buf, cap, pos, ':');
		detail::append4cc(buf, cap, pos, s.attrs[i].selector);
		detail::appendChar(buf, cap, pos, 'x');
		detail::appendDec(buf, cap, pos, s.attrs[i].count);
	}
	if (s.timingCount > 0u) {
		detail::appendStr(buf, cap, pos, " timings=");
		for (size_t i = 0u; i < s.timingCount; ++i) {
			if (i > 0u) detail::appendChar(buf, cap, pos, ',');
			const auto &t = s.timings[i];
			detail::appendChar(buf, cap, pos, static_cast<char>(t.op));
			detail::appendChar(buf, cap, pos, ':');
			detail::appendDec(buf, cap, pos, t.width);
			detail::appendChar(buf, cap, pos, 'x');
			detail::appendDec(buf, cap, pos, t.height);
			detail::appendStr(buf, cap, pos, "/e");
			detail::appendHex(buf, cap, pos, t.pixelEncoding, 2u);
			detail::appendStr(buf, cap, pos, "b");
			detail::appendHex(buf, cap, pos, t.bpc, 2u);
			detail::appendStr(buf, cap, pos, "c");
			detail::appendHex(buf, cap, pos, t.colorimetry, 4u);
			detail::appendStr(buf, cap, pos, "d");
			detail::appendHex(buf, cap, pos, t.dynamicRange, 2u);
		}
	}
	if (s.gamma.calls > 0u) {
		detail::appendStr(buf, cap, pos, " gamma=");
		detail::appendDec(buf, cap, pos, s.gamma.calls);
		detail::appendChar(buf, cap, pos, ':');
		detail::appendDec(buf, cap, pos, s.gamma.channelCount);
		detail::appendChar(buf, cap, pos, 'x');
		detail::appendDec(buf, cap, pos, s.gamma.dataCount);
		detail::appendChar(buf, cap, pos, 'x');
		detail::appendDec(buf, cap, pos, s.gamma.dataWidth);
		detail::appendStr(buf, cap, pos, "[");
		detail::appendHex(buf, cap, pos, s.gamma.firstSample, 4u);
		detail::appendStr(buf, cap, pos, "..");
		detail::appendHex(buf, cap, pos, s.gamma.lastSample, 4u);
		detail::appendChar(buf, cap, pos, ']');
	}
	if (s.hdrmCount > 0u) {
		detail::appendStr(buf, cap, pos, " hdrm=");
		detail::appendDec(buf, cap, pos, s.hdrmCount);
		if (s.hdrmValid) {
			detail::appendStr(buf, cap, pos, ":v1");
		}
	}
	buf[pos] = '\0';
	return pos;
}

inline size_t formatAgdcSeen(const AgdcUnknownRing &r, char *buf, size_t cap) {
	if (!buf || cap == 0u) return 0u;
	size_t pos = 0u;
	for (size_t i = 0u; i < r.count; ++i) {
		if (i > 0u) detail::appendChar(buf, cap, pos, ';');
		const auto &e = r.entries[i];
		detail::appendStr(buf, cap, pos, "0x");
		detail::appendHex(buf, cap, pos, e.cmd, 4u);
		detail::appendChar(buf, cap, pos, 'x');
		detail::appendDec(buf, cap, pos, e.count);
		detail::appendStr(buf, cap, pos, " in=");
		detail::appendDec(buf, cap, pos, e.inSize);
		detail::appendStr(buf, cap, pos, " out=");
		detail::appendDec(buf, cap, pos, e.outSize);
		if (e.inHeadLen > 0u) {
			detail::appendStr(buf, cap, pos, " head=");
			for (uint8_t j = 0u; j < e.inHeadLen; ++j) detail::appendHex(buf, cap, pos, e.inHead[j], 2u);
		}
	}
	buf[pos] = '\0';
	return pos;
}

inline bool validateApertureRange(uint64_t bar0Phys, uint64_t bar0Size,
                                  uint64_t consolePhys, uint64_t consoleLen) {
	if (!bar0Phys || !bar0Size || !consolePhys || consoleLen < 4096ull) return false;
	if (bar0Size > ~0ull - bar0Phys) return false;
	if (consoleLen > bar0Size) return false;
	if (consolePhys < bar0Phys) return false;
	return (consolePhys - bar0Phys) <= (bar0Size - consoleLen);
}

// Early linear display aperture before kernel VRAM workspace (vramBase).
// Small-BAR (<= 256 MiB BAR0) stays strictly bounded at 16 MiB so visible VRAM
// pools remain viable; Full-BAR (> 256 MiB BAR0) reserves 64 MiB so 4K (33.18 MiB)
// and 5K (56.25 MiB) linear scanout modes fit cleanly below vramBase while keeping
// a 64 KiB cursor guard strictly below vramBase (rdna4rebar::layout_ok).
constexpr uint64_t kSmallBarMaxBytes               = 256ull << 20;
constexpr uint64_t kNonConsoleWorkspaceBaseBytes   = 16ull << 20;
constexpr uint64_t kFullBarWorkspaceBaseBytes      = 64ull << 20;
constexpr uint64_t kConsoleCursorGuardBytes        = 65536ull;
constexpr uint64_t kMaxNonConsoleApertureBytes     = kNonConsoleWorkspaceBaseBytes - kConsoleCursorGuardBytes;
constexpr uint64_t kMaxFullBarConsoleApertureBytes = kFullBarWorkspaceBaseBytes - kConsoleCursorGuardBytes;
constexpr uint32_t kFallbackConsoleWidth           = 1920u;
constexpr uint32_t kFallbackConsoleHeight          = 1080u;

constexpr bool isFullBarDisplayAperture(uint64_t bar0Size) {
	return bar0Size > kSmallBarMaxBytes;
}

constexpr uint64_t computeEarlyVramBase(uint64_t bar0Size, bool hasBootConsole,
                                        uint64_t consoleOff, uint64_t consoleBytes) {
	const uint64_t minBase = isFullBarDisplayAperture(bar0Size)
	                             ? kFullBarWorkspaceBaseBytes
	                             : kNonConsoleWorkspaceBaseBytes;
	if (!hasBootConsole || consoleBytes == 0ull) return minBase;
	constexpr uint64_t kAlign = 16ull << 20;
	if (consoleOff > ~0ull - consoleBytes) return minBase;
	uint64_t endWithGuard = consoleOff + consoleBytes;
	if (endWithGuard <= ~0ull - kConsoleCursorGuardBytes) {
		endWithGuard += kConsoleCursorGuardBytes;
	}
	if (endWithGuard > ~0ull - (kAlign - 1ull)) return minBase;
	uint64_t base = (endWithGuard + (kAlign - 1ull)) & ~(kAlign - 1ull);
	if (base < minBase) base = minBase;
	return base;
}

struct BootConsolePlan {
	bool     valid           { false };
	bool     ownsBootConsole { false };
	uint64_t consolePhys     { 0ull };
	uint64_t consoleLen      { 0ull };
	uint32_t width           { 0u };
	uint32_t height          { 0u };
	uint32_t rowBytes        { 0u };
};

inline BootConsolePlan planBootConsole(uint64_t bar0Phys, uint64_t bar0Size,
                                       uint64_t videoBaseAddr, uint32_t videoWidth,
                                       uint32_t videoHeight, uint32_t videoRowBytes) {
	BootConsolePlan plan {};
	if (!bar0Phys || bar0Size < 4096ull) return plan;

	const bool fullBar = isFullBarDisplayAperture(bar0Size);
	const uint64_t maxFullBarEnd = (kMaxFullBarConsoleApertureBytes <= bar0Size)
	                                   ? kMaxFullBarConsoleApertureBytes
	                                   : bar0Size;

	const uint64_t phys = consolePhysicalAddress(videoBaseAddr);
	if (phys != 0ull && videoWidth > 0u && videoHeight > 0u) {
		const uint32_t row = (videoRowBytes >= videoWidth * 4u)
		                         ? videoRowBytes
		                         : ((videoWidth * 4u + 255u) & ~255u);
		const uint64_t rawBytes = static_cast<uint64_t>(row) * static_cast<uint64_t>(videoHeight);
		if (rawBytes >= 4096ull && rawBytes <= (~0ull - 0xFFFFull)) {
			uint64_t len = (rawBytes + 0xFFFFull) & ~0xFFFFull;
			if (validateApertureRange(bar0Phys, bar0Size, phys, len)) {
				const uint64_t consoleOff = phys - bar0Phys;
				if (fullBar && consoleOff < maxFullBarEnd &&
				    len < (maxFullBarEnd - consoleOff)) {
					// Full-BAR: expand small GOP boot aperture (e.g. 1024x768 CSM) up to
					// 64 MiB - 64 KiB - consoleOff so 4K/5K linear modes fit cleanly below
					// vramBase = 64 MiB with full cursor guard preserved.
					len = maxFullBarEnd - consoleOff;
				}
				plan.valid           = true;
				plan.ownsBootConsole = true;
				plan.consolePhys     = phys;
				plan.consoleLen      = len;
				plan.width           = videoWidth;
				plan.height          = videoHeight;
				plan.rowBytes        = row;
				return plan;
			}
		}
	}

	// Headless or secondary GPU: never borrow another GPU's PE_state.video geometry.
	const uint32_t fbW   = kFallbackConsoleWidth;
	const uint32_t fbH   = kFallbackConsoleHeight;
	const uint32_t fbRow = (fbW * 4u + 255u) & ~255u;
	uint64_t fbLen = fullBar
	                     ? maxFullBarEnd
	                     : ((static_cast<uint64_t>(fbRow) * static_cast<uint64_t>(fbH) + 0xFFFFull) & ~0xFFFFull);
	const uint64_t maxFallback = fullBar ? kMaxFullBarConsoleApertureBytes : kMaxNonConsoleApertureBytes;
	if (fbLen > maxFallback) fbLen = maxFallback;
	if (fbLen > bar0Size) fbLen = bar0Size;
	if (fbLen < 4096ull) return plan;

	plan.valid           = true;
	plan.ownsBootConsole = false;
	plan.consolePhys     = bar0Phys;
	plan.consoleLen      = fbLen;
	plan.width           = fbW;
	plan.height          = fbH;
	plan.rowBytes        = fbRow;
	return plan;
}

// DML2.1 stream normalization helpers (HDMI-primary, ultrawide 3440x1440, upscaled modes).
constexpr uint32_t dmlAlignedPitchPixels(uint32_t pitchPx, uint32_t width) {
	const uint32_t base = (pitchPx >= width) ? pitchPx : width;
	return (base + 31u) & ~31u;
}

constexpr uint8_t dmlStreamLanes(bool isDp, uint8_t lanes) {
	if (!isDp) return 0u;
	return (lanes == 1u || lanes == 2u || lanes == 4u) ? lanes : 4u;
}

constexpr uint32_t dmlSinglePipeDetTarget(uint32_t dmlDet, uint32_t defaultSegs = 6u,
                                          uint32_t maxSegs = 9u) {
	if (dmlDet == 0u) return defaultSegs;
	if (dmlDet < 3u) return 3u;
	return (dmlDet <= maxSegs) ? dmlDet : maxSegs;
}

inline bool primaryMatchesSnapshot(uint64_t bar0Phys, uint64_t bar0Size,
                                   uint64_t consolePhys, uint64_t consoleLen,
                                   const rdna4peer::Snapshot &snap) {
	if (!validateApertureRange(bar0Phys, bar0Size, consolePhys, consoleLen)) return false;
	if (snap.state != rdna4peer::kStateReady) return false;
	if (bar0Phys != snap.bar0Phys || bar0Size != snap.bar0Size) return false;
	if (consolePhys != snap.consolePhysBase || consoleLen != snap.console.length) return false;
	if (snap.vramLimit == 0ull || snap.vramLimit > snap.bar0Size || snap.vramLimit > snap.vramBytes) return false;
	const uint64_t off = consolePhys - bar0Phys;
	return off == snap.console.offset && off <= snap.vramLimit && consoleLen <= snap.vramLimit - off;
}

inline void buildModeTable(const uint8_t *edidBytes, size_t edidLen,
                           uint32_t consoleW, uint32_t consoleH,
                           uint32_t consoleRowBytes, ModeTable *out,
                           uint64_t maxClockHz = rdna4edidmodes::MaxPixelClockHz,
                           bool sameSizeOnly = false,
                           bool synthesizeRefreshSteps = false,
                           bool capToFramebuffer = true,
                           uint64_t maxApertureBytes = 0ull) {
	if (!out) return;
	*out = ModeTable {};
	out->consoleWidth = consoleW ? consoleW : 1920u;
	out->consoleHeight = consoleH ? consoleH : 1080u;
	out->consoleRowBytes = (consoleRowBytes >= out->consoleWidth * 4u)
	                           ? consoleRowBytes
	                           : (out->consoleWidth * 4u);

	const size_t n = rdna4edidmodes::build(edidBytes, edidLen,
	                                       out->consoleWidth, out->consoleHeight,
	                                       out->consoleRowBytes, out->list, maxClockHz,
	                                       sameSizeOnly, synthesizeRefreshSteps,
	                                       capToFramebuffer, maxApertureBytes);
	if (n == 0u) {
		out->list.modes[0].modeId = 1u;
		out->list.modes[0].timing =
		    rdna4edidmodes::makeConsoleTiming(out->consoleWidth, out->consoleHeight, 60u);
		out->list.count = 1u;
	}

	out->fromEdid = (edidBytes != nullptr && edidLen >= rdna4edidmodes::BlockSize &&
	                 rdna4edidmodes::baseBlockValid(edidBytes));
	if (out->fromEdid) {
		(void)rdna4edidmodes::edidPhysicalSizeMm(edidBytes, edidLen,
		                                         &out->imageWidthMm, &out->imageHeightMm);
	}
	out->activeModeId = out->list.modes[0].modeId;

	// Prefer the boot ~60 Hz mode matching the console geometry so initial fCurrentMode matches GOP raster.
	uint32_t bestDist = 0xffffffffu;
	for (size_t i = 0u; i < out->list.count; ++i) {
		const rdna4edidmodes::Mode &m = out->list.modes[i];
		if (m.timing.width == out->consoleWidth && m.timing.height == out->consoleHeight) {
			const uint32_t r = m.timing.refreshMilliHz();
			const uint32_t dist = (r >= 60000u) ? (r - 60000u) : (60000u - r);
			if (dist < bestDist) {
				bestDist = dist;
				out->activeModeId = m.modeId;
			}
		}
	}
}

inline bool modeForId(const ModeTable &t, int32_t modeId,
                      rdna4edidmodes::DetailedTiming *out,
                      uint32_t *outIdx = nullptr) {
	if (modeId < 1) return false;
	for (size_t i = 0u; i < t.list.count; ++i) {
		if (t.list.modes[i].modeId == static_cast<uint32_t>(modeId)) {
			if (out) *out = t.list.modes[i].timing;
			if (outIdx) *outIdx = static_cast<uint32_t>(i);
			return true;
		}
	}
	return false;
}

inline bool modeInfoForId(const ModeTable &t, int32_t modeId, ModeInfoSummary *out,
                          bool allow30 = false) {
	if (!out) return false;
	rdna4edidmodes::DetailedTiming m {};
	uint32_t idx = 0u;
	if (!modeForId(t, modeId, &m, &idx)) return false;

	*out = ModeInfoSummary {};
	out->nominalWidth = m.width;
	out->nominalHeight = m.height;
	out->refreshFixed16_16 = m.refresh1616();
	out->maxDepthIndex = allow30 ? 1u : 0u;
	out->imageWidthMm = t.imageWidthMm;
	out->imageHeightMm = t.imageHeightMm;
	// Valid | Safe (0x3); Default (0x4) only on activeModeId; Native (0x02000000) on preferred / primary console match.
	out->flags = 0x3u;
	if (static_cast<uint32_t>(modeId) == t.activeModeId) {
		out->flags |= 0x4u;
	}
	if (m.preferred || (t.fromEdid && idx == 0u) ||
	    (m.width == t.consoleWidth && m.height == t.consoleHeight)) {
		out->flags |= 0x02000000u;
	}
	return true;
}

inline bool pixelSpecForMode(const ModeTable &t, int32_t modeId, int32_t depth,
                             bool isSystemAperture, PixelSpec *out,
                             bool allow30 = false) {
	if (!out || !isSystemAperture) return false;
	if (depth != 0 && !(depth == 1 && allow30)) return false;
	rdna4edidmodes::DetailedTiming m {};
	if (!modeForId(t, modeId, &m)) return false;

	*out = PixelSpec {};
	const uint32_t minBytes = m.width * 4u;
	if (m.width == t.consoleWidth && m.height == t.consoleHeight &&
	    t.consoleRowBytes >= minBytes) {
		out->bytesPerRow = t.consoleRowBytes;
	} else {
		out->bytesPerRow = (minBytes + 255u) & ~255u;
	}
	out->bytesPerPlane = out->bytesPerRow * m.height;
	out->bitsPerPixel = 32u;
	out->pixelType = 2u;  // kIORGBDirectPixels
	out->componentCount = 3u;
	if (depth == 1) {
		out->bitsPerComponent = 10u;
		out->componentMasks[0] = 0x3FF00000u;
		out->componentMasks[1] = 0x000FFC00u;
		out->componentMasks[2] = 0x000003FFu;
		memcpy(out->pixelFormat, kPixelFmt30, sizeof(kPixelFmt30));
	} else {
		out->bitsPerComponent = 8u;
		out->componentMasks[0] = 0x00FF0000u;
		out->componentMasks[1] = 0x0000FF00u;
		out->componentMasks[2] = 0x000000FFu;
		memcpy(out->pixelFormat, kPixelFmt32, sizeof(kPixelFmt32));
	}
	out->activeWidth = m.width;
	out->activeHeight = m.height;
	return true;
}

inline bool timingSpecForMode(const ModeTable &t, int32_t modeId, TimingSpec *out) {
	if (!out) return false;
	rdna4edidmodes::DetailedTiming m {};
	if (!modeForId(t, modeId, &m)) return false;

	*out = TimingSpec {};
	out->pixelClockHz = m.pixelClockHz;
	out->hActive = m.width;
	out->hBlank = m.hBlank;
	out->hSyncOffset = m.hSyncOffset;
	out->hSyncWidth = m.hSyncWidth;
	out->vActive = m.height;
	out->vBlank = m.vBlank;
	out->vSyncOffset = m.vSyncOffset;
	out->vSyncWidth = m.vSyncWidth;
	out->hPositive = m.hPositive;
	out->vPositive = m.vPositive;
	return true;
}

inline bool sliceDdcBlock(const uint8_t *edid, size_t edidLen, uint32_t blockNumber,
                          uint8_t out[rdna4edidmodes::BlockSize]) {
	if (!edid || !out || blockNumber == 0u) return false;
	if (!rdna4edidmodes::baseBlockValid(edid)) return false;
	const size_t offset = static_cast<size_t>(blockNumber - 1u) * rdna4edidmodes::BlockSize;
	if (offset > edidLen || (edidLen - offset) < rdna4edidmodes::BlockSize) return false;
	const uint8_t *blk = edid + offset;
	if (!rdna4edidmodes::blockChecksumOk(blk)) return false;
	memcpy(out, blk, rdna4edidmodes::BlockSize);
	return true;
}

inline rdna4peer::PrimaryView makePrimaryView(const rdna4peer::Snapshot &snap,
                                              uint64_t fbEntryId) {
	rdna4peer::PrimaryView p {};
	p.version = rdna4peer::kVersion;
	p.asic = snap.asic;
	p.vendor = snap.vendor;
	p.device = snap.device;
	p.generation = snap.generation;
	p.providerEntryID = snap.providerEntryID;
	p.fbEntryID = fbEntryId;
	p.bar0Phys = snap.bar0Phys;
	p.bar0Size = snap.bar0Size;
	p.consolePhysBase = snap.consolePhysBase;
	p.consoleVramOffset = snap.console.offset;
	p.consoleLength = snap.console.length;
	p.consoleWidth = snap.consoleWidth;
	p.consoleHeight = snap.consoleHeight;
	p.consoleRowBytes = snap.consoleRowBytes;
	p.consoleDepth = 32u;
	p.modeWidth = snap.consoleWidth;
	p.modeHeight = snap.consoleHeight;
	p.modeRowBytes = snap.consoleRowBytes;
	p.modeDepth = 32u;
	p.displayIndex = 0u;
	p.head = 0u;
	p.otg = 0u;
	return p;
}

}  // namespace rdna4fbprimary
