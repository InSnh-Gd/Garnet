// GarnetHDAU.cpp: RDNA4 PCIe HD Audio controller (display function .1).
//
// The controller owns the HDA register block, CORB/RIRB, codec routing and a
// single cyclic output stream. A userspace HAL plug-in maps the PCM buffer and
// the read-only telemetry page through GarnetHDAUUserClient; the kernel never
// copies audio frames itself.

#include "GarnetHDAU.h"

#include <IOKit/IODMACommand.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/pci/IOPCIFamilyDefinitions.h>
#include <kern/clock.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/kauth.h>

#include "../amd/amdgpu_asic.h"
#include "../amd/garnet_s3_lifecycle.hpp"
#include "GarnetAudioRate.h"
#include "GarnetHDAUUserClient.h"

extern bool garnet_boot_watchdog_is_parked(uint32_t *outCount);

#define super IOService

namespace {

constexpr uint32_t kBarBytes = 16u * 1024u;
constexpr uint32_t kCmdBytes = 4096u;
constexpr uint32_t kRirbOffset = 2048u;
// 192 KiB (8 x 24 KiB 128B-aligned periods) divides evenly into 2/4/6/8-ch
// S16 frames with >= 12288 frames (> 10923 CoreAudio ZeroTimeStampPeriod min).
constexpr uint32_t kPcmBytes = kGarnetHDAUPcmBufferBytes;
constexpr uint32_t kPeriodBytes = kGarnetHDAUPeriodBytes;
constexpr uint32_t kBdlEntries = kGarnetHDAUBdlEntries;
constexpr uint32_t kCtrlBytes = 4096u;
constexpr uint32_t kTimerMs = 2u;
constexpr uint32_t kTelemetryEveryTicks = 125u;
constexpr uint64_t kDmaMask32 = 0x00000000FFFFF000ull;
constexpr uint32_t kSdStsErrorMask = 0x18u; // FIFO error | descriptor error
constexpr uid_t kCoreAudioDaemonUid = 202u;
constexpr uint16_t kPciStatusReg = 0x06u;
constexpr uint16_t kPciCapabilitiesPtrReg = 0x34u;
constexpr uint16_t kPciStatusCapList = 0x0010u;
constexpr uint8_t kPciCapIdPcie = 0x10u;
constexpr uint16_t kPcieDeviceControlOffset = 0x08u;
constexpr uint16_t kPcieDevCtlNoSnoopEnable = 0x0800u;

#define HDA_LOG(fmt, ...) IOLog("GarnetHDAU: " fmt, ##__VA_ARGS__)

const char *declineReasonName(rdna4hda::ProbeDeclineReason r) {
	switch (r) {
	case rdna4hda::ProbeDeclineReason::None:           return "admit";
	case rdna4hda::ProbeDeclineReason::GarnetDisabled: return "garnet=0";
	case rdna4hda::ProbeDeclineReason::AudioDisabled:  return "garnet-audio=0";
	case rdna4hda::ProbeDeclineReason::WatchdogParked: return "watchdog-parked";
	}
	return "unknown";
}

bool hdauAdmitBoot(IOPCIDevice *pci, const char *who) {
	uint32_t garnetArg = 1u;
	const bool garnetPresent = PE_parse_boot_argn("garnet", &garnetArg, sizeof(garnetArg));
	uint32_t audioArg = 1u;
	const bool audioPresent = PE_parse_boot_argn("garnet-audio", &audioArg, sizeof(audioArg));
	const bool garnetDisabled = garnetPresent && garnetArg == 0u;
	const bool audioDisabled = audioPresent && audioArg == 0u;
	uint32_t wdCount = 0u;
	const bool wdParked = (!garnetDisabled && !audioDisabled)
	    ? garnet_boot_watchdog_is_parked(&wdCount)
	    : false;
	const rdna4hda::ProbeDeclineReason reason =
	    rdna4hda::probe_gate(garnetPresent, garnetArg, audioPresent, audioArg, wdParked);
	if (reason != rdna4hda::ProbeDeclineReason::None) {
		uint16_t vendor = 0u, device = 0u;
		uint8_t rev = 0u;
		if (pci) {
			const uint32_t vd = pci->configRead32(kIOPCIConfigVendorID);
			vendor = static_cast<uint16_t>(vd & 0xFFFFu);
			device = static_cast<uint16_t>(vd >> 16);
			rev = static_cast<uint8_t>(pci->configRead32(kIOPCIConfigRevisionID) & 0xFFu);
		}
		HDA_LOG("%s: declined PCI %04x:%04x rev 0x%02x (%s, watchdog=%u)\n",
		        who ? who : "probe", vendor, device, rev, declineReasonName(reason), wdCount);
		return false;
	}
	return true;
}

bool allocDmaBuffer(IOBufferMemoryDescriptor **outMd, void **outCpu,
                    uint32_t bytes, IOOptionBits cacheMode) {
	IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task,
	    kIODirectionInOut | kIOMemoryPhysicallyContiguous |
	        kIOMemoryKernelUserShared | kIOMemoryMapperNone | cacheMode,
	    static_cast<mach_vm_size_t>(bytes), kDmaMask32);
	if (!md) return false;
	if (md->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		md->release();
		return false;
	}
	void *cpu = md->getBytesNoCopy();
	if (!cpu) {
		(void)md->complete(kIODirectionInOut);
		md->release();
		return false;
	}
	*outMd = md;
	*outCpu = cpu;
	return true;
}

// Translate a prepared DMA buffer into its controller-visible address. The
// command is retained for the lifetime of the buffer so an IOMMU mapping, if
// one exists, stays live for the whole stream.
bool mapDmaAddress(IODMACommand **outCmd, IOBufferMemoryDescriptor *md,
                   uint32_t addressBits, uint64_t *outAddress) {
	if (!outCmd || !md || !outAddress) return false;
	IODMACommand *cmd = IODMACommand::withSpecification(
	    kIODMACommandOutputHost64, static_cast<UInt8>(addressBits), 0,
	    IODMACommand::kMapped, 0, 128);
	if (!cmd) return false;
	if (cmd->setMemoryDescriptor(md, false) != kIOReturnSuccess) {
		cmd->release();
		return false;
	}
	const UInt64 length = static_cast<UInt64>(md->getLength());
	if (cmd->prepare(0, length) != kIOReturnSuccess) {
		(void)cmd->clearMemoryDescriptor(false);
		cmd->release();
		return false;
	}
	UInt64 offset = 0;
	IODMACommand::Segment64 seg {};
	UInt32 segments = 1;
	const kern_return_t kr = cmd->gen64IOVMSegments(&offset, &seg, &segments);
	if (kr != kIOReturnSuccess || segments != 1 || offset < length ||
	    seg.fLength < length || seg.fIOVMAddr == 0ull ||
	    (seg.fIOVMAddr & 127ull) != 0ull) {
		HDA_LOG("DMA map failed kr=%#x segs=%u off=%llu len=%llu/%llu\n",
		        kr, segments, (unsigned long long)offset,
		        (unsigned long long)seg.fLength, (unsigned long long)length);
		(void)cmd->complete();
		(void)cmd->clearMemoryDescriptor(false);
		cmd->release();
		return false;
	}
	*outCmd = cmd;
	*outAddress = seg.fIOVMAddr;
	return true;
}

