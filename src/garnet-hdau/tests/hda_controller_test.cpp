// Offline host tests for the HD Audio controller core: controller reset and
// capability decode, CORB/RIRB and immediate command transport, AMD display
// codec widget discovery, pin/converter routing, BDL shape, and stream
// descriptor programming across different GCAP input/output stream layouts.

#include "hda_controller_pure.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>

namespace {

using rdna4hda::OpResult;

struct Verb {
	uint16_t nid;
	uint16_t verb;
	uint16_t payload;
};

struct MockIo {
	uint8_t mem[0x4000] {};
	uint32_t *corb { nullptr };
	uint32_t *rirb { nullptr };
	uint16_t corbRp { 0u };
	uint16_t corbRpReg { 0u };
	uint16_t rirbWp { 0u };
	uint32_t lpib { 0u };
	uint32_t icPending { 0u };
	uint16_t irs { 0u };
	uint32_t ir { 0u };
	uint32_t powerD3Polls { 0u };
	uint32_t powerReads { 0u };
	uint32_t stateReads { 0u };
	uint32_t statePresentAfter { 0u };
	bool running { false };
	bool injectUnsolOnce { false };
	bool corbRpSelfClear { false };
	bool connListEnabled { false };
	uint32_t connListLen { 0u };
	uint32_t connListWord { 0u };
	uint32_t revisionId { 0x00100300u };
	uint32_t hbrControl { 0u };
	bool gctlStuckOne { false };
	bool linkDead { false };
	uint32_t delayUsTotal { 0u };
	uint32_t wakeEnWrites { 0u };
	uint32_t stateStsClears { 0u };
	uint32_t intStsClears { 0u };
	bool customPinSense { false };
	uint32_t pinSenseByNid[16] {};
	std::vector<Verb> verbs;

	MockIo() {
		const uint16_t gcap = static_cast<uint16_t>((4u << 12) | (2u << 8) | 1u);
		mem[0x00] = static_cast<uint8_t>(gcap & 0xFFu);
		mem[0x01] = static_cast<uint8_t>(gcap >> 8);
		mem[0x02] = 0u;
		mem[0x03] = 1u;
		mem[0x0E] = 1u;
		mem[0x0F] = 0u;
	}

	uint8_t read8(uint32_t off) {
		if (off >= 0x80u && off < 0x80u + 0x20u * 8u) {
			const uint32_t rel = (off - 0x80u) % 0x20u;
			if (rel == 0u) return mem[off];
			if (rel == 3u) return mem[off];
		}
		return mem[off];
	}

	uint16_t read16(uint32_t off) {
		switch (off) {
		case 0x00u: return static_cast<uint16_t>(mem[0x00] | (mem[0x01] << 8));
		case 0x08u: return static_cast<uint16_t>(mem[0x08] | (mem[0x09] << 8));
		case 0x0Eu:
			stateReads++;
			return (stateReads > statePresentAfter) ? 1u : 0u;
		case 0x4Au: return corbRpReg;
		case 0x58u: return rirbWp;
		case 0x68u: return irs;
		default: return static_cast<uint16_t>(mem[off] | (mem[off + 1u] << 8));
		}
	}

	uint32_t read32(uint32_t off) {
		if (linkDead) return 0xFFFFFFFFu;
		switch (off) {
		case 0x08u:
			if (gctlStuckOne) {
				const uint32_t v = static_cast<uint32_t>(mem[0x08]) |
				                   (static_cast<uint32_t>(mem[0x09]) << 8) |
				                   (static_cast<uint32_t>(mem[0x0A]) << 16) |
				                   (static_cast<uint32_t>(mem[0x0B]) << 24);
				return v | rdna4hda::kGctlReset;
			}
			break;
		case 0x80u:
		case 0x88u:
		case 0x8Cu:
		case 0x98u:
		case 0x9Cu:
			break;
		case 0x84u: return lpib;
		case 0x64u: return ir;
		default: break;
		}
		if (off >= 0x80u && off < 0x80u + 0x20u * 8u) {
			const uint32_t rel = (off - 0x80u) % 0x20u;
			if (rel == 0x04u) return lpib;
		}
		return static_cast<uint32_t>(mem[off]) |
		       (static_cast<uint32_t>(mem[off + 1u]) << 8) |
		       (static_cast<uint32_t>(mem[off + 2u]) << 16) |
		       (static_cast<uint32_t>(mem[off + 3u]) << 24);
	}

	void write8(uint32_t off, uint8_t v) {
		if (off >= 0x80u && off < 0x80u + 0x20u * 8u) {
			const uint32_t rel = (off - 0x80u) % 0x20u;
			if (rel == 0u) {
				mem[off] = v;
				running = (v & 0x02u) != 0u;
				return;
			}
			if (rel == 3u) {
				mem[off] = 0u;
				return;
			}
		}
		mem[off] = v;
	}

	void write16(uint32_t off, uint16_t v) {
		switch (off) {
		case 0x0Cu:
			wakeEnWrites++;
			mem[0x0C] = static_cast<uint8_t>(v);
			mem[0x0D] = static_cast<uint8_t>(v >> 8);
			return;
		case 0x0Eu:
			if (v == 0xFFFFu) stateStsClears++;
			mem[0x0E] = static_cast<uint8_t>(v);
			mem[0x0F] = static_cast<uint8_t>(v >> 8);
			return;
		case 0x48u: {
			mem[0x48] = static_cast<uint8_t>(v);
			mem[0x49] = static_cast<uint8_t>(v >> 8);
			if ((mem[0x4Cu] & 0x02u) == 0u) {
				return;
			}
			const uint8_t idx = static_cast<uint8_t>(v & 0xFFu);
			const uint32_t cmd = corb ? corb[idx] : 0u;
			corbRp = v;
			corbRpReg = v;
			if (injectUnsolOnce) {
				rirbWp = static_cast<uint16_t>((rirbWp + 1u) & 0xFFu);
				rirb[rirbWp * 2u] = 0xDEADBEEFu;
				rirb[rirbWp * 2u + 1u] = 0x80000000u;
				injectUnsolOnce = false;
			}
			rirbWp = static_cast<uint16_t>((rirbWp + 1u) & 0xFFu);
			rirb[rirbWp * 2u] = respond(cmd);
			rirb[rirbWp * 2u + 1u] = (cmd >> 28) & 0x0Fu;
			return;
		}
		case 0x4Au:
			corbRpReg = corbRpSelfClear ? 0u : v;
			return;
		case 0x58u:
			if ((v & 0x8000u) != 0u) rirbWp = 0u;
			return;
		case 0x68u:
			irs = static_cast<uint16_t>(v & ~0x01u);
			if ((v & 0x01u) != 0u) {
				ir = respond(icPending);
				irs = static_cast<uint16_t>(irs | 0x02u);
			}
			return;
		case 0x92u:
			mem[0x92] = static_cast<uint8_t>(v);
			mem[0x93] = static_cast<uint8_t>(v >> 8);
			return;
		default:
			mem[off] = static_cast<uint8_t>(v);
			mem[off + 1u] = static_cast<uint8_t>(v >> 8);
			return;
		}
	}

