// hda_controller_pure.h: HD Audio 1.0a controller, CORB/RIRB command ring,
// codec widget discovery, display-pin routing, and cyclic stream descriptor
// programming. The register access layer is a template parameter so the same
// sequence runs against PCIe MMIO in the kext and a synthetic codec in host tests.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace rdna4hda {

// ---- Controller registers (HDA 1.0a, BAR0) ----
constexpr uint32_t kRegGCAP      = 0x00;
constexpr uint32_t kRegVMIN      = 0x02;
constexpr uint32_t kRegVMAJ      = 0x03;
constexpr uint32_t kRegGCTL      = 0x08;
constexpr uint32_t kRegWAKEEN    = 0x0C;
constexpr uint32_t kRegSTATESTS  = 0x0E;
constexpr uint32_t kRegINTCTL    = 0x20;
constexpr uint32_t kRegINTSTS    = 0x24;
constexpr uint32_t kRegCORBLBASE = 0x40;
constexpr uint32_t kRegCORBUBASE = 0x44;
constexpr uint32_t kRegCORBWP    = 0x48;
constexpr uint32_t kRegCORBRP    = 0x4A;
constexpr uint32_t kRegCORBCTL   = 0x4C;
constexpr uint32_t kRegCORBSTS   = 0x4D;
constexpr uint32_t kRegCORBSIZE  = 0x4E;
constexpr uint32_t kRegRIRBLBASE = 0x50;
constexpr uint32_t kRegRIRBUBASE = 0x54;
constexpr uint32_t kRegRIRBWP    = 0x58;
constexpr uint32_t kRegRINTCNT   = 0x5A;
constexpr uint32_t kRegRIRBCTL   = 0x5C;
constexpr uint32_t kRegRIRBSTS   = 0x5D;
constexpr uint32_t kRegRIRBSIZE  = 0x5E;
constexpr uint32_t kRegIC        = 0x60;
constexpr uint32_t kRegIR        = 0x64;
constexpr uint32_t kRegIRS       = 0x68;

constexpr uint32_t kGctlReset       = 1u << 0;
constexpr uint32_t kGctlUnsol       = 1u << 8;
constexpr uint32_t kGcap64Ok        = 1u << 0;
constexpr uint32_t kGcapIssShift    = 8;
constexpr uint32_t kGcapOssShift    = 12;
constexpr uint16_t kCorbrpReset     = 0x8000u;
constexpr uint16_t kRirbwpReset     = 0x8000u;
constexpr uint8_t  kCorbCtlRun      = 1u << 1;
constexpr uint8_t  kCorbStsCmei     = 1u << 0;
constexpr uint8_t  kRirbCtlDma      = 1u << 1;
constexpr uint8_t  kRirbStsMask     = 0x05u;
constexpr uint8_t  kCorbsize256     = 0x02u;
constexpr uint8_t  kRirbsize256     = 0x02u;
constexpr uint32_t kCorbEntries     = 256u;
constexpr uint32_t kRirbEntries     = 256u;
constexpr uint32_t kCorbBytes       = kCorbEntries * 4u;
constexpr uint32_t kRirbBytes       = kRirbEntries * 8u;
constexpr uint8_t  kMaxCodecs       = 15u;
constexpr uint16_t kIrsBusy         = 1u << 0;
constexpr uint16_t kIrsValid        = 1u << 1;

// ---- Stream descriptor registers (base = 0x80 + 0x20 * stream index) ----
constexpr uint32_t kSdBase          = 0x80u;
constexpr uint32_t kSdStride        = 0x20u;
constexpr uint32_t kSdCtl           = 0x00u;
constexpr uint32_t kSdSts           = 0x03u;
constexpr uint32_t kSdLpib          = 0x04u;
constexpr uint32_t kSdCbl           = 0x08u;
constexpr uint32_t kSdLvi           = 0x0Cu;
constexpr uint32_t kSdFmt           = 0x12u;
constexpr uint32_t kSdBdpl          = 0x18u;
constexpr uint32_t kSdBdpu          = 0x1Cu;

constexpr uint8_t  kSdCtlReset      = 1u << 0;
constexpr uint8_t  kSdCtlRun        = 1u << 1;
constexpr uint8_t  kSdIntMask       = 0x1Cu;
constexpr uint32_t kSdCtlTagShift   = 20;
constexpr uint32_t kSdCtlTrafficPri = 1u << 18;
constexpr uint8_t  kSdStsMask       = 0x1Cu;
constexpr uint32_t kBdlEntryBytes   = 16u;
constexpr uint32_t kBdlIoc          = 1u << 0;
constexpr uint32_t kMaxBdlEntries   = 256u;
constexpr uint32_t kPeriodAlign     = 128u;

// ---- Codec verbs and parameters (HD Audio 1.0a) ----
constexpr uint16_t kRootNid          = 0x0000u;
constexpr uint16_t kVerbGetParameter = 0x0F00u;
constexpr uint16_t kVerbGetConnList  = 0x0F02u;
constexpr uint16_t kVerbGetPowerState = 0x0F05u;
constexpr uint16_t kVerbGetPinSense  = 0x0F09u;
constexpr uint16_t kVerbGetConfigDef = 0x0F1Cu;
constexpr uint16_t kVerbSetFormat    = 0x0200u;
constexpr uint16_t kVerbSetAmp       = 0x0300u;
constexpr uint16_t kVerbSetConnect   = 0x0701u;
constexpr uint16_t kVerbSetPower     = 0x0705u;
constexpr uint16_t kVerbSetStreamId  = 0x0706u;
constexpr uint16_t kVerbSetPinCtl    = 0x0707u;
constexpr uint16_t kVerbSetDigiConvert1 = 0x070Du;
constexpr uint16_t kVerbSetCvtCount  = 0x072Du;
constexpr uint16_t kDig1Enable       = 0x01u;

// AMD/ATI vendor verbs used by the HDMI/DP codec (snd-hda-codec-hdmi).
constexpr uint32_t kAtiVendorId                  = 0x1002AA01u;
constexpr uint16_t kAtiVerbSetRampRate           = 0x0770u;
constexpr uint16_t kAtiVerbSetChannelAllocation  = 0x0771u;
constexpr uint16_t kAtiVerbSetDownmixInfo        = 0x0772u;
constexpr uint16_t kAtiVerbSetMultichannel01     = 0x0777u;
constexpr uint16_t kAtiVerbSetHbrControl         = 0x077Cu;
constexpr uint16_t kAtiVerbSetMultichannel1      = 0x0785u;
constexpr uint16_t kAtiVerbSetMultichannelMode   = 0x0789u;
constexpr uint16_t kAtiVerbGetChannelAllocation  = 0x0F71u;
constexpr uint16_t kAtiVerbGetMultichannel01     = 0x0F77u;
constexpr uint16_t kAtiVerbGetMultichannel23     = 0x0F78u;
constexpr uint16_t kAtiVerbGetHbrControl         = 0x0F7Cu;
constexpr uint16_t kAtiVerbGetMultichannel1      = 0x0F85u;
constexpr uint16_t kAtiVerbGetMultichannelMode   = 0x0F89u;
constexpr uint32_t kAtiMultichannelPaired        = 0u;
constexpr uint32_t kAtiMultichannelSingle        = 1u;
constexpr uint16_t kAtiChannelEnable             = 1u;
constexpr uint32_t kAtiHbrCapable                = 0x01u;
constexpr uint32_t kAtiHbrEnable                 = 0x10u;

