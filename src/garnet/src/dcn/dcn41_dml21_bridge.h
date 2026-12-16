#pragma once

#include "dcn41_det_pure.h"

#include <stdint.h>

namespace rdna4dml {

constexpr uint32_t kMaxStreams = 4;
constexpr uint32_t kMaxClocks = 20;
constexpr uint32_t kMaxWatermarks = 4;

enum class Link : uint8_t { HdmiTmds, DpHbr, DpHbr2, DpHbr3, DpUhbr10, DpUhbr13_5, DpUhbr20, DpRbr, HdmiFrl };

struct ClockTable {
	uint32_t count;
	uint32_t kHz[kMaxClocks];
};

struct RefClocks {
	uint32_t dpRefKHz, dchubRefKHz, vcoKHz;
};

struct Soc {
	uint32_t mallMiB;
	uint32_t dramChannels;
	uint32_t dramChannelWidthBytes;
	uint32_t dramTransactionsPerClock;
	ClockTable uclk, fclk, dcfclk, socclk, dispclk, dppclk, dtbclk;
	uint32_t uclkBlackoutNs, fclkBlackoutNs, stutterEnterExitNs, stutterExitNs;
	RefClocks references;
	uint32_t crystalKHz;
};

struct Stream {
	uint32_t hActive, hTotal, hFront, hSync;
	uint32_t vActive, vTotal, vFront, vSync;
	uint32_t pixelKHz, pitchPixels;
	Link link;
	uint8_t bpc, lanes, dscSlices;
	uint16_t dscBppX16, cursorWidth;
	uint8_t srcBytesPerPixel = 0u; // 0 or 4 = 32-bit (ARGB8888/ARGB2101010); 8 = 64-bit FP16 (ABGR16161616F)
	uint8_t swizzleMode      = 0u; // 0 = SW_LINEAR (dml2_sw_linear); 3 = SW_64KB_2D (dml2_sw_64kb_2d)
	bool    dccEnable        = false; // true = GFX12 Inline DCC (requires swizzleMode == 3)
	bool    outputYCbCr420   = false; // true = HDMI TMDS YCbCr 4:2:0 (dml2_420 OPP output)
};

struct Input {
	Soc soc;
	uint32_t count;
	Stream streams[kMaxStreams];
	bool enableFams2, enableSubVp;
	bool gpuvmEnable = false;           // true when any active pipe scans via GPUVM (VMID 15)
	uint32_t gpuvmPageSizeKbytes = 0u;  // 0 = SoC default (256 KiB), or explicit 4 / 256
};

// DCHUB register encodings, not time in nanoseconds.
struct Watermarks {
	uint32_t urgent, srEnter, srExit, uclkPstate, fclkPstate;
	uint32_t tempReadOrPpt, usrRetrain, refcycPerTripToMem, refcycPerMetaTrip;
	uint32_t fracUrgBwNom, fracUrgBwFlip, fracUrgBwMall;
};

struct GlobalSync {
	uint32_t vstartupLines, vupdateOffsetPixels, vupdateWidthPixels, vreadyOffsetPixels;
	uint32_t pstateKeepoutStartLines;
};

struct PipeHubpRegs {
	bool valid;
	uint32_t plane1BaseAddress;
	uint32_t drqExpansionMode, prqExpansionMode, mrqExpansionMode, crqExpansionMode;
	uint32_t chunkSize, minChunkSize, dpteGroupSize, mpteGroupSize, swathHeight, pteRowHeightLinear;
	uint32_t refcycHBlankEnd, dlgVBlankEnd;
	uint32_t minDstYNextStart;
	uint32_t refcycPerHTotal;
	uint32_t refcycXAfterScaler, dstYAfterScaler;
	uint32_t refFreqToPixFreq;
	uint32_t dstYPrefetch, vratioPrefetch, vratioPrefetchC;
	uint32_t dstYPerVmVblank, dstYPerRowVblank;
	uint32_t refcycPerPteGroupVblankL, refcycPerMetaChunkVblankL;
	uint32_t dstYPerVmFlip, dstYPerRowFlip;
	uint32_t refcycPerPteGroupFlipL, refcycPerMetaChunkFlipL;
	uint32_t dstYPerPteRowNomL, refcycPerPteGroupNomL;
	uint32_t dstYPerMetaRowNomL, refcycPerMetaChunkNomL;
	uint32_t refcycPerLineDeliveryPreL, refcycPerLineDeliveryPreC;
	uint32_t refcycPerLineDeliveryL, refcycPerLineDeliveryC;
	uint32_t dstYDeltaDrqLimit;
	uint32_t minTtuVblank, qosLevelFlip;
	uint32_t refcycPerVmGroupVblank, refcycPerVmReqVblank;
	uint32_t refcycPerVmGroupFlip, refcycPerVmReqFlip;
	uint8_t  pteBufferMode;
	uint8_t  vmpgBigkFragSize;
};

constexpr uint32_t kMcacheIdUnassigned     = 0xFu;
constexpr uint32_t kMcacheSplitUndefined   = 0xFFFFu;

struct PipeMcacheRegs {
	bool     valid;
	bool     dccEnabled;
	uint8_t  mcacheIdFirst;
	uint8_t  mcacheIdSecond;
	uint16_t splitLocation;
	uint8_t  mallMcacheIdFirst;
	uint8_t  mallMcacheIdSecond;
	uint16_t mallSplitLocation;
};

struct StreamResult {
	uint32_t dppCount, odmCount, pstateMethod;
	uint32_t detSegments[kMaxStreams], phantomDetSegments[kMaxStreams];
	uint32_t surfaceMallBytes, svpMallBytes;
	bool phantom;
	uint8_t fams2Base[48], fams2Sub[20];
	struct PhantomVertical {
		uint32_t active, total, frontPorch;
	} phantomVertical;
	rdna4det::HubpTtuTiming phantomLumaTtu[kMaxStreams];
	rdna4det::HubpTtuTiming lumaTtu[kMaxStreams];
	PipeHubpRegs mainHubpRegs[kMaxStreams];
	PipeHubpRegs phantomHubpRegs[kMaxStreams];
	PipeMcacheRegs mcache[kMaxStreams];
	GlobalSync globalSync, phantomGlobalSync;
};

struct Result {
	uint32_t compbufSegments, watermarkCount;
	uint32_t compbufReservedSpace64B;
	uint32_t pstateStallThreshold;
	bool allowSdpifRateLimitWhenCstateReq;
	Watermarks watermarks[kMaxWatermarks];
	StreamResult streams[kMaxStreams];
	bool uclkPstateSupported, fclkPstateSupported, fams2Required;
	uint8_t fams2Global[28];
};

// One unscaled, linear ARGB8888 plane per stream. FAMS2 outputs lack the final
// OTG/HUBP mapping and must not be submitted as firmware commands.
bool solve(const Input &input, Result &result);

} // namespace rdna4dml