void releaseDmaCommand(IODMACommand *&cmd) {
	if (!cmd) return;
	(void)cmd->complete();
	(void)cmd->clearMemoryDescriptor(false);
	cmd->release();
	cmd = nullptr;
}

void releaseBuffer(IOBufferMemoryDescriptor *&md) {
	if (!md) return;
	(void)md->complete(kIODirectionInOut);
	md->release();
	md = nullptr;
}

void clearPcieNoSnoop(IOPCIDevice *pci) {
	if (!pci) return;
	if ((pci->configRead16(kPciStatusReg) & kPciStatusCapList) == 0u) return;
	uint32_t cap = pci->configRead16(kPciCapabilitiesPtrReg) & 0xffu;
	for (uint32_t seen = 0u; seen < 48u && cap >= 0x40u && cap <= 0xF6u &&
	                       (cap & 3u) == 0u; ++seen) {
		const uint16_t header = pci->configRead16(static_cast<uint8_t>(cap));
		if ((header & 0xffu) == kPciCapIdPcie) {
			const uint16_t devCtl =
			    pci->configRead16(static_cast<uint8_t>(cap + kPcieDeviceControlOffset));
			if ((devCtl & kPcieDevCtlNoSnoopEnable) != 0u) {
				pci->configWrite16(
				    static_cast<uint8_t>(cap + kPcieDeviceControlOffset),
				    static_cast<uint16_t>(devCtl & ~kPcieDevCtlNoSnoopEnable));
				HDA_LOG("cleared PCIe NoSnoopEn\n");
			}
			return;
		}
		cap = (header >> 8) & 0xffu;
	}
}

} // namespace

OSDefineMetaClassAndStructors(GarnetHDAU, IOService)

uint8_t GarnetHDAUIo::read8(uint32_t off) const { return dev->mmioRead8(off); }
uint16_t GarnetHDAUIo::read16(uint32_t off) const { return dev->mmioRead16(off); }
uint32_t GarnetHDAUIo::read32(uint32_t off) const { return dev->mmioRead32(off); }
void GarnetHDAUIo::write8(uint32_t off, uint8_t value) { dev->mmioWrite8(off, value); }
void GarnetHDAUIo::write16(uint32_t off, uint16_t value) { dev->mmioWrite16(off, value); }
void GarnetHDAUIo::write32(uint32_t off, uint32_t value) { dev->mmioWrite32(off, value); }
void GarnetHDAUIo::delayUs(uint32_t us) { dev->mmioDelayUs(us); }
void GarnetHDAUIo::ioBarrier() { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

bool GarnetHDAU::init(OSDictionary *properties) {
	if (!super::init(properties)) return false;
	fLock = IOLockAlloc();
	fOpLock = IOLockAlloc();
	if (!fLock || !fOpLock) return false;
	return true;
}

bool GarnetHDAU::initBar(IOService *provider) {
	(void)provider;
	if (!fPci) return false;
	if ((fPci->configRead32(kIOPCIConfigBaseAddress0) & 0x1u) != 0u) {
		HDA_LOG("BAR0 is not a memory BAR\n");
		return false;
	}
	fBarMap = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, 0);
	if (!fBarMap || fBarMap->getLength() < kBarBytes) {
		HDA_LOG("BAR0 map failed (len=%llu)\n",
		        fBarMap ? (unsigned long long)fBarMap->getLength() : 0ull);
		if (fBarMap) {
			fBarMap->release();
			fBarMap = nullptr;
		}
		return false;
	}
	fMmio = reinterpret_cast<volatile uint8_t *>(fBarMap->getVirtualAddress());
	fMmioLength = static_cast<uint32_t>(fBarMap->getLength());
	return fMmio != nullptr && fMmioLength >= kBarBytes;
}

bool GarnetHDAU::initBuffers() {
	void *cmdCpu = nullptr;
	void *pcmCpu = nullptr;
	void *bdlCpu = nullptr;
	void *ctrlCpu = nullptr;
	if (!allocDmaBuffer(&fCmdBuf, &cmdCpu, kCmdBytes, kIOMapInhibitCache) ||
	    !allocDmaBuffer(&fPcmBuf, &pcmCpu, kPcmBytes, kIOMapWriteCombineCache) ||
	    !allocDmaBuffer(&fBdlBuf, &bdlCpu, kCtrlBytes, kIOMapInhibitCache) ||
	    !allocDmaBuffer(&fCtrlBuf, &ctrlCpu, kCtrlBytes, 0u)) {
		HDA_LOG("DMA buffer allocation failed\n");
		return false;
	}
	fCorb = static_cast<uint32_t *>(cmdCpu);
	fRirb = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(cmdCpu) + kRirbOffset);
	fPcm = static_cast<int16_t *>(pcmCpu);
	fBdl = static_cast<uint8_t *>(bdlCpu);
	fCtrl = static_cast<volatile struct garnet_hda_control *>(ctrlCpu);
	memset(static_cast<void *>(fCorb), 0, kCmdBytes);
	memset(fPcm, 0, kPcmBytes);
	memset(fBdl, 0, kBdlEntries * rdna4hda::kBdlEntryBytes);
	memset(ctrlCpu, 0, kCtrlBytes);
	fCtrl->magic = GARNET_HDA_UC_MAGIC;
	fCtrl->version = GARNET_HDA_UC_VERSION;

	const uint32_t bits = fCaps.ok64 ? 64u : 32u;
	if (!mapDmaAddress(&fCmdDma, fCmdBuf, bits, &fCmdPhys) ||
	    !mapDmaAddress(&fPcmDma, fPcmBuf, bits, &fPcmPhys) ||
	    !mapDmaAddress(&fBdlDma, fBdlBuf, bits, &fBdlPhys)) {
		return false;
	}
	HDA_LOG("DMA cmd=%#llx pcm=%#llx bdl=%#llx (%u-bit)\n",
	        (unsigned long long)fCmdPhys, (unsigned long long)fPcmPhys,
	        (unsigned long long)fBdlPhys, bits);
	return true;
}

bool GarnetHDAU::initController() {
	uint16_t codecMask = 0u;
	rdna4hda::OpResult r = fCtl.resetLink(&codecMask);
	if (!r.ok()) {
		HDA_LOG("link reset failed err=%u detail=%u\n", (unsigned)r.err, r.detail);
		return false;
	}
	fCodecMask = codecMask;
	if (codecMask == 0u) {
		HDA_LOG("no codec present in STATESTS; topology deferred\n");
	}
	r = fCtl.initCommandRings(fCmdPhys, fCmdPhys + kRirbOffset, fCorb, fRirb);
	if (!r.ok()) {
		HDA_LOG("CORB/RIRB init failed err=%u detail=%u\n",
		        (unsigned)r.err, r.detail);
		return false;
	}
	fStreamIndex = fCaps.iss;
	if (fStreamIndex >= 15u) {
		HDA_LOG("invalid output stream index %u\n", fStreamIndex);
		return false;
	}
	// Capture streams occupy the first ISS tags. Give the output stream the
	// next tag so it cannot collide with an input stream on a controller with
	// a nonzero input-stream count; this is tag 1 on the RDNA4 HDAU.
	fTag = static_cast<uint8_t>(fStreamIndex + 1u);
	return true;
}