constexpr uint16_t kParamVendorId    = 0x0000u;
constexpr uint16_t kParamRevisionId  = 0x0002u;
constexpr uint16_t kParamNodeCount   = 0x0004u;
constexpr uint16_t kParamFuncType    = 0x0005u;
constexpr uint16_t kParamWidgetCaps  = 0x0009u;
constexpr uint16_t kParamPinCaps     = 0x000Cu;
constexpr uint16_t kParamConnListLen = 0x000Eu;

constexpr uint32_t kWcapDigital     = 1u << 9;
constexpr uint32_t kWcapOutAmp      = 1u << 2;
constexpr uint32_t kWcapTypeShift   = 20;
constexpr uint32_t kWcapTypeMask    = 0xFu << kWcapTypeShift;
constexpr uint32_t kWcapTypeAudioOut = 0u;
constexpr uint32_t kWcapTypePin      = 4u;
constexpr uint32_t kWcapsChannels   = 7u << 13;
constexpr uint32_t kWcapsChannelsShift = 13;

constexpr uint32_t kPinCapHdmi      = 1u << 7;
constexpr uint32_t kPinCapDp        = 1u << 24;
constexpr uint32_t kPinSensePresence = 1u << 31;
constexpr uint32_t kPinSenseEldValid = 1u << 30;
constexpr uint16_t kPinCtlOutEnable  = 1u << 6;
constexpr uint16_t kAmpOutUnmute     = 0xB000u;
constexpr uint16_t kAmpInUnmute      = 0x7000u;
constexpr uint16_t kPowerD0          = 0x0000u;
constexpr uint32_t kPowerActualMask  = 0x00F0u;
constexpr uint32_t kConnListLong     = 1u << 7;
constexpr uint32_t kConnListLength   = 0x7Fu;

constexpr uint32_t kMaxConverters = 16u;
constexpr uint32_t kMaxPins       = 16u;
constexpr uint32_t kMaxConnections = 32u;

// ---- Stream format (SDxFMT / SET_STREAM_FORMAT) ----
constexpr uint16_t kFmtTypePcm      = 0u;
constexpr uint16_t kFmtBase48k      = 0u;
constexpr uint16_t kFmtBase44k      = 1u << 14;
constexpr uint16_t kFmtDivShift     = 8;
constexpr uint16_t kFmtMultShift    = 11;

inline uint16_t pcmFormat(uint32_t rateHz, uint32_t bits, uint32_t channels) {
	if (channels == 0u || channels > 16u) return 0u;
	uint16_t base = 0u;
	uint16_t mult = 1u;
	uint16_t div = 1u;
	switch (rateHz) {
	case 32000u: base = kFmtBase48k; mult = 2u; div = 3u; break;
	case 44100u: base = kFmtBase44k; mult = 1u; div = 1u; break;
	case 48000u: base = kFmtBase48k; mult = 1u; div = 1u; break;
	case 88200u: base = kFmtBase44k; mult = 2u; div = 1u; break;
	case 96000u: base = kFmtBase48k; mult = 2u; div = 1u; break;
	case 176400u: base = kFmtBase44k; mult = 4u; div = 1u; break;
	case 192000u: base = kFmtBase48k; mult = 4u; div = 1u; break;
	default: return 0u;
	}
	uint16_t bitsCode;
	switch (bits) {
	case 8u: bitsCode = 0u; break;
	case 16u: bitsCode = 1u; break;
	case 20u: bitsCode = 2u; break;
	case 24u: bitsCode = 3u; break;
	case 32u: bitsCode = 4u; break;
	default: return 0u;
	}
	return static_cast<uint16_t>(base | (static_cast<uint16_t>(bitsCode) << 4) |
	                             (static_cast<uint16_t>(div - 1u) << kFmtDivShift) |
	                             (static_cast<uint16_t>(mult - 1u) << kFmtMultShift) |
	                             static_cast<uint16_t>(channels - 1u));
}

inline uint16_t channelStreamId(uint8_t tag, uint8_t channel) {
	return static_cast<uint16_t>(((static_cast<uint16_t>(tag) & 0x0Fu) << 4) |
	                             (static_cast<uint16_t>(channel) & 0x0Fu));
}

inline uint32_t verb(uint8_t codec, uint16_t nid, uint16_t v, uint16_t payload) {
	return (static_cast<uint32_t>(codec & 0x0Fu) << 28) |
	       (static_cast<uint32_t>(nid & 0xFFu) << 20) |
	       (static_cast<uint32_t>(v) << 8) |
	       static_cast<uint32_t>(payload);
}

// ---- Errors/results ----
enum class Err : uint8_t {
	None = 0,
	Timeout,
	BadCapability,
	NoCodec,
	NoAfg,
	NoPin,
	NoConverter,
	VerbRejected,
	BadLayout,
};

struct OpResult {
	Err err { Err::None };
	uint32_t detail { 0u };
	bool ok() const { return err == Err::None; }
	static OpResult success() { return {}; }
	static OpResult failure(Err e, uint32_t d = 0u) { return {e, d}; }
};

struct Caps {
	uint16_t gcap { 0u };
	uint8_t vmin { 0u };
	uint8_t vmaj { 0u };
	uint8_t iss { 0u };
	uint8_t oss { 0u };
	bool ok64 { false };
};

struct Widget {
	uint16_t nid { 0u };
	uint32_t caps { 0u };
	uint32_t pinCaps { 0u };
};

struct Topology {
	uint8_t codecAddr { 0xFFu };
	uint32_t vendorId { 0u };
	uint32_t revisionId { 0u };
	uint16_t afgNid { 0u };
	Widget converters[kMaxConverters] {};
	uint32_t converterCount { 0u };
	Widget pins[kMaxPins] {};
	uint32_t pinCount { 0u };
};

struct Route {
	uint16_t pinNid { 0u };
	uint16_t cvtNid { 0u };
	uint32_t pinIndex { 0u };
	uint32_t converterIndex { 0u };
	uint32_t connectSel { 0xFFFFFFFFu };
	uint32_t pinCaps { 0u };
	uint32_t cvtCaps { 0u };
	uint32_t presence { 0u };
};

// AMD display-audio pins are at odd NIDs starting at 3: 3, 5, 7, ...
// The DCN DIG/port index is pin_nid / 2 - 1. Return UINT32_MAX for a pin
// that does not follow that layout.
inline uint32_t amdPinEndpoint(uint16_t nid) {
	if (nid < 3u || (nid & 1u) == 0u) return 0xFFFFFFFFu;
	return static_cast<uint32_t>(nid / 2u - 1u);
}