	void write32(uint32_t off, uint32_t v) {
		if (off >= 0x80u && off < 0x80u + 0x20u * 8u &&
		    ((off - 0x80u) % 0x20u) == 0u) {
			mem[off] = static_cast<uint8_t>(v);
			mem[off + 1u] = static_cast<uint8_t>(v >> 8);
			mem[off + 2u] = static_cast<uint8_t>(v >> 16);
			mem[off + 3u] = static_cast<uint8_t>(v >> 24);
			running = (v & 0x02u) != 0u;
			return;
		}
		switch (off) {
		case 0x08u:
			mem[off] = static_cast<uint8_t>(v);
			mem[off + 1u] = static_cast<uint8_t>(v >> 8);
			mem[off + 2u] = static_cast<uint8_t>(v >> 16);
			mem[off + 3u] = static_cast<uint8_t>(v >> 24);
			return;
		case 0x24u:
			if (v == 0xFFFFFFFFu) intStsClears++;
			mem[off] = static_cast<uint8_t>(v);
			mem[off + 1u] = static_cast<uint8_t>(v >> 8);
			mem[off + 2u] = static_cast<uint8_t>(v >> 16);
			mem[off + 3u] = static_cast<uint8_t>(v >> 24);
			return;
		case 0x60u:
			icPending = v;
			return;
		default:
			mem[off] = static_cast<uint8_t>(v);
			mem[off + 1u] = static_cast<uint8_t>(v >> 8);
			mem[off + 2u] = static_cast<uint8_t>(v >> 16);
			mem[off + 3u] = static_cast<uint8_t>(v >> 24);
			return;
		}
	}

	void delayUs(uint32_t us) { delayUsTotal += us; }
	void ioBarrier() {}