bool GarnetHDAU::initCodec() {
	const rdna4hda::OpResult r = fCtl.discoverTopology(&fTopo, fCodecMask);
	if (!r.ok()) {
		HDA_LOG("codec topology discovery failed err=%u detail=%u\n",
		        (unsigned)r.err, r.detail);
		return false;
	}
	(void)fCtl.initAmdPins(fTopo);
	HDA_LOG("codec addr=%u vendor=%#x afg=%u cvts=%u pins=%u\n",
	        fTopo.codecAddr, fTopo.vendorId, fTopo.afgNid,
	        fTopo.converterCount, fTopo.pinCount);
	for (uint32_t i = 0u; i < fTopo.pinCount; ++i) {
		HDA_LOG("pin[%u] nid=%u caps=%#x pinCaps=%#x endpoint=%u\n", i,
		        fTopo.pins[i].nid, fTopo.pins[i].caps, fTopo.pins[i].pinCaps,
		        rdna4hda::amdPinEndpoint(fTopo.pins[i].nid));
	}
	return true;
}

bool GarnetHDAU::configureFormatLocked(uint32_t rateHz, uint32_t channels,
                                      uint32_t bits, uint32_t endpointHint) {
	if (bits != 16u || channels < 2u || channels > 8u || (channels & 1u) != 0u) {
		HDA_LOG("unsupported format %uch/%ubit\n", channels, bits);
		return false;
	}
	const uint16_t format = rdna4hda::pcmFormat(rateHz, bits, channels);
	if (format == 0u) {
		HDA_LOG("unsupported rate %u\n", rateHz);
		return false;
	}
	uint32_t pinIndex = 0u;
	uint32_t presence = 0u;
	rdna4hda::OpResult r =
	    fCtl.selectPinForEndpoint(fTopo, endpointHint, &pinIndex, &presence);
	if (!r.ok()) {
		HDA_LOG("no usable display pin (endpoint=%u)\n", endpointHint);
		return false;
	}
	uint32_t cvtIndex = 0u;
	uint32_t connectSel = 0xFFFFFFFFu;
	r = fCtl.selectConverter(fTopo, pinIndex, &cvtIndex, &connectSel);
	if (!r.ok()) {
		HDA_LOG("no converter for pin index %u\n", pinIndex);
		return false;
	}
	const uint16_t newPin = fTopo.pins[pinIndex].nid;
	const uint16_t newCvt = fTopo.converters[cvtIndex].nid;
	for (uint32_t i = 0u; i < fTopo.pinCount; ++i) {
		if (fTopo.pins[i].nid != newPin) {
			(void)fCtl.command(fTopo.codecAddr, fTopo.pins[i].nid,
			                   rdna4hda::kVerbSetPinCtl, 0u, nullptr);
		}
	}
	for (uint32_t i = 0u; i < fTopo.converterCount; ++i) {
		if (fTopo.converters[i].nid != newCvt) {
			(void)fCtl.command(fTopo.codecAddr, fTopo.converters[i].nid,
			                   rdna4hda::kVerbSetStreamId,
			                   rdna4hda::channelStreamId(0u, 0u), nullptr);
		}
	}

	rdna4hda::Route route {};
	r = fCtl.configureRoute(fTopo, pinIndex, cvtIndex, connectSel, format,
	                        fTag, static_cast<uint8_t>(channels), &route);
	if (!r.ok()) {
		HDA_LOG("route configuration failed err=%u detail=%u\n",
		        (unsigned)r.err, r.detail);
		return false;
	}
	route.presence = presence;
	fRoute = route;
	fRouteValid = true;
	if (rdna4hda::isAmdCodec(fTopo)) {
		const bool singleSlot = rdna4hda::isAmdSingleSlotCodec(fTopo);
		uint32_t caRb = 0u, modeRb = 0u, slot0Rb = 0u, slot1Rb = 0u, hbrRb = 0u;
		(void)fCtl.command(fTopo.codecAddr, route.pinNid,
		                   rdna4hda::kAtiVerbGetChannelAllocation, 0u, &caRb);
		(void)fCtl.command(fTopo.codecAddr, route.pinNid,
		                   rdna4hda::kAtiVerbGetMultichannelMode, 0u, &modeRb);
		(void)fCtl.command(fTopo.codecAddr, route.pinNid,
		                   rdna4hda::kAtiVerbGetMultichannel01, 0u, &slot0Rb);
		(void)fCtl.command(fTopo.codecAddr, route.pinNid,
		                   singleSlot ? rdna4hda::kAtiVerbGetMultichannel1
		                              : rdna4hda::kAtiVerbGetMultichannel23,
		                   0u, &slot1Rb);
		(void)fCtl.command(fTopo.codecAddr, route.pinNid,
		                   rdna4hda::kAtiVerbGetHbrControl, 0u, &hbrRb);
		HDA_LOG("ati-slots pin=%u rev=%#x single=%u ca=%#x mode=%#x slot0=%#x slot1=%#x hbr=%#x\n",
		        route.pinNid, fTopo.revisionId, singleSlot ? 1u : 0u, caRb,
		        modeRb, slot0Rb, slot1Rb, hbrRb);
	}
	fSampleRate = rateHz;
	fChannels = channels;
	fBits = bits;
	fFormat = format;
	fFrameBytes = channels * (bits / 8u);
	fPcmFrames = kPcmBytes / fFrameBytes;
	fEndpointHint = endpointHint;
	HDA_LOG("route pin=%u cvt=%u connect=%u presence=%#x fmt=%#x frames=%u\n",
	        route.pinNid, route.cvtNid, route.connectSel, presence, format,
	        fPcmFrames);
	return fPcmFrames > 0u;
}

bool GarnetHDAU::programStreamLocked() {
	memset(fPcm, 0, kPcmBytes);
	if (rdna4hda::fillBdl(fBdl, fPcmPhys, kPcmBytes, kPeriodBytes,
	                      kBdlEntries) == 0u) {
		fErrors++;
		return false;
	}
	rdna4hda::StreamConfig cfg {};
	cfg.streamIndex = fStreamIndex;
	cfg.bufferBytes = kPcmBytes;
	cfg.periodBytes = kPeriodBytes;
	cfg.entries = kBdlEntries;
	cfg.format = fFormat;
	cfg.tag = fTag;
	cfg.bdlPhys = fBdlPhys;
	const rdna4hda::OpResult r = fCtl.programStream(cfg);
	if (!r.ok()) {
		HDA_LOG("stream programming failed err=%u detail=%u\n",
		        (unsigned)r.err, r.detail);
		fErrors++;
		return false;
	}
	return true;
}