// CTA-861 speaker allocation byte for ATI_VERB_SET_CHANNEL_ALLOCATION (0x771).
inline uint16_t ceaSpeakerAllocation(uint32_t channels) {
	switch (channels) {
	case 0u:
	case 1u:
	case 2u: return 0x00u; // FL/FR
	case 3u: return 0x01u; // FL/FR/LFE
	case 4u: return 0x08u; // FL/FR/RL/RR
	case 5u: return 0x09u; // FL/FR/LFE/RL/RR
	case 6u: return 0x0Bu; // FL/FR/LFE/FC/RL/RR (5.1)
	case 7u: return 0x11u; // FL/FR/LFE/FC/RL/RR/RC
	default: return 0x13u; // FL/FR/LFE/FC/RL/RR/RLC/RRC (7.1)
	}
}

inline bool isAmdCodec(const Topology &topo) {
	return (topo.vendorId >> 16) == 0x1002u;
}

inline bool isAmdSingleSlotCodec(const Topology &topo) {
	return isAmdCodec(topo) && (topo.revisionId & 0xFF00u) >= 0x0300u;
}

// AMD HDMI/DP slot mapping. Rev3+ codecs map one HDMI slot per stream
// channel; older codecs map a pair of slots with an even stream channel.
inline uint16_t atiSlotVerb(uint32_t slot, bool singleSlot) {
	const uint32_t index = singleSlot
	                           ? slot / 2u + (slot % 2u) * 0x00Eu
	                           : slot;
	return static_cast<uint16_t>(kAtiVerbSetMultichannel01 + index);
}

inline uint16_t atiSlotPayload(uint32_t slot, uint32_t channels, bool singleSlot) {
	const bool active = singleSlot ? (slot < channels) : (slot < channels / 2u);
	if (!active) return 0u;
	const uint32_t channel = singleSlot ? slot : slot * 2u;
	return static_cast<uint16_t>((channel << 4) | kAtiChannelEnable);
}

struct StreamConfig {
	uint32_t streamIndex { 0u };
	uint32_t bufferBytes { 0u };
	uint32_t periodBytes { 0u };
	uint32_t entries { 0u };
	uint16_t format { 0u };
	uint8_t tag { 1u };
	uint64_t bdlPhys { 0u };
};

template <class Io>
class Controller {
public:
	explicit Controller(Io &io) : io_(io) {}

	OpResult probe(Caps *out) {
		const uint16_t gcap = io_.read16(kRegGCAP);
		if (gcap == 0xFFFFu) return OpResult::failure(Err::Timeout, gcap);
		caps_.gcap = gcap;
		caps_.vmin = io_.read8(kRegVMIN);
		caps_.vmaj = io_.read8(kRegVMAJ);
		caps_.iss = static_cast<uint8_t>((gcap >> kGcapIssShift) & 0x0Fu);
		caps_.oss = static_cast<uint8_t>((gcap >> kGcapOssShift) & 0x0Fu);
		caps_.ok64 = (gcap & kGcap64Ok) != 0u;
		if (caps_.oss == 0u) return OpResult::failure(Err::BadCapability, gcap);
		if (caps_.vmaj < 1u) return OpResult::failure(Err::BadCapability,
		                                              (static_cast<uint32_t>(caps_.vmaj) << 8) |
		                                              caps_.vmin);
		if (out) *out = caps_;
		return OpResult::success();
	}

	const Caps &caps() const { return caps_; }

	OpResult resetLink(uint16_t *codecMask) {
		uint32_t gctl = io_.read32(kRegGCTL);
		if ((gctl & kGctlReset) != 0u) {
			io_.write16(kRegSTATESTS, 0xFFFFu);
		}
		io_.write32(kRegGCTL, gctl & ~kGctlReset);
		if (!poll([&]() { return (io_.read32(kRegGCTL) & kGctlReset) == 0u; })) {
			return OpResult::failure(Err::Timeout, 1u);
		}
		io_.delayUs(500u);
		gctl = io_.read32(kRegGCTL);
		io_.write32(kRegGCTL, (gctl & ~kGctlReset) | kGctlReset);
		if (!poll([&]() { return (io_.read32(kRegGCTL) & kGctlReset) != 0u; })) {
			return OpResult::failure(Err::Timeout, 2u);
		}
		io_.delayUs(1000u);
		uint16_t states = 0u;
		for (uint32_t attempt = 0u; attempt < 100u; ++attempt) {
			states = io_.read16(kRegSTATESTS);
			if (states != 0u && states != 0xFFFFu) break;
			io_.delayUs(500u);
		}
		if (states == 0xFFFFu) states = 0u;
		if (codecMask) *codecMask = states;
		io_.write16(kRegWAKEEN, 0u);
		io_.write32(kRegINTCTL, 0u);
		io_.write32(kRegINTSTS, 0xFFFFFFFFu);
		return OpResult::success();
	}

	OpResult initCommandRings(uint64_t corbPhys, uint64_t rirbPhys,
	                          uint32_t *corbVa, uint32_t *rirbVa) {
		if (!corbVa || !rirbVa || (corbPhys & 0x7Fu) != 0u || (rirbPhys & 0x7Fu) != 0u) {
			return OpResult::failure(Err::BadLayout);
		}
		io_.write8(kRegRIRBCTL, 0u);
		io_.write8(kRegCORBCTL, 0u);
		if (!poll([&]() {
			    return (io_.read8(kRegRIRBCTL) & kRirbCtlDma) == 0u &&
			           (io_.read8(kRegCORBCTL) & kCorbCtlRun) == 0u;
		    })) {
			return OpResult::failure(Err::Timeout, 3u);
		}
		corbVa_ = corbVa;
		rirbVa_ = rirbVa;
		corbWp_ = 0u;
		rirbWp_ = 0u;
		lastRirbWp_ = 0u;

		io_.write32(kRegCORBLBASE, static_cast<uint32_t>(corbPhys));
		io_.write32(kRegCORBUBASE, static_cast<uint32_t>(corbPhys >> 32));
		io_.write8(kRegCORBSIZE, kCorbsize256);
		io_.write16(kRegCORBWP, 0u);
		io_.write16(kRegCORBRP, kCorbrpReset);
		// Some HDA controllers self-clear CORBRPRST within one cycle; poll briefly,
		// then clear CORBRPRST and require the reset bit to read back 0.
		for (uint32_t i = 0u; i < 20u; ++i) {
			if ((io_.read16(kRegCORBRP) & kCorbrpReset) != 0u) break;
			io_.delayUs(50u);
		}
		io_.write16(kRegCORBRP, 0u);
		if (!poll([&]() {
			    const uint16_t rp = io_.read16(kRegCORBRP);
			    return rp != 0xFFFFu && (rp & kCorbrpReset) == 0u;
		    })) {
			return OpResult::failure(Err::Timeout, 4u);
		}
		io_.write8(kRegCORBSTS, kCorbStsCmei);

		io_.write32(kRegRIRBLBASE, static_cast<uint32_t>(rirbPhys));
		io_.write32(kRegRIRBUBASE, static_cast<uint32_t>(rirbPhys >> 32));
		io_.write8(kRegRIRBSIZE, kRirbsize256);
		io_.write16(kRegRIRBWP, kRirbwpReset);
		io_.write16(kRegRINTCNT, 1u);
		io_.write8(kRegRIRBSTS, kRirbStsMask);

		io_.write32(kRegINTSTS, 0xFFFFFFFFu);
		io_.write8(kRegRIRBCTL, kRirbCtlDma);
		io_.write8(kRegCORBCTL, kCorbCtlRun);
		return OpResult::success();
	}