	uint32_t respond(uint32_t cmd) {
		const uint16_t nid = static_cast<uint16_t>((cmd >> 20) & 0xFFu);
		const uint16_t verbClass = static_cast<uint16_t>((cmd >> 16) & 0x0Fu);
		const bool widePayload = verbClass >= 2u && verbClass <= 6u;
		const uint16_t verb = widePayload
		                          ? static_cast<uint16_t>(verbClass << 8)
		                          : static_cast<uint16_t>((cmd >> 8) & 0xFFFu);
		const uint16_t payload = static_cast<uint16_t>(cmd & (widePayload ? 0xFFFFu : 0xFFu));
		if (verb == rdna4hda::kVerbGetParameter) {
			switch (payload) {
			case 0x0000u: return nid == 0u ? 0x1002AA01u : 0u;
			case 0x0002u: return nid == 1u ? revisionId : 0u;
			case 0x0004u:
				if (nid == 0u) return (1u << 16) | 1u;
				if (nid == 1u) return (2u << 16) | 8u;
				return 0u;
			case 0x0005u: return nid == 1u ? 1u : 0u;
			case 0x0009u:
				if (nid == 2u || nid == 4u || nid == 6u || nid == 8u) return 0x0000E204u;
				if (nid == 3u || nid == 5u || nid == 7u || nid == 9u) return 0x00400204u;
				return 0u;
			case 0x000Cu:
				return (nid == 3u || nid == 5u || nid == 7u || nid == 9u) ? 0x01000084u : 0u;
			case 0x000Eu:
				return (connListEnabled && nid == 5u) ? connListLen : 0u;
			default: return 0u;
			}
		}
		if (verb == rdna4hda::kVerbGetConnList) {
			return (connListEnabled && nid == 5u) ? connListWord : 0u;
		}
		if (verb == rdna4hda::kVerbGetPinSense) {
			if (customPinSense) {
				return (nid < 16u) ? pinSenseByNid[nid] : 0u;
			}
			return nid == 5u ? 0xC0000000u : 0u;
		}
		if (verb == rdna4hda::kVerbGetPowerState) {
			powerReads++;
			if (powerD3Polls > 0u) {
				powerD3Polls--;
				return 0x30u; // actual D3
			}
			return 0u; // actual D0
		}
		if (verb == rdna4hda::kVerbGetConfigDef) return 0u;
		if (verb == rdna4hda::kAtiVerbGetHbrControl) return hbrControl;
		if (verb < 0x0800u) {
			verbs.push_back(Verb{nid, verb, payload});
		}
		return 0u;
	}
};

void testProbeAndReset() {
	MockIo io;
	rdna4hda::Controller<MockIo> ctl(io);
	rdna4hda::Caps caps {};
	OpResult r = ctl.probe(&caps);
	assert(r.ok());
	assert(caps.iss == 2u);
	assert(caps.oss == 4u);
	assert(caps.ok64);
	assert(caps.vmaj == 1u);

	uint16_t mask = 0u;
	io.statePresentAfter = 3u;
	r = ctl.resetLink(&mask);
	assert(r.ok());
	assert(mask == 1u);
	assert(io.stateReads >= 4u);
	assert((io.read32(0x08u) & 0x01u) != 0u);
}

void testCorbAndImmediate() {
	MockIo io;
	rdna4hda::Controller<MockIo> ctl(io);
	rdna4hda::Caps caps {};
	assert(ctl.probe(&caps).ok());
	uint32_t corb[256] {};
	uint32_t rirb[512] {};
	io.corb = corb;
	io.rirb = rirb;
	assert(ctl.initCommandRings(0x1000u, 0x2000u, corb, rirb).ok());
	assert(!ctl.initCommandRings(0x1040u, 0x2000u, corb, rirb).ok());
	assert(ctl.initCommandRings(0x1000u, 0x2000u, corb, rirb).ok());

	// Self-clearing CORBRP.RST controllers never read back 0x8000.
	io.corbRpSelfClear = true;
	assert(ctl.initCommandRings(0x1000u, 0x2000u, corb, rirb).ok());
	io.corbRpSelfClear = false;

	uint32_t vendor = 0u;
	assert(ctl.readParams(0u, 0u, 0x0000u, &vendor).ok());
	assert(vendor == 0x1002AA01u);
	assert(io.running == false);

	io.injectUnsolOnce = true;
	uint32_t afg = 0u;
	assert(ctl.readParams(0u, 1u, 0x0005u, &afg).ok());
	assert(afg == 1u);

	rdna4hda::Controller<MockIo> immediate(io);
	uint32_t vendor2 = 0u;
	assert(immediate.immediateCommand(0u, 0u, rdna4hda::kVerbGetParameter, 0x0000u, &vendor2).ok());
	assert(vendor2 == 0x1002AA01u);
}

void testTopologyAndRoute() {
	MockIo io;
	rdna4hda::Controller<MockIo> ctl(io);
	uint32_t corb[256] {};
	uint32_t rirb[512] {};
	io.corb = corb;
	io.rirb = rirb;
	assert(ctl.probe(nullptr).ok());
	assert(ctl.initCommandRings(0x1000u, 0x2000u, corb, rirb).ok());

	rdna4hda::Topology topo {};
	assert(ctl.discoverTopology(&topo).ok());
	assert(topo.codecAddr == 0u);
	assert(topo.vendorId == 0x1002AA01u);
	assert(topo.revisionId == 0x00100300u);
	assert((topo.revisionId & 0xFF00u) >= 0x0300u);
	assert(topo.afgNid == 1u);
	assert(topo.converterCount == 4u);
	assert(topo.pinCount == 4u);

	// Verify Rev3+ single-slot stereo maps ch0->slot0 (0x777=0x01) and ch1->slot1 (0x785=0x11),
	// while inactive slots clear to 0x00 rather than 0xF0.
	assert(rdna4hda::ceaSpeakerAllocation(2u) == 0x00u);
	assert(rdna4hda::ceaSpeakerAllocation(6u) == 0x0Bu);
	assert(rdna4hda::ceaSpeakerAllocation(8u) == 0x13u);
	assert(rdna4hda::atiSlotVerb(0u, true) == rdna4hda::kAtiVerbSetMultichannel01);
	assert(rdna4hda::atiSlotPayload(0u, 2u, true) == 0x01u);
	assert(rdna4hda::atiSlotVerb(1u, true) == rdna4hda::kAtiVerbSetMultichannel1);
	assert(rdna4hda::atiSlotPayload(1u, 2u, true) == 0x11u);
	assert(rdna4hda::atiSlotPayload(2u, 2u, true) == 0x00u);
	assert(rdna4hda::atiSlotPayload(7u, 2u, true) == 0x00u);
	assert(rdna4hda::atiSlotPayload(0u, 2u, false) == 0x01u);
	assert(rdna4hda::atiSlotPayload(1u, 2u, false) == 0x00u);
	assert(topo.converters[0].nid == 2u);
	assert(topo.pins[0].nid == 3u);
	assert(topo.pins[1].nid == 5u);

	rdna4hda::Topology masked {};
	const OpResult maskedResult = ctl.discoverTopology(&masked, 0x0100u);
	assert(maskedResult.ok());
	assert(masked.codecAddr == 8u);

	uint32_t pinIndex = 99u, presence = 0u;
	assert(ctl.selectPin(topo, 0u, &pinIndex, &presence).ok());
	assert(pinIndex == 1u);
	assert((presence & rdna4hda::kPinSensePresence) != 0u);

	uint32_t cvtIndex = 99u, connectSel = 0u;
	assert(ctl.selectConverter(topo, pinIndex, &cvtIndex, &connectSel).ok());
	assert(cvtIndex == 1u);
	assert(connectSel == 0xFFFFFFFFu);

	io.verbs.clear();
	rdna4hda::Route route {};
	const uint16_t fmt = rdna4hda::pcmFormat(48000u, 16u, 2u);
	assert(fmt == 0x0011u);
	assert(ctl.configureRoute(topo, pinIndex, cvtIndex, connectSel, fmt, 1u, 2u, &route).ok());
	assert(route.pinNid == 5u);
	assert(route.cvtNid == 4u);
	bool sawFormat = false, sawStream = false, sawPinCtl = false, sawAmp = false, sawPower = false;
	bool sawDigiOn = false, sawDigiOff = false;
	for (const Verb &v : io.verbs) {
		if (v.nid == 4u && v.verb == rdna4hda::kVerbSetFormat && v.payload == 0x0011u) sawFormat = true;
		if (v.nid == 4u && v.verb == rdna4hda::kVerbSetStreamId && v.payload == 0x0010u) sawStream = true;
		if (v.nid == 5u && v.verb == rdna4hda::kVerbSetPinCtl && v.payload == 0x40u) sawPinCtl = true;
		if (v.verb == rdna4hda::kVerbSetAmp && v.payload == 0xB000u) sawAmp = true;
		if (v.verb == rdna4hda::kVerbSetPower && v.payload == 0u) sawPower = true;
		if (v.nid == 4u && v.verb == rdna4hda::kVerbSetDigiConvert1 &&
		    v.payload == rdna4hda::kDig1Enable) sawDigiOn = true;
		if (v.nid != 4u && v.verb == rdna4hda::kVerbSetDigiConvert1 && v.payload == 0u) {
			sawDigiOff = true;
		}
	}
	assert(sawFormat && sawStream && sawPinCtl && sawAmp && sawPower && sawDigiOn && sawDigiOff);

	io.verbs.clear();
	assert(ctl.stopStream(0u).ok());
	bool sawStopDigiOff = false;
	for (const Verb &v : io.verbs) {
		if (v.nid == 4u && v.verb == rdna4hda::kVerbSetDigiConvert1 && v.payload == 0u) {
			sawStopDigiOff = true;
		}
	}
	assert(sawStopDigiOff);
}

void testPinSelectionFallbacks() {
	MockIo io;
	rdna4hda::Controller<MockIo> ctl(io);
	uint32_t corb[256] {};
	uint32_t rirb[512] {};
	io.corb = corb;
	io.rirb = rirb;
	assert(ctl.probe(nullptr).ok());
	assert(ctl.initCommandRings(0x1000u, 0x2000u, corb, rirb).ok());
	rdna4hda::Topology topo {};
	assert(ctl.discoverTopology(&topo).ok());

	uint32_t idx = 0u, presence = 0u;
	assert(ctl.selectPin(topo, 2u, &idx, &presence).ok());
	assert(idx == 1u); // endpoint 2 is absent; the present pin still wins.
	assert(ctl.selectPin(topo, 9u, &idx, &presence).ok());
	assert(idx == 1u);
	assert(ctl.selectPin(topo, 0u, &idx, &presence).ok());
	assert(idx == 1u);

	// An endpoint that has no matching AMD pin NID must not alias an
	// unrelated pin through the pin-array index.
	rdna4hda::Topology sparse = topo;
	sparse.pinCount = 2u;
	sparse.pins[0] = topo.pins[0]; // NID 3 -> endpoint 0
	sparse.pins[1] = topo.pins[2]; // NID 7 -> endpoint 2
	uint32_t sparseIdx = 99u;
	assert(ctl.selectPinForEndpoint(sparse, 1u, &sparseIdx, &presence).ok());
	assert(sparseIdx == 0u);
}

void testConnectionListRangesAndEndpointMap() {
	assert(rdna4hda::amdPinEndpoint(3u) == 0u);
	assert(rdna4hda::amdPinEndpoint(5u) == 1u);
	assert(rdna4hda::amdPinEndpoint(9u) == 3u);
	assert(rdna4hda::amdPinEndpoint(4u) == 0xFFFFFFFFu);
	assert(rdna4hda::amdPinEndpoint(1u) == 0xFFFFFFFFu);

	MockIo io;
	rdna4hda::Controller<MockIo> ctl(io);
	uint32_t corb[256] {};
	uint32_t rirb[512] {};
	io.corb = corb;
	io.rirb = rirb;
	io.connListEnabled = true;
	io.connListLen = 2u;
	io.connListWord = 0x00000884u; // entry 0=0x84 (range start 4), entry 1=8
	assert(ctl.probe(nullptr).ok());
	assert(ctl.initCommandRings(0x1000u, 0x2000u, corb, rirb).ok());
	rdna4hda::Topology topo {};
	assert(ctl.discoverTopology(&topo).ok());

	uint16_t list[8] {};
	uint32_t count = 0u;
	assert(ctl.readConnections(topo, 5u, list, 8u, &count).ok());
	assert(count == 5u);
	for (uint32_t i = 0u; i < count; ++i) {
		assert(list[i] == static_cast<uint16_t>(4u + i));
	}

	uint32_t idx = 99u, presence = 0u;
	assert(ctl.selectPinForEndpoint(topo, 1u, &idx, &presence).ok());
	assert(idx == 1u);
	assert((presence & rdna4hda::kPinSensePresence) != 0u);

	uint32_t cvt = 99u, connectSel = 99u;
	assert(ctl.selectConverter(topo, 1u, &cvt, &connectSel).ok());
	assert(cvt == 1u);       // converter NID 4
	assert(connectSel == 0u); // first entry of the connection list
}

void testPowerStatePolling() {
	MockIo io;
	rdna4hda::Controller<MockIo> ctl(io);
	assert(ctl.probe(nullptr).ok());
	io.powerD3Polls = 2u;
	assert(ctl.setPowerD0(0u, 1u).ok());
	assert(io.powerReads >= 3u);
}

void testFormatEncoding() {
	assert(rdna4hda::pcmFormat(48000u, 16u, 2u) == 0x0011u);
	assert(rdna4hda::pcmFormat(44100u, 16u, 2u) == 0x4011u);
	assert(rdna4hda::pcmFormat(96000u, 24u, 2u) == 0x0831u);
	assert(rdna4hda::pcmFormat(32000u, 16u, 8u) == 0x0A17u);
	assert(rdna4hda::pcmFormat(48000u, 16u, 0u) == 0u);
	assert(rdna4hda::pcmFormat(44101u, 16u, 2u) == 0u);
	assert(rdna4hda::channelStreamId(1u, 0u) == 0x0010u);
	assert(rdna4hda::channelStreamId(3u, 5u) == 0x0035u);

	// Rev3+ single-slot mapping: every HDMI slot gets its own stream channel.
	assert(rdna4hda::atiSlotVerb(0u, true) == 0x0777u);
	assert(rdna4hda::atiSlotVerb(1u, true) == 0x0785u);
	assert(rdna4hda::atiSlotVerb(5u, true) == 0x0787u);
	assert(rdna4hda::atiSlotPayload(0u, 2u, true) == 0x0001u);
	assert(rdna4hda::atiSlotPayload(1u, 2u, true) == 0x0011u);
	assert(rdna4hda::atiSlotPayload(2u, 2u, true) == 0x0000u);
	assert(rdna4hda::atiSlotPayload(7u, 8u, true) == 0x0071u);
	// Older paired mapping: one verb covers two slots with an even channel.
	assert(rdna4hda::atiSlotVerb(1u, false) == 0x0778u);
	assert(rdna4hda::atiSlotPayload(0u, 2u, false) == 0x0001u);
	assert(rdna4hda::atiSlotPayload(1u, 4u, false) == 0x0021u);
	assert(rdna4hda::atiSlotPayload(2u, 4u, false) == 0x0000u);
}

void testBdlAndStream() {
	uint8_t bdl[8u * 16u] {};
	assert(rdna4hda::fillBdl(bdl, 0x100000u, 0x4000u, 0x800u, 8u) == 8u);
	uint32_t lo = 0u;
	memcpy(&lo, bdl, 4u);
	assert(lo == 0x100000u);
	uint32_t flags = 0u;
	memcpy(&flags, bdl + 8u * 16u - 4u, 4u);
	assert(flags == rdna4hda::kBdlIoc);
	assert(rdna4hda::fillBdl(bdl, 0x100000u, 0x4000u, 0x900u, 7u) == 0u);
	assert(rdna4hda::fillBdl(bdl, 0x100000u, 0x4000u, 0x800u, 7u) == 0u);

	MockIo io;
	rdna4hda::Controller<MockIo> ctl(io);
	rdna4hda::Caps caps {};
	assert(ctl.probe(&caps).ok());
	assert(caps.iss == 2u);
	const uint32_t streamIndex = caps.iss;
	rdna4hda::StreamConfig cfg {};
	cfg.streamIndex = streamIndex;
	cfg.bufferBytes = 0x4000u;
	cfg.periodBytes = 0x800u;
	cfg.entries = 8u;
	cfg.format = rdna4hda::pcmFormat(48000u, 16u, 2u);
	cfg.tag = 1u;
	cfg.bdlPhys = 0x200000u;
	assert(ctl.programStream(cfg).ok());
	const uint32_t base = ctl.sdBase(streamIndex);
	assert(base == 0x80u + 0x20u * 2u);
	assert(io.read32(base + 0x08u) == 0x4000u);
	assert(io.read16(base + 0x0Cu) == 7u);
	assert(io.read16(base + 0x12u) == 0x0011u);
	assert(io.read32(base + 0x18u) == 0x200000u);
	assert(ctl.startStream(streamIndex, 1u).ok());
	assert(io.running);
	io.lpib = 0x1234u;
	assert(ctl.readLpib(streamIndex) == 0x1234u);
	assert(ctl.stopStream(streamIndex).ok());
	assert(!io.running);
}

void testMultiSkuStreamIndex() {
	MockIo io;
	io.mem[0x00] = 0x01u;
	io.mem[0x01] = 0x40u; // GCAP: OSS=4, ISS=0
	rdna4hda::Controller<MockIo> ctl(io);
	rdna4hda::Caps caps {};
	assert(ctl.probe(&caps).ok());
	assert(caps.iss == 0u);
	assert(ctl.sdBase(caps.iss) == 0x80u);

	io.mem[0x00] = 0x01u;
	io.mem[0x01] = 0x42u; // GCAP: OSS=4, ISS=2
	rdna4hda::Controller<MockIo> ctl2(io);
	assert(ctl2.probe(&caps).ok());
	assert(caps.iss == 2u);
	assert(ctl2.sdBase(caps.iss) == 0xC0u);
}

void testBadLayoutsAndStatus() {
	MockIo io;
	rdna4hda::Controller<MockIo> ctl(io);
	rdna4hda::StreamConfig cfg {};
	cfg.entries = 0u;
	assert(!ctl.programStream(cfg).ok());
	cfg.entries = 8u;
	cfg.bufferBytes = 0x4000u;
	cfg.periodBytes = 0x801u;
	cfg.format = 0x0011u;
	cfg.bdlPhys = 0x1000u;
	assert(!ctl.programStream(cfg).ok());

	io.mem[0x83] = 0x18u;
	assert(ctl.readStreamStatus(0u) == 0x18u);
}

void testAmdPinInitAndRouteVerbOrdering() {
	auto findVerb = [](const std::vector<Verb> &verbs, uint16_t nid, uint16_t verb,
	                   uint16_t payload) -> int {
		for (size_t i = 0u; i < verbs.size(); ++i) {
			if (verbs[i].nid == nid && verbs[i].verb == verb && verbs[i].payload == payload) {
				return static_cast<int>(i);
			}
		}
		return -1;
	};

	// Rev3+ single-slot stereo with latched HBR_ENABLE bit.
	{
		MockIo io;
		io.revisionId = 0x00100A00u;
		io.hbrControl = rdna4hda::kAtiHbrCapable | rdna4hda::kAtiHbrEnable;
		rdna4hda::Controller<MockIo> ctl(io);
		uint32_t corb[256] {};
		uint32_t rirb[512] {};
		io.corb = corb;
		io.rirb = rirb;
		assert(ctl.probe(nullptr).ok());
		assert(ctl.initCommandRings(0x1000u, 0x2000u, corb, rirb).ok());

		rdna4hda::Topology topo {};
		assert(ctl.discoverTopology(&topo).ok());
		assert(rdna4hda::isAmdSingleSlotCodec(topo));

		io.verbs.clear();
		assert(ctl.initAmdPins(topo).ok());
		for (uint32_t i = 0u; i < topo.pinCount; ++i) {
			const uint16_t pin = topo.pins[i].nid;
			assert(findVerb(io.verbs, pin, rdna4hda::kAtiVerbSetDownmixInfo, 0u) >= 0);
			assert(findVerb(io.verbs, pin, rdna4hda::kAtiVerbSetMultichannelMode,
			                rdna4hda::kAtiMultichannelSingle) >= 0);
		}

		io.verbs.clear();
		rdna4hda::Route route {};
		const uint16_t fmt = rdna4hda::pcmFormat(48000u, 16u, 2u);
		assert(ctl.configureRoute(topo, 1u, 1u, 0u, fmt, 1u, 2u, &route).ok());

		const int idxDigiClear = findVerb(io.verbs, 4u, rdna4hda::kVerbSetDigiConvert1, 0u);
		const int idxCvtCount = findVerb(io.verbs, 4u, rdna4hda::kVerbSetCvtCount, 1u);
		const int idxDownmix = findVerb(io.verbs, 5u, rdna4hda::kAtiVerbSetDownmixInfo, 0u);
		const int idxMode = findVerb(io.verbs, 5u, rdna4hda::kAtiVerbSetMultichannelMode,
		                             rdna4hda::kAtiMultichannelSingle);
		const int idxSlot0 = findVerb(io.verbs, 5u, rdna4hda::kAtiVerbSetMultichannel01, 0x01u);
		const int idxSlot1 = findVerb(io.verbs, 5u, rdna4hda::kAtiVerbSetMultichannel1, 0x11u);
		const int idxSlot7 = findVerb(io.verbs, 5u, rdna4hda::atiSlotVerb(7u, true), 0x00u);
		const int idxCa = findVerb(io.verbs, 5u, rdna4hda::kAtiVerbSetChannelAllocation, 0x00u);
		const int idxRamp = findVerb(io.verbs, 4u, rdna4hda::kAtiVerbSetRampRate, 180u);
		const int idxHbr = findVerb(io.verbs, 5u, rdna4hda::kAtiVerbSetHbrControl,
		                            rdna4hda::kAtiHbrCapable);
		const int idxStream = findVerb(io.verbs, 4u, rdna4hda::kVerbSetStreamId, 0x10u);
		const int idxFmt = findVerb(io.verbs, 4u, rdna4hda::kVerbSetFormat, fmt);
		const int idxPinCtl = findVerb(io.verbs, 5u, rdna4hda::kVerbSetPinCtl,
		                               rdna4hda::kPinCtlOutEnable);
		const int idxDigiOn = findVerb(io.verbs, 4u, rdna4hda::kVerbSetDigiConvert1,
		                               rdna4hda::kDig1Enable);

		assert(idxDigiClear >= 0 && idxCvtCount > idxDigiClear);
		assert(idxDownmix > idxCvtCount && idxMode > idxDownmix);
		assert(idxSlot0 > idxMode && idxSlot1 > idxSlot0 && idxSlot7 > idxSlot1);
		assert(idxCa > idxSlot7);
		assert(idxRamp > idxCa && idxHbr > idxRamp);
		assert(idxStream > idxHbr && idxFmt > idxStream);
		assert(idxPinCtl > idxFmt && idxDigiOn > idxPinCtl);

		// 6-channel 5.1 layout programs slots 0..5 before CA=0x0B and pin/converter enable.
		io.verbs.clear();
		const uint16_t fmt6 = rdna4hda::pcmFormat(48000u, 16u, 6u);
		assert(ctl.configureRoute(topo, 1u, 1u, 0u, fmt6, 1u, 6u, &route).ok());
		const int idxSlot5 = findVerb(io.verbs, 5u, rdna4hda::atiSlotVerb(5u, true), 0x51u);
		const int idxSlot6 = findVerb(io.verbs, 5u, rdna4hda::atiSlotVerb(6u, true), 0x00u);
		const int idxCa6 = findVerb(io.verbs, 5u, rdna4hda::kAtiVerbSetChannelAllocation, 0x0Bu);
		const int idxPin6 = findVerb(io.verbs, 5u, rdna4hda::kVerbSetPinCtl,
		                             rdna4hda::kPinCtlOutEnable);
		assert(idxSlot5 >= 0 && idxSlot6 > idxSlot5 && idxCa6 > idxSlot6 && idxPin6 > idxCa6);
	}

	// Pre-Rev3 paired mapping does not set SINGLE mode or Rev3 ramp rate.
	{
		MockIo io;
		io.revisionId = 0x00100100u;
		rdna4hda::Controller<MockIo> ctl(io);
		uint32_t corb[256] {};
		uint32_t rirb[512] {};
		io.corb = corb;
		io.rirb = rirb;
		assert(ctl.probe(nullptr).ok());
		assert(ctl.initCommandRings(0x1000u, 0x2000u, corb, rirb).ok());

		rdna4hda::Topology topo {};
		assert(ctl.discoverTopology(&topo).ok());
		assert(rdna4hda::isAmdCodec(topo) && !rdna4hda::isAmdSingleSlotCodec(topo));

		io.verbs.clear();
		assert(ctl.initAmdPins(topo).ok());
		assert(findVerb(io.verbs, 5u, rdna4hda::kAtiVerbSetDownmixInfo, 0u) >= 0);
		assert(findVerb(io.verbs, 5u, rdna4hda::kAtiVerbSetMultichannelMode,
		                rdna4hda::kAtiMultichannelSingle) < 0);

		io.verbs.clear();
		const uint16_t fmt = rdna4hda::pcmFormat(48000u, 16u, 2u);
		assert(ctl.configureRoute(topo, 1u, 1u, 0u, fmt, 1u, 2u, nullptr).ok());
		const int idxMode = findVerb(io.verbs, 5u, rdna4hda::kAtiVerbSetMultichannelMode,
		                             rdna4hda::kAtiMultichannelPaired);
		const int idxPair0 = findVerb(io.verbs, 5u, rdna4hda::atiSlotVerb(0u, false), 0x01u);
		const int idxPair3 = findVerb(io.verbs, 5u, rdna4hda::atiSlotVerb(3u, false), 0x00u);
		const int idxCa = findVerb(io.verbs, 5u, rdna4hda::kAtiVerbSetChannelAllocation, 0x00u);
		const int idxPin = findVerb(io.verbs, 5u, rdna4hda::kVerbSetPinCtl,
		                            rdna4hda::kPinCtlOutEnable);
		assert(idxMode >= 0 && idxPair0 > idxMode && idxPair3 > idxPair0);
		assert(idxCa > idxPair3 && idxPin > idxCa);
		assert(findVerb(io.verbs, 4u, rdna4hda::kAtiVerbSetRampRate, 180u) < 0);
		assert(findVerb(io.verbs, 5u, rdna4hda::kAtiVerbSetHbrControl, 0u) < 0);
	}
}

void testShutdownLink() {
	// 1. resetLink() clears WAKEEN=0 alongside INTCTL/INTSTS.
	{
		MockIo io;
		rdna4hda::Controller<MockIo> ctl(io);
		io.write16(rdna4hda::kRegWAKEEN, 0x000Fu);
		io.wakeEnWrites = 0u;
		uint16_t mask = 0u;
		assert(ctl.resetLink(&mask).ok());
		assert(io.wakeEnWrites >= 1u);
		assert(io.read16(rdna4hda::kRegWAKEEN) == 0u);
	}

	// 2. Nominal S5 shutdownLink(): stops CORB/RIRB, clears activeCvt_/WAKEEN,
	//    RW1C STATESTS/INTSTS, clears INTCTL, and drives GCTL.CRST=0 while preserving non-reset bits.
	{
		MockIo io;
		rdna4hda::Controller<MockIo> ctl(io);
		uint32_t corb[256] {};
		uint32_t rirb[512] {};
		io.corb = corb;
		io.rirb = rirb;
		assert(ctl.probe(nullptr).ok());
		assert(ctl.resetLink(nullptr).ok());
		assert(ctl.initCommandRings(0x1000u, 0x2000u, corb, rirb).ok());

		// Configure a live route so activeCvt_ is armed before shutdownLink().
		rdna4hda::Topology topo {};
		assert(ctl.discoverTopology(&topo).ok());
		const uint16_t fmt = rdna4hda::pcmFormat(48000u, 16u, 2u);
		assert(ctl.configureRoute(topo, 1u, 1u, 0xFFFFFFFFu, fmt, 1u, 2u, nullptr).ok());

		io.write16(rdna4hda::kRegWAKEEN, 0x7FFFu);
		io.write32(rdna4hda::kRegINTCTL, 0x80000001u);
		io.write32(rdna4hda::kRegGCTL, rdna4hda::kGctlReset | rdna4hda::kGctlUnsol);
		io.wakeEnWrites = 0u;
		io.stateStsClears = 0u;
		io.intStsClears = 0u;

		const OpResult r = ctl.shutdownLink();
		assert(r.ok());
		assert((io.read8(rdna4hda::kRegCORBCTL) & rdna4hda::kCorbCtlRun) == 0u);
		assert((io.read8(rdna4hda::kRegRIRBCTL) & rdna4hda::kRirbCtlDma) == 0u);
		assert(io.wakeEnWrites >= 1u && io.read16(rdna4hda::kRegWAKEEN) == 0u);
		assert(io.stateStsClears >= 1u);
		assert(io.read32(rdna4hda::kRegINTCTL) == 0u);
		assert(io.intStsClears >= 1u);
		assert((io.read32(rdna4hda::kRegGCTL) & rdna4hda::kGctlReset) == 0u);
		assert((io.read32(rdna4hda::kRegGCTL) & rdna4hda::kGctlUnsol) != 0u);

		// Verify activeCvt_ was cleared so a subsequent stopStream() issues zero CORB/IC verbs.
		io.verbs.clear();
		assert(ctl.stopStream(0u).ok());
		assert(io.verbs.empty());
	}

	// 3. Stuck GCTL.CRST==1 fails closed after bounded <= 1 ms poll, after WAKEEN cleared.
	{
		MockIo io;
		rdna4hda::Controller<MockIo> ctl(io);
		io.write16(rdna4hda::kRegWAKEEN, 0x00FFu);
		io.write32(rdna4hda::kRegGCTL, rdna4hda::kGctlReset);
		io.gctlStuckOne = true;
		io.delayUsTotal = 0u;
		const OpResult r = ctl.shutdownLink();
		assert(!r.ok() && r.err == rdna4hda::Err::Timeout && r.detail == 9u);
		assert(io.read16(rdna4hda::kRegWAKEEN) == 0u);
		assert(io.delayUsTotal == 20u * 50u);
	}

	// 4. Dead PCIe link (GCTL == 0xFFFFFFFF): fail closed immediately with zero polling delay.
	{
		MockIo io;
		rdna4hda::Controller<MockIo> ctl(io);
		io.linkDead = true;
		io.delayUsTotal = 0u;
		const OpResult r = ctl.shutdownLink();
		assert(!r.ok() && r.err == rdna4hda::Err::Timeout && r.detail == 9u);
		assert(io.delayUsTotal == 0u);
	}
}

void testSlowBootRecoveryAndSecondaryAudioFb() {
	// Late GarnetDriver publication wakes HDAU from dormant state after initial timeout.
	assert(rdna4hda::hdau_can_accept_driver_publish(/*bindStarted=*/false, /*dormant=*/false, /*pending=*/false, /*bound=*/false, /*stopping=*/false));
	assert(rdna4hda::hdau_can_accept_driver_publish(/*bindStarted=*/true, /*dormant=*/true, /*pending=*/false, /*bound=*/false, /*stopping=*/false));
	assert(!rdna4hda::hdau_can_accept_driver_publish(/*bindStarted=*/true, /*dormant=*/false, /*pending=*/false, /*bound=*/false, /*stopping=*/false));
	assert(!rdna4hda::hdau_can_accept_driver_publish(/*bindStarted=*/true, /*dormant=*/true, /*pending=*/true, /*bound=*/false, /*stopping=*/false));
	assert(!rdna4hda::hdau_can_accept_driver_publish(/*bindStarted=*/true, /*dormant=*/true, /*pending=*/false, /*bound=*/true, /*stopping=*/false));
	assert(!rdna4hda::hdau_can_accept_driver_publish(/*bindStarted=*/true, /*dormant=*/true, /*pending=*/false, /*bound=*/false, /*stopping=*/true));

	// Audio framebuffer selection falls back to secondary GarnetFramebuffer / GarnetDisplayNub
	// when primary display has no audio sink.
	assert(rdna4hda::hdau_select_audio_fb(/*priExists=*/true, /*priHasAudio=*/true, /*secFb=*/true, /*secNub=*/true)
	       == rdna4hda::AudioFbChoice::Primary);
	assert(rdna4hda::hdau_select_audio_fb(/*priExists=*/true, /*priHasAudio=*/false, /*secFb=*/true, /*secNub=*/true)
	       == rdna4hda::AudioFbChoice::SecondaryFb);
	assert(rdna4hda::hdau_select_audio_fb(/*priExists=*/true, /*priHasAudio=*/false, /*secFb=*/false, /*secNub=*/true)
	       == rdna4hda::AudioFbChoice::SecondaryNub);
	assert(rdna4hda::hdau_select_audio_fb(/*priExists=*/true, /*priHasAudio=*/false, /*secFb=*/false, /*secNub=*/false)
	       == rdna4hda::AudioFbChoice::Primary);
	assert(rdna4hda::hdau_select_audio_fb(/*priExists=*/false, /*priHasAudio=*/false, /*secFb=*/false, /*secNub=*/true)
	       == rdna4hda::AudioFbChoice::SecondaryNub);
	assert(rdna4hda::hdau_select_audio_fb(/*priExists=*/false, /*priHasAudio=*/false, /*secFb=*/false, /*secNub=*/false)
	       == rdna4hda::AudioFbChoice::None);
}

void testMultiheadPinEldPreferenceAndTargetSelection() {
	// 1. Pin selection when pin 0 (NID 3) is absent (PD=0) and secondary pin 2 (NID 7) is present (PD=1, ELDV=1).
	{
		MockIo io;
		io.customPinSense = true;
		io.pinSenseByNid[3] = 0u;          // EP 0: primary DP with no audio (presence=0)
		io.pinSenseByNid[5] = 0u;          // EP 1: absent
		io.pinSenseByNid[7] = 0xC0000000u; // EP 2: secondary HDMI active (PD=1, ELDV=1)
		io.pinSenseByNid[9] = 0u;

		rdna4hda::Controller<MockIo> ctl(io);
		uint32_t corb[256] {};
		uint32_t rirb[512] {};
		io.corb = corb;
		io.rirb = rirb;
		assert(ctl.probe(nullptr).ok());
		assert(ctl.initCommandRings(0x1000u, 0x2000u, corb, rirb).ok());
		rdna4hda::Topology topo {};
		assert(ctl.discoverTopology(&topo).ok());

		uint32_t pinIdx = 99u, presence = 0u;
		// Auto-select (0xFFFFFFFF) picks pin 2 (NID 7, EP 2).
		assert(ctl.selectPin(topo, 0xFFFFFFFFu, &pinIdx, &presence).ok());
		assert(pinIdx == 2u && topo.pins[pinIdx].nid == 7u);
		assert((presence & (rdna4hda::kPinSensePresence | rdna4hda::kPinSenseEldValid)) ==
		       (rdna4hda::kPinSensePresence | rdna4hda::kPinSenseEldValid));

		// Even with stale hint=0, absent pin 0 yields to present pin 2.
		assert(ctl.selectPin(topo, 0u, &pinIdx, &presence).ok());
		assert(pinIdx == 2u && topo.pins[pinIdx].nid == 7u);

		// Explicit endpoint 2 selects pin 2 directly.
		assert(ctl.selectPinForEndpoint(topo, 2u, &pinIdx, &presence).ok());
		assert(pinIdx == 2u && topo.pins[pinIdx].nid == 7u);
	}

	// 2. Auto-select prefers PD=1 + ELDV=1 (secondary pin 3 / NID 9) over PD=1 + ELDV=0 (pin 0 / NID 3).
	{
		MockIo io;
		io.customPinSense = true;
		io.pinSenseByNid[3] = rdna4hda::kPinSensePresence; // PD=1, ELDV=0
		io.pinSenseByNid[9] = rdna4hda::kPinSensePresence | rdna4hda::kPinSenseEldValid; // PD=1, ELDV=1

		rdna4hda::Controller<MockIo> ctl(io);
		uint32_t corb[256] {};
		uint32_t rirb[512] {};
		io.corb = corb;
		io.rirb = rirb;
		assert(ctl.probe(nullptr).ok());
		assert(ctl.initCommandRings(0x1000u, 0x2000u, corb, rirb).ok());
		rdna4hda::Topology topo {};
		assert(ctl.discoverTopology(&topo).ok());

		uint32_t pinIdx = 99u, presence = 0u;
		assert(ctl.selectPin(topo, 0xFFFFFFFFu, &pinIdx, &presence).ok());
		assert(pinIdx == 3u && topo.pins[pinIdx].nid == 9u);

		// Dual simultaneous monitors with PD=1 + ELDV=1: explicit endpoint hint routes to each!
		io.pinSenseByNid[3] = rdna4hda::kPinSensePresence | rdna4hda::kPinSenseEldValid;
		assert(ctl.selectPinForEndpoint(topo, 0u, &pinIdx, &presence).ok());
		assert(pinIdx == 0u && topo.pins[pinIdx].nid == 3u);
		assert(ctl.selectPinForEndpoint(topo, 3u, &pinIdx, &presence).ok());
		assert(pinIdx == 3u && topo.pins[pinIdx].nid == 9u);
	}

	// 3. Multi-display target selection & endpointHint discovery rules.
	assert(rdna4hda::hdau_audio_state_ready("active (HDMI dig2 ep2 48000Hz 2ch)"));
	assert(rdna4hda::hdau_audio_state_ready("ready (DP dig0 ep0 48000Hz 2ch)"));
	assert(!rdna4hda::hdau_audio_state_ready("unsupported"));
	assert(!rdna4hda::hdau_audio_state_ready("disabled"));
	assert(!rdna4hda::hdau_audio_state_ready(nullptr));

	// Primary DP has AudioState="unsupported" (0ch), secondary HDMI nub on EP 2 is ready.
	const rdna4hda::AudioTargetCandidate silentPriPlusSecHdmi[] = {
		{ /*isPrimary=*/true,  /*isNub=*/false, /*hasAudioSink=*/false, /*stateReady=*/false, /*endpoint=*/0u },
		{ /*isPrimary=*/false, /*isNub=*/false, /*hasAudioSink=*/true,  /*stateReady=*/true,  /*endpoint=*/2u },
		{ /*isPrimary=*/false, /*isNub=*/true,  /*hasAudioSink=*/true,  /*stateReady=*/true,  /*endpoint=*/2u },
	};
	// Default endpoint discovery skips silent primary EP 0 and returns secondary EP 2!
	assert(rdna4hda::hdau_pick_default_endpoint(silentPriPlusSecHdmi, 3u) == 2u);
	// Auto target selection picks SecondaryNub (index 2) over thin SecondaryFb (index 1) and silent PrimaryFb (index 0).
	assert(rdna4hda::hdau_select_audio_target(silentPriPlusSecHdmi, 3u, 0xFFFFFFFFu) == 2);
	// Explicit endpoint 2 routes to SecondaryNub (index 2) so kGarnetAudioSetRateMessage hits the nub directly.
	assert(rdna4hda::hdau_select_audio_target(silentPriPlusSecHdmi, 3u, 2u) == 2);

	// Dual simultaneous audio monitors: Primary DP on EP 0 + Secondary HDMI on EP 2 + Tertiary HDMI on EP 3.
	const rdna4hda::AudioTargetCandidate multiAudio[] = {
		{ true,  false, true, true, 0u },
		{ false, true,  true, true, 2u },
		{ false, true,  true, true, 3u },
	};
	assert(rdna4hda::hdau_pick_default_endpoint(multiAudio, 3u) == 0u);
	assert(rdna4hda::hdau_select_audio_target(multiAudio, 3u, 0u) == 0);
	assert(rdna4hda::hdau_select_audio_target(multiAudio, 3u, 2u) == 1);
	assert(rdna4hda::hdau_select_audio_target(multiAudio, 3u, 3u) == 2);

	// When no monitor is audio-ready, default endpoint returns 0xFFFFFFFF (auto-detect via pin sense)
	// and target falls back to PrimaryFb if present.
	const rdna4hda::AudioTargetCandidate noneReady[] = {
		{ true,  false, false, false, 0u },
		{ false, true,  false, false, 0xFFFFFFFFu },
	};
	assert(rdna4hda::hdau_pick_default_endpoint(noneReady, 2u) == 0xFFFFFFFFu);
	assert(rdna4hda::hdau_select_audio_target(noneReady, 2u, 0xFFFFFFFFu) == 0);
}

} // namespace

int main() {
	testProbeAndReset();
	testCorbAndImmediate();
	testTopologyAndRoute();
	testPinSelectionFallbacks();
	testConnectionListRangesAndEndpointMap();
	testPowerStatePolling();
	testFormatEncoding();
	testBdlAndStream();
	testMultiSkuStreamIndex();
	testBadLayoutsAndStatus();
	testAmdPinInitAndRouteVerbOrdering();
	testShutdownLink();
	testSlowBootRecoveryAndSecondaryAudioFb();
	testMultiheadPinEldPreferenceAndTargetSelection();
	printf("hda_controller_test: PASS\n");
	return 0;
}