bool GarnetHDAU::startStreamLocked() {
	if (!programStreamLocked()) return false;
	fLastFrame = 0u;
	fWrapCount = 0u;
	fFramesPlayed = 0ull;
	fZeroSampleTime = 0ull;
	fZeroHostTime = 0ull;
	fPlayHostTime = 0ull;
	fLpibBytes = 0u;
	fStreamStatus = 0u;
	fPublishTick = 0u;
	fHaveLpib = false;
	fGeneration++;
	if (fGeneration == 0u) fGeneration = 1u;
	publishControlLocked(true);
	const rdna4hda::OpResult r = fCtl.startStream(fStreamIndex, fTag);
	if (!r.ok()) {
		HDA_LOG("stream start failed err=%u detail=%u\n",
		        (unsigned)r.err, r.detail);
		fErrors++;
		publishControlLocked(true);
		return false;
	}
	const uint64_t startAbs = mach_absolute_time();
	fPlayHostTime = startAbs;
	fZeroHostTime = startAbs;
	fRunning = 1u;
	publishTelemetryLocked(true);
	if (fTimer && __atomic_load_n(&fReady, __ATOMIC_ACQUIRE) != 0u && !fSuspended) {
		(void)fTimer->setTimeoutMS(kTimerMs);
	}
	return true;
}

void GarnetHDAU::stopStreamLocked() {
	if (fTimer) {
		(void)fTimer->cancelTimeout();
	}
	if (fMmio) {
		(void)fCtl.stopStream(fStreamIndex);
	}
	fRunning = 0u;
	publishTelemetryLocked(true);
}

void GarnetHDAU::updateTelemetryLocked() {
	if (fRunning == 0u) return;
	uint32_t lpib = fCtl.readLpib(fStreamIndex);
	const uint64_t nowAbs = mach_absolute_time();
	const uint32_t status = fCtl.readStreamStatus(fStreamIndex);
	if (lpib >= kPcmBytes) lpib = 0u;
	const uint32_t frame = (fFrameBytes != 0u) ? (lpib / fFrameBytes) : 0u;
	bool wrapped = false;
	if (fHaveLpib && frame < fLastFrame) {
		fWrapCount++;
		wrapped = true;
	}
	fLastFrame = frame;
	fHaveLpib = true;
	fFramesPlayed = static_cast<uint64_t>(fWrapCount) * fPcmFrames + frame;
	fPlayHostTime = nowAbs;
	if (wrapped && fSampleRate != 0u) {
		const uint64_t offsetNs =
		    (static_cast<uint64_t>(frame) * 1000000000ull) / fSampleRate;
		uint64_t offsetAbs = 0ull;
		nanoseconds_to_absolutetime(offsetNs, &offsetAbs);
		uint64_t wrapAbs = (nowAbs > offsetAbs) ? (nowAbs - offsetAbs) : nowAbs;
		if (wrapAbs <= fZeroHostTime) wrapAbs = fZeroHostTime + 1ull;
		fZeroSampleTime = static_cast<uint64_t>(fWrapCount) * fPcmFrames;
		fZeroHostTime = wrapAbs;
	}
	fLpibBytes = lpib;
	fStreamStatus = status;
	if ((status & kSdStsErrorMask) != 0u) {
		fErrors++;
		mmioWrite8(fCtl.sdBase(fStreamIndex) + rdna4hda::kSdSts,
		           static_cast<uint8_t>(kSdStsErrorMask));
	}
}