	OpResult stopCommandRings() {
		io_.write8(kRegRIRBCTL, 0u);
		io_.write8(kRegCORBCTL, 0u);
		// Do not free the ring buffers while either DMA engine is still
		// draining. Controllers normally clear these bits within a frame.
		(void)poll([&]() {
			return (io_.read8(kRegRIRBCTL) & kRirbCtlDma) == 0u &&
			       (io_.read8(kRegCORBCTL) & kCorbCtlRun) == 0u;
		});
		io_.write32(kRegINTCTL, 0u);
		io_.write32(kRegINTSTS, 0xFFFFFFFFu);
		io_.write16(kRegSTATESTS, 0xFFFFu);
		return OpResult::success();
	}

	OpResult shutdownLink() {
		activeCvt_ = 0u;
		uint32_t gctl = io_.read32(kRegGCTL);
		if (gctl == 0xFFFFFFFFu) {
			return OpResult::failure(Err::Timeout, 9u);
		}
		(void)stopCommandRings();
		io_.write16(kRegWAKEEN, 0u);
		io_.write16(kRegSTATESTS, 0xFFFFu);
		io_.write32(kRegINTCTL, 0u);
		io_.write32(kRegINTSTS, 0xFFFFFFFFu);
		gctl = io_.read32(kRegGCTL);
		if (gctl == 0xFFFFFFFFu) {
			return OpResult::failure(Err::Timeout, 9u);
		}
		io_.write32(kRegGCTL, gctl & ~kGctlReset);
		for (uint32_t i = 0u; i < 20u; ++i) {
			const uint32_t cur = io_.read32(kRegGCTL);
			if (cur != 0xFFFFFFFFu && (cur & kGctlReset) == 0u) {
				return OpResult::success();
			}
			io_.delayUs(50u);
		}
		return OpResult::failure(Err::Timeout, 9u);
	}

	bool haveRings() const { return corbVa_ != nullptr && rirbVa_ != nullptr; }

	OpResult command(uint8_t codec, uint16_t nid, uint16_t v, uint16_t payload,
	                 uint32_t *response) {
		if (!haveRings()) return immediateCommand(codec, nid, v, payload, response);
		return corbCommand(verb(codec, nid, v, payload), response);
	}

	OpResult immediateCommand(uint8_t codec, uint16_t nid, uint16_t v, uint16_t payload,
	                          uint32_t *response) {
		const uint32_t cmd = verb(codec, nid, v, payload);
		if (!poll([&]() { return (io_.read16(kRegIRS) & kIrsBusy) == 0u; })) {
			return OpResult::failure(Err::Timeout, 5u);
		}
		io_.write16(kRegIRS, static_cast<uint16_t>(io_.read16(kRegIRS) | kIrsValid));
		io_.write32(kRegIC, cmd);
		io_.write16(kRegIRS, static_cast<uint16_t>(io_.read16(kRegIRS) | kIrsBusy));
		if (!poll([&]() { return (io_.read16(kRegIRS) & kIrsValid) != 0u; })) {
			return OpResult::failure(Err::Timeout, 6u);
		}
		const uint32_t resp = io_.read32(kRegIR);
		io_.write16(kRegIRS, static_cast<uint16_t>(io_.read16(kRegIRS) | kIrsValid));
		if (response) *response = resp;
		return OpResult::success();
	}

	OpResult readParams(uint8_t codec, uint16_t nid, uint16_t param, uint32_t *value) {
		return command(codec, nid, kVerbGetParameter, param, value);
	}

	OpResult setPowerD0(uint8_t codec, uint16_t nid) {
		const OpResult r = writeVerb(codec, nid, kVerbSetPower, kPowerD0);
		if (!r.ok()) return r;
		for (uint32_t attempt = 0u; attempt < 50u; ++attempt) {
			uint32_t state = 0u;
			const OpResult got =
			    command(codec, nid, kVerbGetPowerState, 0u, &state);
			if (!got.ok()) return got;
			if (state == 0xFFFFFFFFu ||
			    (state & kPowerActualMask) == 0u) {
				return OpResult::success();
			}
			io_.delayUs(1000u);
		}
		return OpResult::failure(Err::Timeout, 13u);
	}

	OpResult getSubNodes(uint8_t codec, uint16_t nid, uint16_t *start, uint16_t *count) {
		uint32_t v = 0u;
		const OpResult r = readParams(codec, nid, kParamNodeCount, &v);
		if (!r.ok()) return r;
		if (start) *start = static_cast<uint16_t>((v >> 16) & 0x7FFFu);
		if (count) *count = static_cast<uint16_t>(v & 0x7FFFu);
		return OpResult::success();
	}

	OpResult findCodec(Topology *topo, uint16_t codecMask = 0xFFFFu) {
		if (!topo) return OpResult::failure(Err::BadLayout);
		for (uint8_t addr = 0u; addr < kMaxCodecs; ++addr) {
			if ((codecMask & (1u << addr)) == 0u) continue;
			uint32_t vendor = 0u;
			const OpResult r = readParams(addr, kRootNid, kParamVendorId, &vendor);
			if (!r.ok() || vendor == 0u || vendor == 0xFFFFFFFFu) continue;
			uint32_t revision = 0u;
			(void)readParams(addr, kRootNid, kParamRevisionId, &revision);
			topo->codecAddr = addr;
			topo->vendorId = vendor;
			topo->revisionId = revision;
			return OpResult::success();
		}
		return OpResult::failure(Err::NoCodec);
	}