void GarnetHDAU::publishControlLocked(bool force) {
	(void)force;
	if (!fCtrl) return;
	uint32_t seq = __atomic_load_n(&fCtrl->seq, __ATOMIC_RELAXED);
	if ((seq & 1u) != 0u) seq++;
	__atomic_store_n(&fCtrl->seq, seq + 1u, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	fCtrl->magic = GARNET_HDA_UC_MAGIC;
	fCtrl->version = GARNET_HDA_UC_VERSION;
	fCtrl->generation = fGeneration;
	fCtrl->stream_state = (fRunning != 0u) ? 1u : 0u;
	fCtrl->lpib_bytes = fLpibBytes;
	fCtrl->play_frame = fLastFrame;
	fCtrl->stream_status = fStreamStatus;
	fCtrl->errors = fErrors;
	fCtrl->play_sample_time = fFramesPlayed;
	fCtrl->play_host_time = fPlayHostTime ? fPlayHostTime : mach_absolute_time();
	fCtrl->frames_played = fFramesPlayed;
	fCtrl->total_wraps = fWrapCount;
	fCtrl->zero_sample_time = fZeroSampleTime;
	fCtrl->zero_host_time = fZeroHostTime;
	__atomic_thread_fence(__ATOMIC_RELEASE);
	__atomic_store_n(&fCtrl->seq, seq + 2u, __ATOMIC_RELAXED);
}

void GarnetHDAU::publishTelemetryLocked(bool force) {
	updateTelemetryLocked();
	publishControlLocked(force);
	if (!force) return;
	char state[224];
	snprintf(state, sizeof(state),
	         "%s codec=%06x afg=%u pin=%u cvt=%u presence=%#x fmt=%#06x %uHz/%uch "
	         "lpib=%u/%u frames=%llu wraps=%u errs=%u",
	         (fRunning != 0u) ? "running" : "stopped", fTopo.vendorId,
	         fTopo.afgNid, fRoute.pinNid, fRoute.cvtNid, fRoute.presence,
	         fFormat, fSampleRate, fChannels, fLpibBytes, kPcmBytes,
	         (unsigned long long)fFramesPlayed, fWrapCount, fErrors);
	setProperty("Garnet,HDAState", state);
	setProperty("Garnet,HDARunning", fRunning != 0u);
	setProperty("Garnet,HDAStreamIndex", static_cast<unsigned long long>(fStreamIndex), 32u);
	setProperty("Garnet,HDAFormat", static_cast<unsigned long long>(fFormat), 32u);
	setProperty("Garnet,HDASampleRate", static_cast<unsigned long long>(fSampleRate), 32u);
	setProperty("Garnet,HDAChannels", static_cast<unsigned long long>(fChannels), 32u);
	setProperty("Garnet,HDAPinNid", static_cast<unsigned long long>(fRoute.pinNid), 32u);
	setProperty("Garnet,HDACvtNid", static_cast<unsigned long long>(fRoute.cvtNid), 32u);
	setProperty("Garnet,HDALpibBytes", static_cast<unsigned long long>(fLpibBytes), 32u);
	setProperty("Garnet,HDAStreamStatus", static_cast<unsigned long long>(fStreamStatus), 32u);
	setProperty("Garnet,HDAPlayFrame", static_cast<unsigned long long>(fLastFrame), 32u);
	setProperty("Garnet,HDAFramesPlayed", fFramesPlayed, 64u);
	setProperty("Garnet,HDAWraps", static_cast<unsigned long long>(fWrapCount), 32u);
	setProperty("Garnet,HDAErrors", static_cast<unsigned long long>(fErrors), 32u);
	setProperty("Garnet,HDAGeneration", static_cast<unsigned long long>(fGeneration), 32u);
}

void GarnetHDAU::telemetryTrampoline(OSObject *target, IOTimerEventSource *sender) {
	(void)sender;
	if (target) static_cast<GarnetHDAU *>(target)->telemetryFired();
}

void GarnetHDAU::telemetryFired() {
	if (__atomic_load_n(&fReady, __ATOMIC_ACQUIRE) == 0u || !fLock) return;
	bool rearm = false;
	IOLockLock(fLock);
	if (__atomic_load_n(&fReady, __ATOMIC_ACQUIRE) != 0u && !fSuspended && fRunning != 0u) {
		fPublishTick++;
		publishTelemetryLocked((fPublishTick % kTelemetryEveryTicks) == 0u);
		rearm = (fTimer != nullptr);
	}
	IOLockUnlock(fLock);
	if (rearm && __atomic_load_n(&fReady, __ATOMIC_ACQUIRE) != 0u && fTimer) {
		(void)fTimer->setTimeoutMS(kTimerMs);
	}
}

IOReturn GarnetHDAU::stopTimerAction(OSObject *owner, void *arg0, void *arg1, void *, void *) {
	GarnetHDAU *self = OSDynamicCast(GarnetHDAU, owner);
	IOTimerEventSource *timer = static_cast<IOTimerEventSource *>(arg0);
	IOWorkLoop *wl = static_cast<IOWorkLoop *>(arg1);
	if (self && timer) {
		(void)timer->cancelTimeout();
		timer->disable();
		if (wl) (void)wl->removeEventSource(timer);
	}
	return kIOReturnSuccess;
}

void GarnetHDAU::detachTimerUnlocked() {
	IOTimerEventSource *timer = nullptr;
	IOWorkLoop *wl = nullptr;
	if (fLock) {
		IOLockLock(fLock);
		timer = fTimer;
		fTimer = nullptr;
		wl = fWorkLoop;
		if (wl) wl->retain();
		IOLockUnlock(fLock);
	} else {
		timer = fTimer;
		fTimer = nullptr;
		wl = fWorkLoop;
		if (wl) wl->retain();
	}
	if (timer) {
		if (wl) {
			(void)wl->runAction(&GarnetHDAU::stopTimerAction, this, timer, wl);
		} else {
			(void)timer->cancelTimeout();
			timer->disable();
		}
		timer->release();
	}
	if (wl) wl->release();
}

void GarnetHDAU::publishStaticProperties() {
	setProperty("Garnet,HDAVersion", "HDA 1.0a");
	setProperty("Garnet,HDACodecVendorId", static_cast<unsigned long long>(fTopo.vendorId), 32u);
	setProperty("Garnet,HDACodecAddress", static_cast<unsigned long long>(fTopo.codecAddr), 32u);
	setProperty("Garnet,HDAAfgNid", static_cast<unsigned long long>(fTopo.afgNid), 32u);
	setProperty("Garnet,HDAStreamIndex", static_cast<unsigned long long>(fStreamIndex), 32u);
	setProperty("Garnet,HDAFormat", static_cast<unsigned long long>(fFormat), 32u);
	setProperty("Garnet,HDABufferBytes", static_cast<unsigned long long>(kPcmBytes), 32u);
	setProperty("Garnet,HDAPeriodBytes", static_cast<unsigned long long>(kPeriodBytes), 32u);
	setProperty("Garnet,HDABdlEntries", static_cast<unsigned long long>(kBdlEntries), 32u);
}

void GarnetHDAU::fillInfoLocked(struct garnet_hda_info *info) const {
	if (!info) return;
	memset(info, 0, sizeof(*info));
	info->magic = GARNET_HDA_UC_MAGIC;
	info->version = GARNET_HDA_UC_VERSION;
	info->sample_rate_hz = fSampleRate;
	info->channels = fChannels;
	info->bytes_per_frame = fFrameBytes;
	info->buffer_frames = fPcmFrames;
	info->buffer_bytes = kPcmBytes;
	info->bdl_entries = kBdlEntries;
	info->stream_index = fStreamIndex;
	info->format = fFormat;
	info->stream_tag = fTag;
	info->codec_vendor_id = fTopo.vendorId;
	info->afg_nid = fTopo.afgNid;
	info->pin_nid = fRoute.pinNid;
	info->cvt_nid = fRoute.cvtNid;
}

void GarnetHDAU::fillStatusLocked(struct garnet_hda_status *status) {
	if (!status) return;
	memset(status, 0, sizeof(*status));
	status->magic = GARNET_HDA_UC_MAGIC;
	status->version = GARNET_HDA_UC_VERSION;
	status->stream_state = (fRunning != 0u) ? 1u : 0u;
	status->lpib_bytes = fLpibBytes;
	status->play_frame = fLastFrame;
	status->stream_status = fStreamStatus;
	status->errors = fErrors;
	status->generation = fGeneration;
	status->play_sample_time = fFramesPlayed;
	status->play_host_time = fPlayHostTime ? fPlayHostTime : mach_absolute_time();
	status->frames_played = fFramesPlayed;
	status->total_wraps = fWrapCount;
}

bool GarnetHDAU::userInfo(struct garnet_hda_info *info) {
	if (!info || __atomic_load_n(&fReady, __ATOMIC_ACQUIRE) == 0u || !fLock) return false;
	IOLockLock(fLock);
	const bool ok = (__atomic_load_n(&fReady, __ATOMIC_ACQUIRE) != 0u);
	if (ok) fillInfoLocked(info);
	IOLockUnlock(fLock);
	return ok;
}

bool GarnetHDAU::userStatus(struct garnet_hda_status *status) {
	if (!status || __atomic_load_n(&fReady, __ATOMIC_ACQUIRE) == 0u || !fLock) return false;
	IOLockLock(fLock);
	const bool ok = (__atomic_load_n(&fReady, __ATOMIC_ACQUIRE) != 0u);
	if (ok) {
		updateTelemetryLocked();
		fillStatusLocked(status);
	}
	IOLockUnlock(fLock);
	return ok;
}

bool GarnetHDAU::userStart(const struct garnet_hda_start *request,
                           struct garnet_hda_info *info) {
	if (!request || !info || __atomic_load_n(&fReady, __ATOMIC_ACQUIRE) == 0u ||
	    !fOpLock || !fLock) {
		return false;
	}
	if (request->magic != GARNET_HDA_UC_MAGIC ||
	    request->version != GARNET_HDA_UC_VERSION ||
	    request->bits_per_sample != 16u ||
	    request->channels < 2u || request->channels > 8u ||
	    (request->channels & 1u) != 0u ||
	    rdna4hda::pcmFormat(request->sample_rate_hz, request->bits_per_sample,
	                        request->channels) == 0u) {
		return false;
	}
	IOLockLock(fOpLock);
	if (__atomic_load_n(&fReady, __ATOMIC_ACQUIRE) == 0u) {
		IOLockUnlock(fOpLock);
		return false;
	}
	uint32_t hint = request->endpoint_hint;
	if (hint == 0xFFFFFFFFu) hint = endpointHint();
	// Program DCN Azalia/AFMT outside fLock so fLock never nests inside
	// fFbLock/IORegistry and AZF0ENDPOINT asserts presence before GET_PIN_SENSE.
	if (!applyDisplayAudioRate(request->sample_rate_hz, request->channels, hint)) {
		IOLockUnlock(fOpLock);
		return false;
	}
	IOLockLock(fLock);
	if (__atomic_load_n(&fReady, __ATOMIC_ACQUIRE) == 0u || fSuspended || !fPcm || !fBdl) {
		IOLockUnlock(fLock);
		IOLockUnlock(fOpLock);
		return false;
	}
	if (fRunning != 0u) stopStreamLocked();
	if (!configureFormatLocked(request->sample_rate_hz, request->channels,
	                           request->bits_per_sample, hint)) {
		uint16_t codecMask = 0u;
		HDA_LOG("route failed; retrying codec link reset\n");
		if (!fCtl.resetLink(&codecMask).ok() ||
		    codecMask == 0u ||
		    !fCtl.initCommandRings(fCmdPhys, fCmdPhys + kRirbOffset, fCorb, fRirb).ok() ||
		    !fCtl.discoverTopology(&fTopo, codecMask).ok() ||
		    !fCtl.initAmdPins(fTopo).ok() ||
		    !configureFormatLocked(request->sample_rate_hz, request->channels,
		                           request->bits_per_sample, hint)) {
			fCodecMask = codecMask;
			IOLockUnlock(fLock);
			IOLockUnlock(fOpLock);
			return false;
		}
		fCodecMask = codecMask;
	}
	if (!startStreamLocked()) {
		IOLockUnlock(fLock);
		IOLockUnlock(fOpLock);
		return false;
	}
	fillInfoLocked(info);
	IOLockUnlock(fLock);
	IOLockUnlock(fOpLock);
	return true;
}

void GarnetHDAU::userStop() {
	if (!fOpLock || !fLock) return;
	IOLockLock(fOpLock);
	IOLockLock(fLock);
	if (__atomic_load_n(&fReady, __ATOMIC_ACQUIRE) != 0u) {
		stopStreamLocked();
	}
	IOLockUnlock(fLock);
	IOLockUnlock(fOpLock);
}

void GarnetHDAU::userClientClosed() {
	userStop();
	__atomic_store_n(&fClientOpen, 0u, __ATOMIC_RELEASE);
}

IOMemoryDescriptor *GarnetHDAU::copyPcmMemory() {
	if (__atomic_load_n(&fReady, __ATOMIC_ACQUIRE) == 0u || !fLock) return nullptr;
	IOLockLock(fLock);
	IOBufferMemoryDescriptor *md = (__atomic_load_n(&fReady, __ATOMIC_ACQUIRE) != 0u)
	                                   ? fPcmBuf
	                                   : nullptr;
	if (md) md->retain();
	IOLockUnlock(fLock);
	return md;
}

IOMemoryDescriptor *GarnetHDAU::copyControlMemory() {
	if (__atomic_load_n(&fReady, __ATOMIC_ACQUIRE) == 0u || !fLock) return nullptr;
	IOLockLock(fLock);
	IOBufferMemoryDescriptor *md = (__atomic_load_n(&fReady, __ATOMIC_ACQUIRE) != 0u)
	                                   ? fCtrlBuf
	                                   : nullptr;
	if (md) md->retain();
	IOLockUnlock(fLock);
	return md;
}

void GarnetHDAU::findGpuSibling() {
	IORegistryEntry *parent = fPci ? fPci->getParentEntry(gIOServicePlane) : nullptr;
	if (!parent) return;
	OSIterator *iter = parent->getChildIterator(gIOServicePlane);
	if (!iter) return;
	IOService *child = nullptr;
	while ((child = OSDynamicCast(IOService, iter->getNextObject())) != nullptr) {
		if (child == fPci) continue;
		IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, child);
		if (!pci) continue;
		const OSData *vendor = OSDynamicCast(OSData, pci->getProperty("vendor-id"));
		const OSData *device = OSDynamicCast(OSData, pci->getProperty("device-id"));
		if (!vendor || vendor->getLength() < 2u || !device || device->getLength() < 2u) continue;
		const uint16_t vid = *static_cast<const uint16_t *>(vendor->getBytesNoCopy());
		const uint16_t did = *static_cast<const uint16_t *>(device->getBytesNoCopy());
		if (!amdgpu::asic_from_pci(vid, did)) continue;
		fGpuPci = pci;
		fGpuPci->retain();
		break;
	}
	iter->release();
}