	OpResult discoverTopology(Topology *topo, uint16_t codecMask = 0xFFFFu) {
		if (!topo) return OpResult::failure(Err::BadLayout);
		*topo = Topology{};
		const OpResult codec = findCodec(topo, codecMask);
		if (!codec.ok()) return codec;

		uint16_t rootStart = 0u, rootCount = 0u;
		OpResult r = getSubNodes(topo->codecAddr, kRootNid, &rootStart, &rootCount);
		if (!r.ok() || rootCount == 0u) return OpResult::failure(Err::NoAfg);
		for (uint16_t i = 0u; i < rootCount; ++i) {
			const uint16_t nid = static_cast<uint16_t>(rootStart + i);
			uint32_t fn = 0u;
			if (!readParams(topo->codecAddr, nid, kParamFuncType, &fn).ok()) continue;
			if ((fn & 0xFFu) == 1u) {
				topo->afgNid = nid;
				break;
			}
		}
		if (topo->afgNid == 0u) return OpResult::failure(Err::NoAfg);
		const OpResult powered = setPowerD0(topo->codecAddr, topo->afgNid);
		if (!powered.ok()) return powered;
		// HDA 1.0a §7.3.4 defines AC_PAR_REV_ID (0x02) on the Function Group node;
		// AMD display codecs return 0 on root NID 0 and 0x00100300 on AFG NID 1.
		uint32_t afgRev = 0u;
		if (readParams(topo->codecAddr, topo->afgNid, kParamRevisionId, &afgRev).ok() &&
		    afgRev != 0u && afgRev != 0xFFFFFFFFu) {
			topo->revisionId = afgRev;
		}

		uint16_t afgStart = 0u, afgCount = 0u;
		r = getSubNodes(topo->codecAddr, topo->afgNid, &afgStart, &afgCount);
		if (!r.ok() || afgCount == 0u) return OpResult::failure(Err::NoAfg);

		for (uint16_t i = 0u; i < afgCount; ++i) {
			const uint16_t nid = static_cast<uint16_t>(afgStart + i);
			uint32_t caps = 0u;
			if (!readParams(topo->codecAddr, nid, kParamWidgetCaps, &caps).ok()) continue;
			if ((caps & kWcapDigital) == 0u) continue;
			const uint32_t type = (caps & kWcapTypeMask) >> kWcapTypeShift;
			if (type == kWcapTypeAudioOut && topo->converterCount < kMaxConverters) {
				topo->converters[topo->converterCount++] = Widget{nid, caps, 0u};
			} else if (type == kWcapTypePin && topo->pinCount < kMaxPins) {
				uint32_t pinCaps = 0u;
				(void)readParams(topo->codecAddr, nid, kParamPinCaps, &pinCaps);
				if (pinCaps == 0xFFFFFFFFu) pinCaps = 0u;
				if ((pinCaps & (kPinCapDp | kPinCapHdmi)) != 0u || pinCaps == 0u) {
					topo->pins[topo->pinCount++] = Widget{nid, caps, pinCaps};
				}
			}
		}
		if (topo->converterCount == 0u) return OpResult::failure(Err::NoConverter);
		if (topo->pinCount == 0u) return OpResult::failure(Err::NoPin);
		return OpResult::success();
	}

	OpResult selectPin(const Topology &topo, uint32_t endpointHint, uint32_t *pinIndex,
	                   uint32_t *presenceFlags) {
		if (topo.pinCount == 0u) return OpResult::failure(Err::NoPin);
		uint32_t present[kMaxPins] {};
		uint32_t firstPresent = 0xFFFFFFFFu;
		uint32_t firstPresentEld = 0xFFFFFFFFu;
		uint32_t hintPresent = 0xFFFFFFFFu;
		for (uint32_t i = 0u; i < topo.pinCount; ++i) {
			uint32_t sense = 0u;
			(void)setPowerD0(topo.codecAddr, topo.pins[i].nid);
			const OpResult r = command(topo.codecAddr, topo.pins[i].nid,
			                           kVerbGetPinSense, 0u, &sense);
			if (r.ok()) {
				present[i] = sense & (kPinSensePresence | kPinSenseEldValid);
				const bool pd = (present[i] & kPinSensePresence) != 0u;
				const bool eldv = (present[i] & kPinSenseEldValid) != 0u;
				if (pd && firstPresent == 0xFFFFFFFFu) {
					firstPresent = i;
				}
				if (pd && eldv && firstPresentEld == 0xFFFFFFFFu) {
					firstPresentEld = i;
				}
				if (i == endpointHint && pd) {
					hintPresent = i;
				}
			}
		}
		uint32_t chosen = 0u;
		if (hintPresent != 0xFFFFFFFFu) {
			chosen = hintPresent;
		} else if (firstPresentEld != 0xFFFFFFFFu) {
			chosen = firstPresentEld;
		} else if (firstPresent != 0xFFFFFFFFu) {
			chosen = firstPresent;
		} else if (endpointHint < topo.pinCount) {
			chosen = endpointHint;
		}
		if (pinIndex) *pinIndex = chosen;
		if (presenceFlags) *presenceFlags = present[chosen];
		return OpResult::success();
	}

	// endpoint is the DCN DIG/port index. Map it to the discovered pin array
	// position instead of assuming the array order matches the hardware NIDs.
	OpResult selectPinForEndpoint(const Topology &topo, uint32_t endpoint,
	                              uint32_t *pinIndex, uint32_t *presenceFlags) {
		uint32_t hint = 0xFFFFFFFFu;
		if (endpoint != 0xFFFFFFFFu) {
			for (uint32_t i = 0u; i < topo.pinCount; ++i) {
				if (amdPinEndpoint(topo.pins[i].nid) == endpoint) {
					hint = i;
					break;
				}
			}
		}
		return selectPin(topo, hint, pinIndex, presenceFlags);
	}

	OpResult readConnections(const Topology &topo, uint16_t nid, uint16_t *list,
	                         uint32_t maxConnections, uint32_t *count) {
		if (count) *count = 0u;
		uint32_t parm = 0u;
		const OpResult r = readParams(topo.codecAddr, nid, kParamConnListLen, &parm);
		if (!r.ok()) return r;
		const uint32_t len = parm & kConnListLength;
		if (len == 0u) return OpResult::success();
		const bool longForm = (parm & kConnListLong) != 0u;
		const uint32_t shift = longForm ? 16u : 8u;
		const uint32_t perWord = longForm ? 2u : 4u;
		const uint32_t mask = (1u << (shift - 1u)) - 1u;
		const uint32_t rangeBit = 1u << (shift - 1u);
		uint32_t out = 0u;
		uint32_t rangeStart = 0u;
		bool inRange = false;
		for (uint32_t i = 0u; i < len; ++i) {
			if ((i % perWord) == 0u) {
				const OpResult cr = command(topo.codecAddr, nid, kVerbGetConnList,
				                            static_cast<uint16_t>(i), &parm);
				if (!cr.ok()) return cr;
			}
			const uint32_t raw = parm & mask;
			const bool range = (parm & rangeBit) != 0u;
			parm >>= shift;
			if (raw == 0u) continue;
			if (range) {
				rangeStart = raw;
				inRange = true;
				continue;
			}
			uint32_t first = raw;
			uint32_t last = raw;
			if (inRange) {
				first = rangeStart;
				last = raw;
				inRange = false;
			}
			for (uint32_t n = first; n <= last; ++n) {
				if (list && out < maxConnections) list[out] = static_cast<uint16_t>(n);
				++out;
			}
		}
		if (inRange) {
			if (list && out < maxConnections) list[out] = static_cast<uint16_t>(rangeStart);
			++out;
		}
		if (count) *count = out < maxConnections ? out : maxConnections;
		return OpResult::success();
	}

	OpResult selectConverter(const Topology &topo, uint32_t pinIndex, uint32_t *cvtIndex,
	                         uint32_t *connectSel) {
		if (topo.converterCount == 0u) return OpResult::failure(Err::NoConverter);
		if (pinIndex >= topo.pinCount) return OpResult::failure(Err::NoPin);
		uint16_t conns[kMaxConnections] {};
		uint32_t count = 0u;
		const OpResult r = readConnections(topo, topo.pins[pinIndex].nid, conns,
		                                   kMaxConnections, &count);
		if (r.ok() && count > 0u) {
			for (uint32_t c = 0u; c < count; ++c) {
				for (uint32_t i = 0u; i < topo.converterCount; ++i) {
					if (topo.converters[i].nid == conns[c]) {
						if (cvtIndex) *cvtIndex = i;
						if (connectSel) *connectSel = c;
						return OpResult::success();
					}
				}
			}
		}
		const uint32_t chosen = pinIndex % topo.converterCount;
		if (cvtIndex) *cvtIndex = chosen;
		if (connectSel) *connectSel = 0xFFFFFFFFu;
		return OpResult::success();
	}