uint32_t GarnetHDAU::endpointHint() const {
	if (!fGpuPci) return 0xFFFFFFFFu;
	OSNumber *value = OSDynamicCast(OSNumber, fGpuPci->getProperty("Garnet,AudioEndpoint"));
	if (value) return value->unsigned32BitValue();
	OSIterator *iter = fGpuPci->getChildIterator(gIOServicePlane);
	if (!iter) return 0xFFFFFFFFu;
	uint32_t hint = 0xFFFFFFFFu;
	IOService *child = nullptr;
	while ((child = OSDynamicCast(IOService, iter->getNextObject())) != nullptr) {
		value = OSDynamicCast(OSNumber, child->getProperty("Garnet,AudioEndpoint"));
		if (value) {
			hint = value->unsigned32BitValue();
			break;
		}
	}
	iter->release();
	return hint;
}

IOService *GarnetHDAU::copyAudioFramebuffer() const {
	if (!fGpuPci) return nullptr;
	OSDictionary *match = IOService::serviceMatching("AMDGarnetPrimaryFramebuffer");
	if (!match) return nullptr;
	OSIterator *iter = IOService::getMatchingServices(match);
	match->release();
	if (!iter) return nullptr;
	IOService *candidate = nullptr;
	while (OSObject *object = iter->getNextObject()) {
		IOService *service = OSDynamicCast(IOService, object);
		if (!service || service->isInactive()) continue;
		for (IOService *ancestor = service; ancestor; ancestor = ancestor->getProvider()) {
			if (ancestor == fGpuPci) {
				service->retain();
				candidate = service;
				break;
			}
		}
		if (candidate) break;
	}
	iter->release();
	return candidate;
}

bool GarnetHDAU::applyDisplayAudioRate(uint32_t rateHz, uint32_t channels,
                                       uint32_t endpoint) {
	IOService *fb = copyAudioFramebuffer();
	if (!fb) {
		// If no primary framebuffer is attached yet, leave the current DCN audio
		// rate unchanged so StartIO stays independent.
		HDA_LOG("no display framebuffer; DCN rate %u left unchanged\n", rateHz);
		return true;
	}
	GarnetAudioRateRequest request {};
	request.magic = kGarnetAudioRateMagic;
	request.version = kGarnetAudioRateVersion;
	request.sample_rate_hz = rateHz;
	request.channels = channels;
	request.endpoint = endpoint;
	const IOReturn result = fb->message(kGarnetAudioSetRateMessage, this, &request);
	fb->release();
	if (result != kIOReturnSuccess) {
		HDA_LOG("display audio rate %u failed %#x\n", rateHz, result);
		return false;
	}
	return true;
}