	// Initialize AMD display pins to known-good downmix and slot-mapping mode
	// after codec discovery or link reset (matches Linux atihdmi_init).
	OpResult initAmdPins(const Topology &topo) {
		if (!isAmdCodec(topo)) return OpResult::success();
		const bool singleSlot = isAmdSingleSlotCodec(topo);
		for (uint32_t i = 0u; i < topo.pinCount; ++i) {
			const uint16_t pin = topo.pins[i].nid;
			OpResult r = writeVerb(topo.codecAddr, pin, kAtiVerbSetDownmixInfo, 0u);
			if (!r.ok()) return r;
			if (singleSlot) {
				r = writeVerb(topo.codecAddr, pin, kAtiVerbSetMultichannelMode,
				              static_cast<uint16_t>(kAtiMultichannelSingle));
				if (!r.ok()) return r;
			}
		}
		return OpResult::success();
	}

	OpResult configureRoute(const Topology &topo, uint32_t pinIndex, uint32_t cvtIndex,
	                        uint32_t connectSel, uint16_t format, uint8_t tag,
	                        uint8_t channels, Route *out) {
		if (pinIndex >= topo.pinCount || cvtIndex >= topo.converterCount) {
			return OpResult::failure(Err::BadLayout);
		}
		if (format == 0u) return OpResult::failure(Err::BadLayout);
		const uint16_t pin = topo.pins[pinIndex].nid;
		const uint16_t cvt = topo.converters[cvtIndex].nid;
		OpResult r = setPowerD0(topo.codecAddr, topo.afgNid);
		if (!r.ok()) return r;
		r = setPowerD0(topo.codecAddr, cvt);
		if (!r.ok()) return r;
		r = setPowerD0(topo.codecAddr, pin);
		if (!r.ok()) return r;
		if ((topo.pins[pinIndex].caps & kWcapOutAmp) != 0u) {
			r = writeVerb(topo.codecAddr, pin, kVerbSetAmp, kAmpOutUnmute);
			if (!r.ok()) return r;
		}
		if ((topo.converters[cvtIndex].caps & kWcapOutAmp) != 0u) {
			r = writeVerb(topo.codecAddr, cvt, kVerbSetAmp, kAmpOutUnmute);
			if (!r.ok()) return r;
		}
		if (connectSel != 0xFFFFFFFFu) {
			r = writeVerb(topo.codecAddr, pin, kVerbSetConnect,
			              static_cast<uint16_t>(connectSel));
			if (!r.ok()) return r;
		}
		for (uint32_t i = 0u; i < topo.converterCount; ++i) {
			r = writeVerb(topo.codecAddr, topo.converters[i].nid,
			              kVerbSetDigiConvert1, 0u);
			if (!r.ok()) return r;
		}
		r = writeVerb(topo.codecAddr, cvt, kVerbSetCvtCount,
		              static_cast<uint16_t>(channels > 0u ? channels - 1u : 0u));
		if (!r.ok()) return r;
		// Program AMD slot mapping and speaker allocation before enabling the
		// pin or digital converter so InfoFrame/channel latches never capture
		// reset-default single-slot state.
		if (isAmdCodec(topo)) {
			const bool singleSlot = isAmdSingleSlotCodec(topo);
			r = writeVerb(topo.codecAddr, pin, kAtiVerbSetDownmixInfo, 0u);
			if (!r.ok()) return r;
			r = writeVerb(topo.codecAddr, pin, kAtiVerbSetMultichannelMode,
			              static_cast<uint16_t>(singleSlot ? kAtiMultichannelSingle
			                                               : kAtiMultichannelPaired));
			if (!r.ok()) return r;
			if (singleSlot) {
				for (uint32_t slot = 0u; slot < 8u; ++slot) {
					r = writeVerb(topo.codecAddr, pin, atiSlotVerb(slot, true),
					              atiSlotPayload(slot, channels, true));
					if (!r.ok()) return r;
				}
			} else {
				for (uint32_t pair = 0u; pair < 4u; ++pair) {
					r = writeVerb(topo.codecAddr, pin, atiSlotVerb(pair, false),
					              atiSlotPayload(pair, channels, false));
					if (!r.ok()) return r;
				}
			}
			r = writeVerb(topo.codecAddr, pin, kAtiVerbSetChannelAllocation,
			              ceaSpeakerAllocation(channels));
			if (!r.ok()) return r;
			if (singleSlot) {
				r = writeVerb(topo.codecAddr, cvt, kAtiVerbSetRampRate, 180u);
				if (!r.ok()) return r;
			}
			uint32_t hbrCtl = 0u;
			if (command(topo.codecAddr, pin, kAtiVerbGetHbrControl, 0u, &hbrCtl).ok() &&
			    hbrCtl != 0xFFFFFFFFu && (hbrCtl & kAtiHbrCapable) != 0u &&
			    (hbrCtl & kAtiHbrEnable) != 0u) {
				r = writeVerb(topo.codecAddr, pin, kAtiVerbSetHbrControl,
				              static_cast<uint16_t>((hbrCtl & ~kAtiHbrEnable) & 0xFFu));
				if (!r.ok()) return r;
			}
		}
		r = writeVerb(topo.codecAddr, cvt, kVerbSetStreamId, channelStreamId(tag, 0u));
		if (!r.ok()) return r;
		r = writeVerb(topo.codecAddr, cvt, kVerbSetFormat, format);
		if (!r.ok()) return r;
		r = writeVerb(topo.codecAddr, pin, kVerbSetPinCtl, kPinCtlOutEnable);
		if (!r.ok()) return r;
		r = writeVerb(topo.codecAddr, cvt, kVerbSetDigiConvert1, kDig1Enable);
		if (!r.ok()) return r;
		activeCodec_ = topo.codecAddr;
		activeCvt_ = cvt;
		if (out) {
			out->pinNid = pin;
			out->cvtNid = cvt;
			out->pinIndex = pinIndex;
			out->converterIndex = cvtIndex;
			out->connectSel = connectSel;
			out->pinCaps = topo.pins[pinIndex].pinCaps;
			out->cvtCaps = topo.converters[cvtIndex].caps;
		}
		return OpResult::success();
	}

	OpResult configureRouteAuto(const Topology &topo, uint32_t endpointHint,
	                            uint16_t format, uint8_t tag, uint8_t channels,
	                            Route *out) {
		uint32_t pinIndex = 0u, presence = 0u;
		OpResult r = selectPinForEndpoint(topo, endpointHint, &pinIndex, &presence);
		if (!r.ok()) return r;
		uint32_t cvtIndex = 0u, connectSel = 0xFFFFFFFFu;
		r = selectConverter(topo, pinIndex, &cvtIndex, &connectSel);
		if (!r.ok()) return r;
		r = configureRoute(topo, pinIndex, cvtIndex, connectSel, format, tag, channels, out);
		if (r.ok() && out) out->presence = presence;
		return r;
	}

	OpResult setConverterStream(const Topology &topo, uint16_t cvt, uint16_t format,
	                            uint8_t tag, uint8_t channel, uint8_t channels) {
		if (cvt == 0u || format == 0u) return OpResult::failure(Err::BadLayout);
		OpResult r = writeVerb(topo.codecAddr, cvt, kVerbSetFormat, format);
		if (!r.ok()) return r;
		r = writeVerb(topo.codecAddr, cvt, kVerbSetStreamId, channelStreamId(tag, channel));
		if (!r.ok()) return r;
		return writeVerb(topo.codecAddr, cvt, kVerbSetCvtCount,
		                 static_cast<uint16_t>(channels > 0u ? channels - 1u : 0u));
	}

	uint32_t sdBase(uint32_t streamIndex) const {
		return kSdBase + kSdStride * streamIndex;
	}

	OpResult resetStream(uint32_t streamIndex) {
		const uint32_t base = sdBase(streamIndex);
		uint8_t ctl = io_.read8(base + kSdCtl);
		io_.write8(base + kSdCtl, static_cast<uint8_t>(ctl & ~kSdCtlRun));
		ctl = io_.read8(base + kSdCtl);
		io_.write8(base + kSdCtl, static_cast<uint8_t>(ctl | kSdCtlReset));
		if (!poll([&]() { return (io_.read8(base + kSdCtl) & kSdCtlReset) != 0u; })) {
			return OpResult::failure(Err::Timeout, 7u);
		}
		ctl = io_.read8(base + kSdCtl);
		io_.write8(base + kSdCtl, static_cast<uint8_t>(ctl & ~kSdCtlReset));
		if (!poll([&]() { return (io_.read8(base + kSdCtl) & kSdCtlReset) == 0u; })) {
			return OpResult::failure(Err::Timeout, 8u);
		}
		io_.write8(base + kSdSts, static_cast<uint8_t>(kSdStsMask));
		return OpResult::success();
	}

	OpResult programStream(const StreamConfig &cfg) {
		if (cfg.entries == 0u || cfg.entries > kMaxBdlEntries) {
			return OpResult::failure(Err::BadLayout, 1u);
		}
		if (cfg.bufferBytes == 0u || cfg.periodBytes == 0u ||
		    (cfg.periodBytes % kPeriodAlign) != 0u ||
		    cfg.periodBytes * cfg.entries != cfg.bufferBytes ||
		    cfg.format == 0u || cfg.bdlPhys == 0u) {
			return OpResult::failure(Err::BadLayout, 2u);
		}
		OpResult r = resetStream(cfg.streamIndex);
		if (!r.ok()) return r;
		const uint32_t base = sdBase(cfg.streamIndex);
		const uint32_t ctl = (static_cast<uint32_t>(cfg.tag & 0x0Fu) << kSdCtlTagShift) |
		                     kSdCtlTrafficPri;
		io_.write32(base + kSdCtl, ctl);
		io_.write32(base + kSdCbl, cfg.bufferBytes);
		io_.write16(base + kSdFmt, cfg.format);
		io_.write16(base + kSdLvi, static_cast<uint16_t>(cfg.entries - 1u));
		io_.write32(base + kSdBdpl, static_cast<uint32_t>(cfg.bdlPhys));
		io_.write32(base + kSdBdpu, static_cast<uint32_t>(cfg.bdlPhys >> 32));
		io_.write32(base + kSdCtl, ctl);
		return OpResult::success();
	}

	OpResult startStream(uint32_t streamIndex, uint8_t tag) {
		const uint32_t base = sdBase(streamIndex);
		const uint32_t ctl = (static_cast<uint32_t>(tag & 0x0Fu) << kSdCtlTagShift) |
		                     kSdCtlTrafficPri | kSdCtlRun;
		io_.write32(base + kSdCtl, ctl);
		if (!poll([&]() { return (io_.read8(base + kSdCtl) & kSdCtlRun) != 0u; })) {
			return OpResult::failure(Err::Timeout, 9u);
		}
		return OpResult::success();
	}

	OpResult stopStream(uint32_t streamIndex) {
		const uint32_t base = sdBase(streamIndex);
		uint8_t ctl = io_.read8(base + kSdCtl);
		io_.write8(base + kSdCtl, static_cast<uint8_t>(ctl & ~kSdCtlRun));
		io_.write8(base + kSdSts, static_cast<uint8_t>(kSdStsMask));
		OpResult digiClear = OpResult::success();
		if (activeCvt_ != 0u) {
			digiClear = writeVerb(activeCodec_, activeCvt_, kVerbSetDigiConvert1, 0u);
		}
		const OpResult reset = resetStream(streamIndex);
		return digiClear.ok() ? reset : digiClear;
	}

	uint32_t readLpib(uint32_t streamIndex) {
		return io_.read32(sdBase(streamIndex) + kSdLpib);
	}

	uint8_t readStreamStatus(uint32_t streamIndex) {
		return io_.read8(sdBase(streamIndex) + kSdSts);
	}

private:
	OpResult corbCommand(uint32_t cmd, uint32_t *response) {
		if (io_.read16(kRegCORBRP) == 0xFFFFu) {
			return OpResult::failure(Err::Timeout, 10u);
		}
		if (!poll([&]() {
			    return (io_.read16(kRegCORBRP) & 0xFFu) == (corbWp_ & 0xFFu);
		    })) {
			return OpResult::failure(Err::Timeout, 10u);
		}
		// CORBWP addresses the last command written; software fills the
		// following slot and then publishes it.
		const uint16_t next = static_cast<uint16_t>((corbWp_ + 1u) & 0xFFu);
		corbVa_[next] = cmd;
		io_.ioBarrier();
		io_.write16(kRegCORBWP, next);
		corbWp_ = next;
		for (uint32_t attempt = 0u; attempt < 4u; ++attempt) {
			if (!poll([&]() {
				    const uint16_t raw = io_.read16(kRegRIRBWP);
				    return raw != 0xFFFFu &&
				           (raw & 0xFFu) != lastRirbWp_;
			    })) {
				return OpResult::failure(Err::Timeout, 11u);
			}
			const uint16_t rawWp = io_.read16(kRegRIRBWP);
			if (rawWp == 0xFFFFu) {
				return OpResult::failure(Err::Timeout, 11u);
			}
			const uint16_t wp = static_cast<uint16_t>(rawWp & 0xFFu);
			while (lastRirbWp_ != wp) {
				lastRirbWp_ = static_cast<uint16_t>((lastRirbWp_ + 1u) & 0xFFu);
				const uint32_t resp = rirbVa_[lastRirbWp_ * 2u];
				const uint32_t resEx = rirbVa_[lastRirbWp_ * 2u + 1u];
				io_.write8(kRegRIRBSTS, kRirbStsMask);
				if ((resEx & 0x80000000u) != 0u) continue;
				if (response) *response = resp;
				return OpResult::success();
			}
		}
		return OpResult::failure(Err::VerbRejected, 12u);
	}

	OpResult writeVerb(uint8_t codec, uint16_t nid, uint16_t v, uint16_t payload) {
		return command(codec, nid, v, payload, nullptr);
	}