IOService *GarnetHDAU::probe(IOService *provider, SInt32 *score) {
	IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
	if (!pci) return nullptr;
	if (!hdauAdmitBoot(pci, "probe")) return nullptr;
	return super::probe(provider, score);
}

bool GarnetHDAU::start(IOService *provider) {
	if (!super::start(provider)) return false;
	fPci = OSDynamicCast(IOPCIDevice, provider);
	if (!fPci) return false;
	if (!hdauAdmitBoot(fPci, "start")) {
		fPci = nullptr;
		return false;
	}
	fPci->retain();
	if (!fPci->open(this)) {
		HDA_LOG("IOPCIDevice open failed\n");
		teardown();
		return false;
	}
	clearPcieNoSnoop(fPci);
	const uint16_t command = fPci->configRead16(kIOPCIConfigCommand);
	fPci->configWrite16(kIOPCIConfigCommand,
	                    static_cast<uint16_t>(command | kIOPCICommandMemorySpace |
	                                          kIOPCICommandBusMaster));
	if (!initBar(provider)) {
		teardown();
		return false;
	}
	fIo.dev = this;
	const rdna4hda::OpResult probe = fCtl.probe(&fCaps);
	if (!probe.ok()) {
		HDA_LOG("probe failed err=%u detail=%#x\n",
		        (unsigned)probe.err, probe.detail);
		teardown();
		return false;
	}
	HDA_LOG("GCAP=%#x VMAJ=%u VMIN=%u ISS=%u OSS=%u 64OK=%u\n",
	        fCaps.gcap, fCaps.vmaj, fCaps.vmin, fCaps.iss, fCaps.oss,
	        fCaps.ok64 ? 1u : 0u);
	if (fCaps.oss == 0u) {
		HDA_LOG("controller reports no output streams\n");
		teardown();
		return false;
	}
	if (!initBuffers() || !initController()) {
		teardown();
		return false;
	}
	if (fCodecMask != 0u) {
		if (!initCodec()) {
			HDA_LOG("codec topology unavailable; will retry on start\n");
		}
	}
	findGpuSibling();
	publishStaticProperties();

	fWorkLoop = IOWorkLoop::workLoop();
	if (!fWorkLoop) {
		HDA_LOG("IOWorkLoop allocation failed\n");
		teardown();
		return false;
	}
	fTimer = IOTimerEventSource::timerEventSource(this, &GarnetHDAU::telemetryTrampoline);
	if (!fTimer || fWorkLoop->addEventSource(fTimer) != kIOReturnSuccess) {
		HDA_LOG("telemetry timer allocation failed\n");
		teardown();
		return false;
	}
	IOLockLock(fLock);
	publishTelemetryLocked(true);
	IOLockUnlock(fLock);
	__atomic_store_n(&fReady, 1u, __ATOMIC_RELEASE);
	static IOPMPowerState powerStates[2] = {
	    { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	    { kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable,
	      kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
	};
	PMinit();
	if (fPci) fPci->joinPMtree(this);
	(void)registerPowerDriver(this, powerStates, 2);
	(void)changePowerStateTo(1ul);
	fPmInited = true;
	registerService();
	HDA_LOG("ready: BAR0 %u bytes stream=%u\n", fMmioLength, fStreamIndex);
	return true;
}

IOReturn GarnetHDAU::setPowerState(unsigned long powerStateOrdinal,
                                   IOService *whatDevice) {
	if (__atomic_load_n(&fReady, __ATOMIC_ACQUIRE) != 0u && fLock) {
		IOTimerEventSource *cancelTimer = nullptr;
		IOLockLock(fLock);
		if (powerStateOrdinal == 0ul) {
			const bool wasSuspended = fSuspended;
			fSuspended = true;
			if (fTimer) {
				cancelTimer = fTimer;
				cancelTimer->retain();
			}
			fRunning = 0u;
			if (!wasSuspended && fMmio && amdgpu::pci_mmio_accessible(fPci)) {
				(void)fCtl.stopStream(fStreamIndex);
				publishTelemetryLocked(true);
				(void)fCtl.shutdownLink();
			}
		} else if (fSuspended) {
			if (fPci) {
				const uint16_t cmd = fPci->configRead16(kIOPCIConfigCommand);
				fPci->configWrite16(kIOPCIConfigCommand,
				                    static_cast<uint16_t>(cmd | kIOPCICommandMemorySpace |
				                                          kIOPCICommandBusMaster));
				clearPcieNoSnoop(fPci);
			}
			uint16_t codecMask = 0u;
			(void)fCtl.resetLink(&codecMask);
			fCodecMask = codecMask;
			(void)fCtl.initCommandRings(fCmdPhys, fCmdPhys + kRirbOffset,
			                            fCorb, fRirb);
			if (fCodecMask != 0u) {
				if (fCtl.discoverTopology(&fTopo, fCodecMask).ok()) {
					(void)fCtl.initAmdPins(fTopo);
				}
			}
			fRouteValid = false;
			fSuspended = false;
		}
		IOLockUnlock(fLock);
		if (cancelTimer) {
			(void)cancelTimer->cancelTimeout();
			cancelTimer->release();
		}
	}
	(void)whatDevice;
	return kIOPMAckImplied;
}

void GarnetHDAU::systemWillShutdown(IOOptionBits specifier) {
	uint32_t expected = 0u;
	if (!__atomic_compare_exchange_n(&fS5Quiesced, &expected, 1u, false,
	                                 __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		super::systemWillShutdown(specifier);
		return;
	}

	const bool powerOff = (specifier == kIOMessageSystemWillPowerOff);
	__atomic_store_n(&fReady, 0u, __ATOMIC_SEQ_CST);

	// Atomically swap fTimer to nullptr under fLock and detach outside fLock
	// to prevent IOWorkLoop gate <-> fLock inversion and stop()/shutdown double-release.
	detachTimerUnlocked();

	if (fLock) {
		IOLockLock(fLock);
		const bool wasSuspended = fSuspended;
		fSuspended = true;
		fRunning = 0u;
		if (!wasSuspended && fMmio && amdgpu::pci_mmio_accessible(fPci)) {
			(void)fCtl.stopStream(fStreamIndex);
			(void)fCtl.shutdownLink();
		}
		IOLockUnlock(fLock);
	} else if (!fSuspended && fMmio && amdgpu::pci_mmio_accessible(fPci)) {
		fSuspended = true;
		fRunning = 0u;
		(void)fCtl.stopStream(fStreamIndex);
		(void)fCtl.shutdownLink();
	}

	(void)amdgpu::pci_s5_quiesce_device(fPci, powerOff);
	super::systemWillShutdown(specifier);
}

void GarnetHDAU::stop(IOService *provider) {
	__atomic_store_n(&fReady, 0u, __ATOMIC_SEQ_CST);
	detachTimerUnlocked();
	IOWorkLoop *wl = nullptr;
	if (fLock) {
		IOLockLock(fLock);
		wl = fWorkLoop;
		fWorkLoop = nullptr;
		IOLockUnlock(fLock);
	} else {
		wl = fWorkLoop;
		fWorkLoop = nullptr;
	}
	if (wl) {
		wl->release();
	}
	teardown();
	if (fPmInited) {
		PMstop();
		fPmInited = false;
	}
	super::stop(provider);
}

void GarnetHDAU::teardown() {
	__atomic_store_n(&fReady, 0u, __ATOMIC_SEQ_CST);
	IODMACommand *pcmDma = nullptr;
	IODMACommand *bdlDma = nullptr;
	IODMACommand *cmdDma = nullptr;
	IOBufferMemoryDescriptor *ctrlBuf = nullptr;
	IOBufferMemoryDescriptor *bdlBuf = nullptr;
	IOBufferMemoryDescriptor *pcmBuf = nullptr;
	IOBufferMemoryDescriptor *cmdBuf = nullptr;
	if (fLock) {
		IOLockLock(fLock);
		const bool mmioOk = !fSuspended && fMmio && amdgpu::pci_mmio_accessible(fPci);
		if (mmioOk) {
			(void)fCtl.stopStream(fStreamIndex);
		}
		fRunning = 0u;
		if (mmioOk && fCtl.haveRings()) (void)fCtl.stopCommandRings();
		publishControlLocked(true);
		fRouteValid = false;
		__atomic_store_n(&fClientOpen, 0u, __ATOMIC_RELEASE);
		pcmDma = fPcmDma; fPcmDma = nullptr;
		bdlDma = fBdlDma; fBdlDma = nullptr;
		cmdDma = fCmdDma; fCmdDma = nullptr;
		ctrlBuf = fCtrlBuf; fCtrlBuf = nullptr;
		bdlBuf = fBdlBuf; fBdlBuf = nullptr;
		pcmBuf = fPcmBuf; fPcmBuf = nullptr;
		cmdBuf = fCmdBuf; fCmdBuf = nullptr;
		fCorb = nullptr;
		fRirb = nullptr;
		fPcm = nullptr;
		fBdl = nullptr;
		fCtrl = nullptr;
		IOLockUnlock(fLock);
	} else {
		pcmDma = fPcmDma; fPcmDma = nullptr;
		bdlDma = fBdlDma; fBdlDma = nullptr;
		cmdDma = fCmdDma; fCmdDma = nullptr;
		ctrlBuf = fCtrlBuf; fCtrlBuf = nullptr;
		bdlBuf = fBdlBuf; fBdlBuf = nullptr;
		pcmBuf = fPcmBuf; fPcmBuf = nullptr;
		cmdBuf = fCmdBuf; fCmdBuf = nullptr;
	}
	releaseDmaCommand(pcmDma);
	releaseDmaCommand(bdlDma);
	releaseDmaCommand(cmdDma);
	releaseBuffer(ctrlBuf);
	releaseBuffer(bdlBuf);
	releaseBuffer(pcmBuf);
	releaseBuffer(cmdBuf);
	if (fBarMap) {
		fBarMap->release();
		fBarMap = nullptr;
	}
	fMmio = nullptr;
	fMmioLength = 0u;
	if (fGpuPci) {
		fGpuPci->release();
		fGpuPci = nullptr;
	}
	if (fPci) {
		fPci->close(this);
		fPci->release();
		fPci = nullptr;
	}
}

void GarnetHDAU::free() {
	teardown();
	if (fPmInited) {
		PMstop();
		fPmInited = false;
	}
	if (fOpLock) {
		IOLockFree(fOpLock);
		fOpLock = nullptr;
	}
	if (fLock) {
		IOLockFree(fLock);
		fLock = nullptr;
	}
	super::free();
}

IOReturn GarnetHDAU::newUserClient(task_t owningTask, void *securityID,
                                   UInt32 type, OSDictionary *properties,
                                   IOUserClient **handler) {
	(void)properties;
	if (!handler || !owningTask) return kIOReturnBadArgument;
	*handler = nullptr;
	if (type != 0u) return kIOReturnUnsupported;
	if (__atomic_load_n(&fReady, __ATOMIC_ACQUIRE) == 0u) return kIOReturnNotReady;

	void *credTok = securityID ? securityID : static_cast<void *>(owningTask);
	const bool isAdmin =
	    (IOUserClient::clientHasPrivilege(credTok, kIOClientPrivilegeAdministrator) ==
	     kIOReturnSuccess);
	bool isDriverHost = false;
	if (!isAdmin && kauth_getuid() == kCoreAudioDaemonUid) {
		OSObject *ent = IOUserClient::copyClientEntitlement(
		    owningTask, "com.apple.private.audio.driver-host");
		if (ent) {
			isDriverHost = (ent == kOSBooleanTrue);
			ent->release();
		}
	}
	if (!isAdmin && !isDriverHost) {
		return kIOReturnNotPrivileged;
	}

	uint32_t expected = 0u;
	if (!__atomic_compare_exchange_n(&fClientOpen, &expected, 1u, false,
	                                 __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		return kIOReturnExclusiveAccess;
	}
	GarnetHDAUUserClient *client = GarnetHDAUUserClient::withHDAU(this, owningTask);
	if (!client) {
		__atomic_store_n(&fClientOpen, 0u, __ATOMIC_RELEASE);
		return kIOReturnNoMemory;
	}
	if (!client->attach(this) || !client->start(this)) {
		client->detach(this);
		client->release();
		__atomic_store_n(&fClientOpen, 0u, __ATOMIC_RELEASE);
		return kIOReturnError;
	}
	*handler = client;
	return kIOReturnSuccess;
}

uint8_t GarnetHDAU::mmioRead8(uint32_t off) const {
	if (!fMmio || off >= fMmioLength) return 0xFFu;
	return fMmio[off];
}

uint16_t GarnetHDAU::mmioRead16(uint32_t off) const {
	if (!fMmio || off + 2u > fMmioLength) return 0xFFFFu;
	return *reinterpret_cast<const volatile uint16_t *>(fMmio + off);
}

uint32_t GarnetHDAU::mmioRead32(uint32_t off) const {
	if (!fMmio || off + 4u > fMmioLength) return 0xFFFFFFFFu;
	return *reinterpret_cast<const volatile uint32_t *>(fMmio + off);
}

void GarnetHDAU::mmioWrite8(uint32_t off, uint8_t value) {
	if (!fMmio || off >= fMmioLength) return;
	fMmio[off] = value;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
}

void GarnetHDAU::mmioWrite16(uint32_t off, uint16_t value) {
	if (!fMmio || off + 2u > fMmioLength) return;
	*reinterpret_cast<volatile uint16_t *>(fMmio + off) = value;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
}

void GarnetHDAU::mmioWrite32(uint32_t off, uint32_t value) {
	if (!fMmio || off + 4u > fMmioLength) return;
	*reinterpret_cast<volatile uint32_t *>(fMmio + off) = value;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
}

void GarnetHDAU::mmioDelayUs(uint32_t us) { IODelay(us); }