	template <class Pred>
	bool poll(Pred pred) {
		for (uint32_t i = 0u; i < 2000u; ++i) {
			if (pred()) return true;
			io_.delayUs(50u);
		}
		return pred();
	}

	Io &io_;
	Caps caps_ {};
	uint32_t *corbVa_ { nullptr };
	uint32_t *rirbVa_ { nullptr };
	uint16_t corbWp_ { 0u };
	uint16_t rirbWp_ { 0u };
	uint16_t lastRirbWp_ { 0u };
	uint8_t activeCodec_ { 0u };
	uint16_t activeCvt_ { 0u };
};

inline void putLe16(uint8_t *p, uint16_t v) {
	p[0] = static_cast<uint8_t>(v & 0xFFu);
	p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

inline void putLe32(uint8_t *p, uint32_t v) {
	p[0] = static_cast<uint8_t>(v & 0xFFu);
	p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
	p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
	p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

inline void putLe64(uint8_t *p, uint64_t v) {
	putLe32(p, static_cast<uint32_t>(v));
	putLe32(p + 4, static_cast<uint32_t>(v >> 32));
}

// Fill a BDL with `entries` equal periods. Only the last entry raises IOC.
inline uint32_t fillBdl(uint8_t *bdl, uint64_t pcmPhys, uint32_t bufferBytes,
                        uint32_t periodBytes, uint32_t entries) {
	if (!bdl || entries == 0u || entries > kMaxBdlEntries ||
	    periodBytes == 0u || (periodBytes % kPeriodAlign) != 0u ||
	    periodBytes * entries != bufferBytes) {
		return 0u;
	}
	memset(bdl, 0, entries * kBdlEntryBytes);
	for (uint32_t i = 0u; i < entries; ++i) {
		uint8_t *e = bdl + i * kBdlEntryBytes;
		putLe64(e, pcmPhys + static_cast<uint64_t>(i) * periodBytes);
		putLe32(e + 8, periodBytes);
		putLe32(e + 12, (i == entries - 1u) ? kBdlIoc : 0u);
	}
	return entries;
}

// Allow GarnetHDAU to wake from a slow-boot dormant timeout if GarnetDriver
// publishes later, while still rejecting duplicate binds or shutdown races.
constexpr bool hdau_can_accept_driver_publish(bool bindStarted,
                                              bool dormant,
                                              bool hasPendingDriver,
                                              bool hasBoundDriver,
                                              bool stopping) {
	if (stopping || hasPendingDriver || hasBoundDriver) return false;
	return !bindStarted || dormant;
}

enum class AudioFbChoice : uint8_t {
	None = 0u,
	Primary,
	SecondaryFb,
	SecondaryNub,
};

// Prefer primary framebuffer when it exposes an audio sink; otherwise fall back
// to an active secondary GarnetFramebuffer or GarnetDisplayNub under the same GPU.
constexpr AudioFbChoice hdau_select_audio_fb(bool primaryPresent,
                                             bool primaryHasAudioSink,
                                             bool secondaryFbPresent,
                                             bool secondaryNubPresent) {
	if (primaryPresent && primaryHasAudioSink) return AudioFbChoice::Primary;
	if (secondaryFbPresent) return AudioFbChoice::SecondaryFb;
	if (secondaryNubPresent) return AudioFbChoice::SecondaryNub;
	if (primaryPresent) return AudioFbChoice::Primary;
	return AudioFbChoice::None;
}

inline bool hdau_audio_state_ready(const char *stateStr) {
	if (!stateStr || stateStr[0] == '\0') return false;
	return strncmp(stateStr, "active (", 8u) == 0 ||
	       strncmp(stateStr, "ready (", 7u) == 0;
}

struct AudioTargetCandidate {
	bool isPrimary { false };
	bool isNub { false };
	bool hasAudioSink { false };
	bool stateReady { false };
	uint32_t endpoint { 0xFFFFFFFFu };
};

// Score candidate target priority for kGarnetAudioSetRateMessage routing:
// AMDGarnetPrimaryFramebuffer and GarnetDisplayNub handle the rate message directly;
// thin GarnetFramebuffer is kept only as a last-resort fallback.
constexpr uint32_t hdau_target_class_rank(const AudioTargetCandidate &c) {
	if (c.isPrimary) return 3u;
	if (c.isNub) return 2u;
	return 1u;
}

// Pick the best display service to receive kGarnetAudioSetRateMessage for endpointHint.
// Returns candidate index [0..count-1] or -1 when count == 0.
inline int32_t hdau_select_audio_target(const AudioTargetCandidate *cands,
                                        uint32_t count,
                                        uint32_t endpointHint) {
	if (!cands || count == 0u) return -1;
	auto pickBest = [&](auto pred) -> int32_t {
		int32_t best = -1;
		uint32_t bestRank = 0u;
		for (uint32_t i = 0u; i < count; ++i) {
			if (!pred(cands[i])) continue;
			const uint32_t r = hdau_target_class_rank(cands[i]);
			if (best < 0 || r > bestRank) {
				best = static_cast<int32_t>(i);
				bestRank = r;
			}
		}
		return best;
	};

	if (endpointHint != 0xFFFFFFFFu) {
		const int32_t exactReady = pickBest([&](const AudioTargetCandidate &c) {
			return c.endpoint == endpointHint && c.hasAudioSink && c.stateReady;
		});
		if (exactReady >= 0) return exactReady;
		const int32_t exactSink = pickBest([&](const AudioTargetCandidate &c) {
			return c.endpoint == endpointHint && c.hasAudioSink;
		});
		if (exactSink >= 0) return exactSink;
	}

	const int32_t anyReady = pickBest([](const AudioTargetCandidate &c) {
		return c.hasAudioSink && c.stateReady;
	});
	if (anyReady >= 0) return anyReady;

	const int32_t anySink = pickBest([](const AudioTargetCandidate &c) {
		return c.hasAudioSink;
	});
	if (anySink >= 0) return anySink;

	return pickBest([](const AudioTargetCandidate &) { return true; });
}

// Pick the default Azalia endpoint when a client passes endpoint_hint == UINT32_MAX.
// Never returns the endpoint of a silent/unsupported primary display when another head has audio.
inline uint32_t hdau_pick_default_endpoint(const AudioTargetCandidate *cands,
                                           uint32_t count) {
	if (!cands || count == 0u) return 0xFFFFFFFFu;
	auto pickEp = [&](bool requireReady) -> uint32_t {
		uint32_t bestEp = 0xFFFFFFFFu;
		uint32_t bestRank = 0u;
		for (uint32_t i = 0u; i < count; ++i) {
			const auto &c = cands[i];
			if (!c.hasAudioSink || c.endpoint == 0xFFFFFFFFu) continue;
			if (requireReady && !c.stateReady) continue;
			const uint32_t r = hdau_target_class_rank(c);
			if (bestEp == 0xFFFFFFFFu || r > bestRank) {
				bestEp = c.endpoint;
				bestRank = r;
			}
		}
		return bestEp;
	};
	const uint32_t readyEp = pickEp(true);
	if (readyEp != 0xFFFFFFFFu) return readyEp;
	return pickEp(false);
}

} // namespace rdna4hda
