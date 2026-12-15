// GarnetHDAU.cpp: RDNA 4 PCIe HD Audio controller (display function .1).
//
// The controller owns the HDA register block, CORB/RIRB, codec routing and a
// single cyclic output stream. Hardware bring-up is deferred until the same-slot
// GarnetDriver publishes itself, guaranteeing zero BAR0/MMIO access on parked or
// unsupported boots and strict power-state ordering with the GPU.

#include "GarnetHDAU.h"

#include <IOKit/IODMACommand.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMapper.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/pci/IOPCIFamilyDefinitions.h>
#include <kern/clock.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/kauth.h>

#include "amd/amdgpu_asic.h"
#include "amd/garnet_dma_mapper_pure.h"
#include "amd/garnet_pci_util.hpp"
#include "dcn/GarnetAudioRate.h"
#include "GarnetHDAUUserClient.h"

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

uint64_t currentTimeNs() {
	uint64_t ns = 0ull;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}

const char *declineReasonName(rdna4hda::ProbeDeclineReason r) {
	switch (r) {
	case rdna4hda::ProbeDeclineReason::None:           return "admit";
	case rdna4hda::ProbeDeclineReason::GarnetDisabled: return "garnet=0";
	case rdna4hda::ProbeDeclineReason::AudioDisabled:  return "garnet-audio=0";
	case rdna4hda::ProbeDeclineReason::NoRdna4Sibling: return "no-rdna4-sibling";
	}
	return "unknown";
}

// Read a little-endian 16-bit PCI identity property directly from IORegistry
// without issuing any PCI configuration space cycle.
bool readRegistryU16(IORegistryEntry *entry, const char *key, uint16_t *out) {
	if (!entry || !key || !out) return false;
	OSObject *prop = entry->copyProperty(key);
	OSData *data = OSDynamicCast(OSData, prop);
	bool ok = false;
	if (data && data->getLength() >= 2u) {
		const uint8_t *b = static_cast<const uint8_t *>(data->getBytesNoCopy());
		if (b) {
			*out = static_cast<uint16_t>(b[0] | (static_cast<uint16_t>(b[1]) << 8));
			ok = true;
		}
	}
	if (prop) prop->release();
	return ok;
}

// Locate the same-slot function 0 RDNA 4 GPU sibling using only IORegistry
// properties and cached PCI BDF accessors (zero config space accesses).
IOPCIDevice *copyRdna4GpuSibling(IOPCIDevice *hdauPci) {
	if (!hdauPci) return nullptr;
	const uint8_t hdauBus = hdauPci->getBusNumber();
	const uint8_t hdauDev = hdauPci->getDeviceNumber();
	const uint8_t hdauFunc = hdauPci->getFunctionNumber();
	IORegistryEntry *parent = hdauPci->copyParentEntry(gIOServicePlane);
	if (!parent) return nullptr;
	OSIterator *iter = parent->getChildIterator(gIOServicePlane);
	IOPCIDevice *found = nullptr;
	if (iter) {
		while (OSObject *obj = iter->getNextObject()) {
			IOPCIDevice *sib = OSDynamicCast(IOPCIDevice, obj);
			if (!sib || sib == hdauPci) continue;
			if (!rdna4hda::hdau_sibling_slot_matches(
			        hdauBus, hdauDev, hdauFunc,
			        sib->getBusNumber(), sib->getDeviceNumber(), sib->getFunctionNumber())) {
				continue;
			}
			uint16_t vid = 0u, did = 0u;
			if (!readRegistryU16(sib, "vendor-id", &vid) ||
			    !readRegistryU16(sib, "device-id", &did)) {
				continue;
			}
			if (!amdgpu::asic_from_pci(vid, did)) continue;
			sib->retain();
			found = sib;
			break;
		}
		iter->release();
	}
	parent->release();
	return found;
}

bool hdauAdmitBoot(IOPCIDevice *pci, const char *who, IOPCIDevice **outGpuSibling) {
	if (outGpuSibling) *outGpuSibling = nullptr;
	uint32_t garnetArg = 1u;
	const bool garnetPresent = PE_parse_boot_argn("garnet", &garnetArg, sizeof(garnetArg));
	uint32_t audioArg = 1u;
	const bool audioPresent = PE_parse_boot_argn("garnet-audio", &audioArg, sizeof(audioArg));

	IOPCIDevice *gpuSib = copyRdna4GpuSibling(pci);
	const rdna4hda::ProbeDeclineReason reason =
	    rdna4hda::hdau_probe_gate(garnetPresent, garnetArg, audioPresent, audioArg,
	                              gpuSib != nullptr);
	if (reason != rdna4hda::ProbeDeclineReason::None) {
		if (gpuSib) gpuSib->release();
		uint16_t vendor = 0u, device = 0u;
		(void)readRegistryU16(pci, "vendor-id", &vendor);
		(void)readRegistryU16(pci, "device-id", &device);
		HDA_LOG("%s: declined PCI %04x:%04x (%s)\n",
		        who ? who : "probe", vendor, device, declineReasonName(reason));
		return false;
	}
	if (outGpuSibling) {
		*outGpuSibling = gpuSib;
	} else if (gpuSib) {
		gpuSib->release();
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

// Translate a prepared DMA buffer into its controller-visible address bound to
// PCI Function 1's retained IOMapper (multi-DRHD safe). The command is retained
// and kept prepared for the entire lifetime of the buffer so the AppleVTD IOVA
// mapping stays live across stream operations; the caller retains `mapper` for
// the full lifetime of the DMA command until after teardown releases all commands.
bool mapDmaAddress(IODMACommand **outCmd, IOBufferMemoryDescriptor *md,
                   IOMapper *mapper, bool iommuActive,
                   uint32_t addressBits, uint64_t *outAddress) {
	if (!outCmd || !md || !outAddress) return false;
	if (iommuActive && !mapper) {
		HDA_LOG("DMA map refused: AppleVTD active but no IOMapper bound for Function 1\n");
		return false;
	}
	IODMACommand *cmd = IODMACommand::withSpecification(
	    kIODMACommandOutputHost64, static_cast<UInt8>(addressBits), 0,
	    IODMACommand::kMapped, 0, 128, mapper, nullptr);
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
	    !garnet_dma::validate_dma_segment(seg.fIOVMAddr, seg.fLength, length, 128ull,
	                                      static_cast<uint8_t>(addressBits))) {
		HDA_LOG("DMA map failed kr=%#x segs=%u off=%llu len=%llu/%llu addr=%#llx\n",
		        kr, segments, (unsigned long long)offset,
		        (unsigned long long)seg.fLength, (unsigned long long)length,
		        (unsigned long long)seg.fIOVMAddr);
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

void enablePciMemAndBusMaster(IOPCIDevice *pci) {
	if (!pci) return;
	const uint16_t cmd = pci->configRead16(kIOPCIConfigCommand);
	if (cmd == 0xFFFFu) return;
	pci->configWrite16(kIOPCIConfigCommand,
	                   static_cast<uint16_t>(cmd | kIOPCICommandMemorySpace |
	                                         kIOPCICommandBusMaster));
	clearPcieNoSnoop(pci);
}

bool serviceHasAncestor(IOService *service, IOService *target) {
	if (!service || !target) return false;
	for (IOService *ancestor = service; ancestor; ancestor = ancestor->getProvider()) {
		if (ancestor == target) return true;
	}
	return false;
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
	if (!mapDmaAddress(&fCmdDma, fCmdBuf, fDevMapper, fIommuActive, bits, &fCmdPhys) ||
	    !mapDmaAddress(&fPcmDma, fPcmBuf, fDevMapper, fIommuActive, bits, &fPcmPhys) ||
	    !mapDmaAddress(&fBdlDma, fBdlBuf, fDevMapper, fIommuActive, bits, &fBdlPhys)) {
		return false;
	}
	HDA_LOG("DMA cmd=%#llx pcm=%#llx bdl=%#llx (%u-bit, iommu=%u domainBound=%u mapper=%s)\n",
	        (unsigned long long)fCmdPhys, (unsigned long long)fPcmPhys,
	        (unsigned long long)fBdlPhys, bits,
	        fIommuActive ? 1u : 0u, fIommuDomainBound ? 1u : 0u, fIommuMapperName);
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
	// a nonzero input-stream count; this is tag 1 on the RDNA 4 HDAU.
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

bool GarnetHDAU::startStreamLocked(IOTimerEventSource **outArmTimer) {
	if (outArmTimer) *outArmTimer = nullptr;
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
	if (outArmTimer && fTimer && __atomic_load_n(&fReady, __ATOMIC_ACQUIRE) != 0u && !fSuspended) {
		fTimer->retain();
		*outArmTimer = fTimer;
	}
	return true;
}

void GarnetHDAU::stopStreamLocked(IOTimerEventSource **outCancelTimer) {
	if (outCancelTimer) {
		*outCancelTimer = nullptr;
		if (fTimer) {
			fTimer->retain();
			*outCancelTimer = fTimer;
		}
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

void GarnetHDAU::bindTimerTrampoline(OSObject *target, IOTimerEventSource *sender) {
	(void)sender;
	if (target) static_cast<GarnetHDAU *>(target)->bindTimerFired();
}

void GarnetHDAU::bindTimerFired() {
	if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u || !fLock) return;
	IOService *drv = nullptr;
	uint32_t rearmMs = 0u;
	bool timedOut = false;

	IOLockLock(fLock);
	if (!fBindStarted && __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
		drv = fPendingDriver;
		fPendingDriver = nullptr;
		const uint64_t nowNs = currentTimeNs();
		const uint64_t elapsedMs =
		    (nowNs >= fWaitStartNs) ? ((nowNs - fWaitStartNs) / 1000000ull) : 0ull;
		const rdna4hda::BindDecision dec =
		    rdna4hda::hdau_bind_decision(drv != nullptr, drv != nullptr, elapsedMs);
		if (dec == rdna4hda::BindDecision::Bind) {
			fBindStarted = true;
		} else if (dec == rdna4hda::BindDecision::DormantTimeout) {
			fBindStarted = true;
			fDormant = true;
			timedOut = true;
		} else {
			const uint64_t rem =
			    (elapsedMs < rdna4hda::kGpuBindTimeoutMs)
			        ? (rdna4hda::kGpuBindTimeoutMs - elapsedMs)
			        : 1ull;
			rearmMs = static_cast<uint32_t>(rem);
		}
	}
	IOLockUnlock(fLock);

	if (rearmMs != 0u && fBindTimer &&
	    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
		(void)fBindTimer->setTimeoutMS(rearmMs);
		return;
	}
	if (timedOut) {
		setProperty("Garnet,HDAUState", "dormant-no-gpu");
		HDA_LOG("no same-slot GarnetDriver after %u ms; staying dormant\n",
		        rdna4hda::kGpuBindTimeoutMs);
		return;
	}
	if (drv) {
		completeGpuBind(drv);
	}
}

bool GarnetHDAU::probeAndBindIommu() {
	if (fDevMapper) {
		fDevMapper->release();
		fDevMapper = nullptr;
	}

	const uintptr_t rawPre = reinterpret_cast<uintptr_t>(IOMapper::gSystem);
	if (garnet_dma::system_mapper_is_pending_sentinel(rawPre)) {
		HDA_LOG("waiting for system IOMapper (sentinel=%#lx)\n",
		        static_cast<unsigned long>(rawPre));
	}
	IOMapper::checkForSystemMapper();
	const uintptr_t rawPost = reinterpret_cast<uintptr_t>(IOMapper::gSystem);
	IOMapper *sysMapper = garnet_dma::system_mapper_ptr_valid(rawPost) ? IOMapper::gSystem : nullptr;

	uint32_t iommuArg = 1u;
	const bool iommuArgPresent = PE_parse_boot_argn("garnet-iommu", &iommuArg, sizeof(iommuArg));
	IOMapper *devMapper = fPci ? IOMapper::copyMapperForDevice(fPci) : nullptr;
	const garnet_dma::MapperPolicyDecision iommuDec = garnet_dma::resolve_mapper_policy(
	    iommuArgPresent, iommuArg, sysMapper != nullptr, devMapper != nullptr);

	fIommuActive = iommuDec.iommuActive;
	fIommuDomainBound = iommuDec.domainBound;
	if (!iommuDec.admitLoad) {
		if (devMapper) {
			devMapper->release();
			devMapper = nullptr;
		}
		strlcpy(fIommuMapperName, "refused", sizeof(fIommuMapperName));
		setProperty("Garnet,IommuActive", fIommuActive);
		setProperty("Garnet,IommuDomainBound", fIommuDomainBound);
		setProperty("Garnet,IommuMapperName", fIommuMapperName);
		setProperty("Garnet,IommuStatus", garnet_dma::mapper_mode_name(iommuDec.mode));
		HDA_LOG("FAIL-CLOSED: garnet-iommu=0 specified while AppleVTD IOMapper is active on Function 1\n");
		return false;
	}

	IOMapper *chosenMapper = nullptr;
	if (devMapper) {
		chosenMapper = devMapper; // Keeps +1 retain from copyMapperForDevice().
	} else if (sysMapper) {
		sysMapper->retain();
		chosenMapper = sysMapper;
	}
	fDevMapper = chosenMapper;

	if (chosenMapper) {
		const OSMetaClass *mc = chosenMapper->getMetaClass();
		const char *cls = (mc && mc->getClassName()) ? mc->getClassName() : "IOMapper";
		strlcpy(fIommuMapperName, cls, sizeof(fIommuMapperName));
	} else {
		strlcpy(fIommuMapperName, "none", sizeof(fIommuMapperName));
	}
	setProperty("Garnet,IommuActive", fIommuActive);
	setProperty("Garnet,IommuDomainBound", fIommuDomainBound);
	setProperty("Garnet,IommuMapperName", fIommuMapperName);
	setProperty("Garnet,IommuStatus", garnet_dma::mapper_mode_name(iommuDec.mode));
	return true;
}

void GarnetHDAU::completeGpuBind(IOService *garnetDriver) {
	if (!garnetDriver) return;
	if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u || !fPci) {
		garnetDriver->release();
		return;
	}

	// Probe and retain Function 1's independent AppleVTD IOMapper strictly
	// outside fLock and after GarnetDriver has published (never in early BootKC start()).
	if (!probeAndBindIommu()) {
		releaseHardwareResources();
		setProperty("Garnet,HDAUState", "iommu-refused");
		garnetDriver->release();
		return;
	}

	enablePciMemAndBusMaster(fPci);
	if (!initBar(fPci)) {
		releaseHardwareResources();
		setProperty("Garnet,HDAUState", "init-failed");
		garnetDriver->release();
		return;
	}
	fIo.dev = this;
	const rdna4hda::OpResult probe = fCtl.probe(&fCaps);
	if (!probe.ok()) {
		HDA_LOG("probe failed err=%u detail=%#x\n",
		        (unsigned)probe.err, probe.detail);
		releaseHardwareResources();
		setProperty("Garnet,HDAUState", "init-failed");
		garnetDriver->release();
		return;
	}
	HDA_LOG("GCAP=%#x VMAJ=%u VMIN=%u ISS=%u OSS=%u 64OK=%u\n",
	        fCaps.gcap, fCaps.vmaj, fCaps.vmin, fCaps.iss, fCaps.oss,
	        fCaps.ok64 ? 1u : 0u);
	if (fCaps.oss == 0u) {
		HDA_LOG("controller reports no output streams\n");
		releaseHardwareResources();
		setProperty("Garnet,HDAUState", "init-failed");
		garnetDriver->release();
		return;
	}
	if (!initBuffers() || !initController()) {
		releaseHardwareResources();
		setProperty("Garnet,HDAUState", "init-failed");
		garnetDriver->release();
		return;
	}
	if (fCodecMask != 0u) {
		if (!initCodec()) {
			HDA_LOG("codec topology unavailable; will retry on start\n");
		}
	}
	publishStaticProperties();
	IOLockLock(fLock);
	publishTelemetryLocked(true);
	if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
		IOLockUnlock(fLock);
		releaseHardwareResources();
		garnetDriver->release();
		return;
	}
	fBoundDriver = garnetDriver;
	IOLockUnlock(fLock);

	(void)garnetDriver->registerInterestedDriver(this);
	IOLockLock(fLock);
	fInterestedRegistered = true;
	IOLockUnlock(fLock);

	if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
		return;
	}
	__atomic_store_n(&fReady, 1u, __ATOMIC_RELEASE);
	setProperty("Garnet,HDAUState", "ready");
	HDA_LOG("ready: BAR0 %u bytes stream=%u\n", fMmioLength, fStreamIndex);
}

bool GarnetHDAU::driverPublishedTrampoline(void *target, void *refCon,
                                           IOService *newService,
                                           IONotifier *notifier) {
	(void)refCon;
	(void)notifier;
	GarnetHDAU *self = static_cast<GarnetHDAU *>(target);
	if (!self || !newService || newService->isInactive()) return true;
	if (__atomic_load_n(&self->fStopping, __ATOMIC_ACQUIRE) != 0u) return true;
	if (!self->fGpuPci || newService->getProvider() != self->fGpuPci) return true;

	OSObject *wd = newService->copyProperty("Garnet,Watchdog");
	if (!wd) return true;
	wd->release();

	IOTimerEventSource *bindTimer = nullptr;
	bool wokeFromDormant = false;
	if (self->fLock) {
		IOLockLock(self->fLock);
		if (rdna4hda::hdau_can_accept_driver_publish(
		        self->fBindStarted, self->fDormant,
		        self->fPendingDriver != nullptr, self->fBoundDriver != nullptr,
		        __atomic_load_n(&self->fStopping, __ATOMIC_ACQUIRE) != 0u)) {
			if (self->fDormant) {
				self->fDormant = false;
				self->fBindStarted = false;
				wokeFromDormant = true;
			}
			newService->retain();
			self->fPendingDriver = newService;
			if (self->fBindTimer) {
				bindTimer = self->fBindTimer;
				bindTimer->retain();
			}
		}
		IOLockUnlock(self->fLock);
	}
	if (wokeFromDormant) {
		HDA_LOG("late same-slot GarnetDriver published; waking from dormant state\n");
	}
	if (bindTimer) {
		(void)bindTimer->setTimeoutMS(0u);
		bindTimer->release();
	}
	return true;
}

bool GarnetHDAU::fbPublishedTrampoline(void *target, void *refCon,
                                       IOService *newService,
                                       IONotifier *notifier) {
	(void)refCon;
	(void)notifier;
	GarnetHDAU *self = static_cast<GarnetHDAU *>(target);
	if (!self || !newService || newService->isInactive()) return true;
	if (__atomic_load_n(&self->fStopping, __ATOMIC_ACQUIRE) != 0u) return true;

	const bool matchesGpu = serviceHasAncestor(newService, self->fGpuPci);
	bool shouldReplay = false;
	if (self->fLock) {
		IOLockLock(self->fLock);
		shouldReplay = rdna4hda::hdau_rate_replay_should_apply(
		    self->fRateCache, matchesGpu,
		    __atomic_load_n(&self->fReady, __ATOMIC_ACQUIRE) != 0u);
		IOLockUnlock(self->fLock);
	}
	if (shouldReplay && self->fFbReplayCall) {
		(void)thread_call_enter(self->fFbReplayCall);
	}
	return true;
}

void GarnetHDAU::fbReplayTrampoline(thread_call_param_t p0, thread_call_param_t) {
	GarnetHDAU *self = static_cast<GarnetHDAU *>(p0);
	if (!self) return;
	__atomic_add_fetch(&self->fReplayInFlight, 1u, __ATOMIC_ACQ_REL);
	if (__atomic_load_n(&self->fStopping, __ATOMIC_ACQUIRE) == 0u &&
	    __atomic_load_n(&self->fReady, __ATOMIC_ACQUIRE) != 0u &&
	    self->fOpLock && self->fLock) {
		IOLockLock(self->fOpLock);
		rdna4hda::RateReplayCache snap {};
		IOLockLock(self->fLock);
		snap = self->fRateCache;
		IOLockUnlock(self->fLock);
		if (snap.valid &&
		    __atomic_load_n(&self->fStopping, __ATOMIC_ACQUIRE) == 0u &&
		    __atomic_load_n(&self->fReady, __ATOMIC_ACQUIRE) != 0u) {
			(void)self->applyDisplayAudioRate(snap.sampleRateHz, snap.channels, snap.endpoint);
		}
		IOLockUnlock(self->fOpLock);
	}
	__atomic_sub_fetch(&self->fReplayInFlight, 1u, __ATOMIC_ACQ_REL);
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

void GarnetHDAU::detachTimersUnlocked() {
	IOTimerEventSource *timer = nullptr;
	IOTimerEventSource *bindTimer = nullptr;
	IOWorkLoop *wl = nullptr;
	if (fLock) {
		IOLockLock(fLock);
		timer = fTimer;
		fTimer = nullptr;
		bindTimer = fBindTimer;
		fBindTimer = nullptr;
		wl = fWorkLoop;
		if (wl) wl->retain();
		IOLockUnlock(fLock);
	} else {
		timer = fTimer;
		fTimer = nullptr;
		bindTimer = fBindTimer;
		fBindTimer = nullptr;
		wl = fWorkLoop;
		if (wl) wl->retain();
	}
	auto detachOne = [this, wl](IOTimerEventSource *t) {
		if (!t) return;
		if (wl) {
			(void)wl->runAction(&GarnetHDAU::stopTimerAction, this, t, wl);
		} else {
			(void)t->cancelTimeout();
			t->disable();
		}
		t->release();
	};
	detachOne(bindTimer);
	detachOne(timer);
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
	IOTimerEventSource *cancelTimer = nullptr;
	IOTimerEventSource *armTimer = nullptr;
	IOLockLock(fLock);
	if (__atomic_load_n(&fReady, __ATOMIC_ACQUIRE) == 0u || fSuspended || !fPcm || !fBdl) {
		IOLockUnlock(fLock);
		IOLockUnlock(fOpLock);
		return false;
	}
	if (fRunning != 0u) stopStreamLocked(&cancelTimer);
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
			if (cancelTimer) {
				(void)cancelTimer->cancelTimeout();
				cancelTimer->release();
			}
			IOLockUnlock(fOpLock);
			return false;
		}
		fCodecMask = codecMask;
	}
	if (!startStreamLocked(&armTimer)) {
		IOLockUnlock(fLock);
		if (cancelTimer) {
			(void)cancelTimer->cancelTimeout();
			cancelTimer->release();
		}
		IOLockUnlock(fOpLock);
		return false;
	}
	fillInfoLocked(info);
	IOLockUnlock(fLock);
	if (cancelTimer) {
		(void)cancelTimer->cancelTimeout();
		cancelTimer->release();
	}
	if (armTimer) {
		if (__atomic_load_n(&fReady, __ATOMIC_ACQUIRE) != 0u) {
			(void)armTimer->setTimeoutMS(kTimerMs);
		}
		armTimer->release();
	}
	IOLockUnlock(fOpLock);
	return true;
}

void GarnetHDAU::userStop() {
	if (!fOpLock || !fLock) return;
	IOLockLock(fOpLock);
	IOTimerEventSource *cancelTimer = nullptr;
	IOLockLock(fLock);
	if (__atomic_load_n(&fReady, __ATOMIC_ACQUIRE) != 0u) {
		stopStreamLocked(&cancelTimer);
	}
	IOLockUnlock(fLock);
	if (cancelTimer) {
		(void)cancelTimer->cancelTimeout();
		cancelTimer->release();
	}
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

namespace {

constexpr uint32_t kMaxAudioTargets = 12u;

rdna4hda::AudioTargetCandidate describeAudioCandidate(IOService *svc, bool isPrimary, bool isNub) {
	rdna4hda::AudioTargetCandidate cand {};
	cand.isPrimary = isPrimary;
	cand.isNub = isNub;
	if (!svc) return cand;

	if (OSObject *epObj = svc->copyProperty("Garnet,AudioEndpoint")) {
		if (const OSNumber *num = OSDynamicCast(OSNumber, epObj)) {
			cand.endpoint = num->unsigned32BitValue();
		}
		epObj->release();
	}
	if (OSObject *chObj = svc->copyProperty("Garnet,AudioChannelsMax")) {
		if (const OSNumber *num = OSDynamicCast(OSNumber, chObj)) {
			if (num->unsigned32BitValue() > 0u) cand.hasAudioSink = true;
		}
		chObj->release();
	}
	if (!cand.hasAudioSink) {
		if (OSObject *eldObj = svc->copyProperty("Garnet,AudioEld")) {
			cand.hasAudioSink = true;
			eldObj->release();
		}
	}
	if (OSObject *stObj = svc->copyProperty("Garnet,AudioState")) {
		if (const OSString *str = OSDynamicCast(OSString, stObj)) {
			cand.stateReady = rdna4hda::hdau_audio_state_ready(str->getCStringNoCopy());
		}
		stObj->release();
	}
	return cand;
}

uint32_t collectAudioCandidatesUnderGpu(IOPCIDevice *gpuPci,
                                        IOService *outSvcs[kMaxAudioTargets],
                                        rdna4hda::AudioTargetCandidate outCands[kMaxAudioTargets]) {
	if (!gpuPci) return 0u;
	uint32_t count = 0u;
	auto collectClass = [&](const char *className, bool isPrimary, bool isNub) {
		OSDictionary *match = IOService::serviceMatching(className);
		if (!match) return;
		OSIterator *iter = IOService::getMatchingServices(match);
		match->release();
		if (!iter) return;
		while (count < kMaxAudioTargets) {
			OSObject *object = iter->getNextObject();
			if (!object) break;
			IOService *service = OSDynamicCast(IOService, object);
			if (!service || service->isInactive()) continue;
			if (!serviceHasAncestor(service, gpuPci)) continue;
			service->retain();
			outSvcs[count] = service;
			outCands[count] = describeAudioCandidate(service, isPrimary, isNub);
			++count;
		}
		iter->release();
	};
	collectClass("AMDGarnetPrimaryFramebuffer", /*isPrimary=*/true, /*isNub=*/false);
	collectClass("GarnetDisplayNub", /*isPrimary=*/false, /*isNub=*/true);
	collectClass("GarnetFramebuffer", /*isPrimary=*/false, /*isNub=*/false);
	return count;
}

} // namespace

uint32_t GarnetHDAU::endpointHint() const {
	if (!fGpuPci) return 0xFFFFFFFFu;
	IOService *svcs[kMaxAudioTargets] {};
	rdna4hda::AudioTargetCandidate cands[kMaxAudioTargets] {};
	const uint32_t count = collectAudioCandidatesUnderGpu(fGpuPci, svcs, cands);
	const uint32_t ep = rdna4hda::hdau_pick_default_endpoint(cands, count);
	for (uint32_t i = 0u; i < count; ++i) {
		if (svcs[i]) svcs[i]->release();
	}
	return ep;
}

IOService *GarnetHDAU::copyAudioFramebuffer(uint32_t endpointHint) const {
	if (!fGpuPci) return nullptr;
	IOService *svcs[kMaxAudioTargets] {};
	rdna4hda::AudioTargetCandidate cands[kMaxAudioTargets] {};
	const uint32_t count = collectAudioCandidatesUnderGpu(fGpuPci, svcs, cands);
	const int32_t chosen = rdna4hda::hdau_select_audio_target(cands, count, endpointHint);
	IOService *selected = nullptr;
	if (chosen >= 0 && static_cast<uint32_t>(chosen) < count) {
		selected = svcs[chosen];
		svcs[chosen] = nullptr;
	}
	for (uint32_t i = 0u; i < count; ++i) {
		if (svcs[i]) svcs[i]->release();
	}
	return selected;
}

bool GarnetHDAU::applyDisplayAudioRate(uint32_t rateHz, uint32_t channels,
                                       uint32_t endpoint) {
	if (fLock) {
		IOLockLock(fLock);
		(void)rdna4hda::hdau_rate_replay_record(fRateCache, rateHz, channels, endpoint);
		IOLockUnlock(fLock);
	}
	IOService *fb = copyAudioFramebuffer(endpoint);
	if (!fb) {
		HDA_LOG("no display framebuffer; cached DCN rate %uHz/%uch for replay\n",
		        rateHz, channels);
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
	if (result == kIOReturnNotReady || result == kIOReturnUnsupported) {
		HDA_LOG("display framebuffer returned %#x; cached DCN rate %uHz/%uch for replay\n",
		        result, rateHz, channels);
		return true;
	}
	if (result != kIOReturnSuccess) {
		HDA_LOG("display audio rate %u failed %#x\n", rateHz, result);
		return false;
	}
	return true;
}

IOService *GarnetHDAU::probe(IOService *provider, SInt32 *score) {
	IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
	if (!pci) return nullptr;
	if (!hdauAdmitBoot(pci, "probe", nullptr)) return nullptr;
	return super::probe(provider, score);
}

bool GarnetHDAU::start(IOService *provider) {
	if (!super::start(provider)) return false;
	fPci = OSDynamicCast(IOPCIDevice, provider);
	if (!fPci) return false;
	IOPCIDevice *gpuSib = nullptr;
	if (!hdauAdmitBoot(fPci, "start", &gpuSib)) {
		fPci = nullptr;
		return false;
	}
	fPci->retain();
	fGpuPci = gpuSib;
	if (!fPci->open(this)) {
		HDA_LOG("IOPCIDevice open failed\n");
		teardown();
		return false;
	}

	// Defer AppleVTD IOMapper probing until GarnetDriver binds in completeGpuBind()
	// so early Root-stage PCI start() never blocks in IOMapper::waitForSystemMapper().
	fIommuActive = false;
	fIommuDomainBound = false;
	strlcpy(fIommuMapperName, "deferred", sizeof(fIommuMapperName));
	setProperty("Garnet,IommuActive", false);
	setProperty("Garnet,IommuDomainBound", false);
	setProperty("Garnet,IommuMapperName", "deferred");
	setProperty("Garnet,IommuStatus", "deferred");

	__atomic_store_n(&fStopping, 0u, __ATOMIC_SEQ_CST);
	__atomic_store_n(&fReady, 0u, __ATOMIC_SEQ_CST);
	setProperty("Garnet,HDAUState", "waiting-gpu");

	fWorkLoop = IOWorkLoop::workLoop();
	if (!fWorkLoop) {
		HDA_LOG("IOWorkLoop allocation failed\n");
		teardown();
		return false;
	}
	fTimer = IOTimerEventSource::timerEventSource(this, &GarnetHDAU::telemetryTrampoline);
	fBindTimer = IOTimerEventSource::timerEventSource(this, &GarnetHDAU::bindTimerTrampoline);
	if (!fTimer || !fBindTimer ||
	    fWorkLoop->addEventSource(fTimer) != kIOReturnSuccess ||
	    fWorkLoop->addEventSource(fBindTimer) != kIOReturnSuccess) {
		HDA_LOG("timer allocation failed\n");
		detachTimersUnlocked();
		fWorkLoop->release();
		fWorkLoop = nullptr;
		teardown();
		return false;
	}
	fFbReplayCall = thread_call_allocate(&GarnetHDAU::fbReplayTrampoline, this);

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

	fWaitStartNs = currentTimeNs();
	(void)fBindTimer->setTimeoutMS(rdna4hda::kGpuBindTimeoutMs);

	if (OSDictionary *fbMatch = IOService::serviceMatching("AMDGarnetPrimaryFramebuffer")) {
		fFbNotifier = IOService::addMatchingNotification(
		    gIOPublishNotification, fbMatch, &GarnetHDAU::fbPublishedTrampoline, this);
		fbMatch->release();
	}
	if (OSDictionary *nubMatch = IOService::serviceMatching("GarnetDisplayNub")) {
		fNubNotifier = IOService::addMatchingNotification(
		    gIOPublishNotification, nubMatch, &GarnetHDAU::fbPublishedTrampoline, this);
		nubMatch->release();
	}
	if (OSDictionary *drvMatch = IOService::serviceMatching("GarnetDriver")) {
		fDriverNotifier = IOService::addMatchingNotification(
		    gIOPublishNotification, drvMatch, &GarnetHDAU::driverPublishedTrampoline, this);
		drvMatch->release();
	}

	registerService();
	HDA_LOG("started; waiting for same-slot GarnetDriver\n");
	return true;
}

IOReturn GarnetHDAU::powerStateWillChangeTo(IOPMPowerFlags capabilities,
                                            unsigned long stateNumber,
                                            IOService *whatDevice) {
	const bool goingLowPower = ((capabilities & kIOPMPowerOn) == 0u) || (stateNumber == 0ul);
	if (goingLowPower && whatDevice && fLock) {
		IOTimerEventSource *cancelTimer = nullptr;
		IOLockLock(fLock);
		if (whatDevice == fBoundDriver &&
		    __atomic_load_n(&fReady, __ATOMIC_ACQUIRE) != 0u) {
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
		}
		IOLockUnlock(fLock);
		if (cancelTimer) {
			(void)cancelTimer->cancelTimeout();
			cancelTimer->release();
		}
	}
	return kIOPMAckImplied;
}

IOReturn GarnetHDAU::powerStateDidChangeTo(IOPMPowerFlags capabilities,
                                           unsigned long stateNumber,
                                           IOService *whatDevice) {
	const bool goingPowerOn = ((capabilities & kIOPMPowerOn) != 0u) && (stateNumber != 0ul);
	if (goingPowerOn && whatDevice && fLock) {
		IOLockLock(fLock);
		if (whatDevice == fBoundDriver &&
		    __atomic_load_n(&fReady, __ATOMIC_ACQUIRE) != 0u && fSuspended) {
			enablePciMemAndBusMaster(fPci);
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
	}
	return kIOPMAckImplied;
}

IOReturn GarnetHDAU::setPowerState(unsigned long powerStateOrdinal,
                                   IOService *whatDevice) {
	// HDAU's own PM callback only restores PCI config space; HDA link quiesce
	// and resume are strictly ordered against GarnetDriver via power interest.
	if (powerStateOrdinal != 0ul &&
	    __atomic_load_n(&fReady, __ATOMIC_ACQUIRE) != 0u && fLock) {
		IOLockLock(fLock);
		if (__atomic_load_n(&fReady, __ATOMIC_ACQUIRE) != 0u) {
			enablePciMemAndBusMaster(fPci);
		}
		IOLockUnlock(fLock);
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
	__atomic_store_n(&fStopping, 1u, __ATOMIC_SEQ_CST);
	__atomic_store_n(&fReady, 0u, __ATOMIC_SEQ_CST);

	// Atomically swap timers to nullptr under fLock and detach outside fLock
	// to prevent IOWorkLoop gate <-> fLock inversion and stop()/shutdown double-release.
	detachTimersUnlocked();

	bool hadMmio = false;
	if (fLock) {
		IOLockLock(fLock);
		const bool wasSuspended = fSuspended;
		fSuspended = true;
		fRunning = 0u;
		hadMmio = (fMmio != nullptr);
		if (!wasSuspended && fMmio && amdgpu::pci_mmio_accessible(fPci)) {
			(void)fCtl.stopStream(fStreamIndex);
			(void)fCtl.shutdownLink();
		}
		IOLockUnlock(fLock);
	} else if (fMmio) {
		hadMmio = true;
		if (!fSuspended && amdgpu::pci_mmio_accessible(fPci)) {
			fSuspended = true;
			fRunning = 0u;
			(void)fCtl.stopStream(fStreamIndex);
			(void)fCtl.shutdownLink();
		}
	}

	if (hadMmio) {
		(void)amdgpu::pci_s5_quiesce_device(fPci, powerOff);
	}
	super::systemWillShutdown(specifier);
}

void GarnetHDAU::stop(IOService *provider) {
	__atomic_store_n(&fStopping, 1u, __ATOMIC_SEQ_CST);
	__atomic_store_n(&fReady, 0u, __ATOMIC_SEQ_CST);

	if (fDriverNotifier) {
		fDriverNotifier->remove();
		fDriverNotifier = nullptr;
	}
	if (fFbNotifier) {
		fFbNotifier->remove();
		fFbNotifier = nullptr;
	}
	if (fNubNotifier) {
		fNubNotifier->remove();
		fNubNotifier = nullptr;
	}
	if (fFbReplayCall) {
		(void)thread_call_cancel(fFbReplayCall);
		while (__atomic_load_n(&fReplayInFlight, __ATOMIC_ACQUIRE) != 0u) {
			IOSleep(1);
		}
	}

	detachTimersUnlocked();

	IOService *boundDrv = nullptr;
	IOService *pendingDrv = nullptr;
	bool deregInterest = false;
	IOWorkLoop *wl = nullptr;
	if (fLock) {
		IOLockLock(fLock);
		boundDrv = fBoundDriver;
		fBoundDriver = nullptr;
		deregInterest = fInterestedRegistered;
		fInterestedRegistered = false;
		pendingDrv = fPendingDriver;
		fPendingDriver = nullptr;
		wl = fWorkLoop;
		fWorkLoop = nullptr;
		IOLockUnlock(fLock);
	} else {
		boundDrv = fBoundDriver; fBoundDriver = nullptr;
		deregInterest = fInterestedRegistered; fInterestedRegistered = false;
		pendingDrv = fPendingDriver; fPendingDriver = nullptr;
		wl = fWorkLoop; fWorkLoop = nullptr;
	}

	if (boundDrv) {
		if (deregInterest) (void)boundDrv->deRegisterInterestedDriver(this);
		boundDrv->release();
	}
	if (pendingDrv) {
		pendingDrv->release();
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

void GarnetHDAU::releaseHardwareResources() {
	IODMACommand *pcmDma = nullptr;
	IODMACommand *bdlDma = nullptr;
	IODMACommand *cmdDma = nullptr;
	IOBufferMemoryDescriptor *ctrlBuf = nullptr;
	IOBufferMemoryDescriptor *bdlBuf = nullptr;
	IOBufferMemoryDescriptor *pcmBuf = nullptr;
	IOBufferMemoryDescriptor *cmdBuf = nullptr;
	IOMemoryMap *barMap = nullptr;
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
		barMap = fBarMap; fBarMap = nullptr;
		fMmio = nullptr;
		fMmioLength = 0u;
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
		barMap = fBarMap; fBarMap = nullptr;
		fMmio = nullptr;
		fMmioLength = 0u;
	}
	releaseDmaCommand(pcmDma);
	releaseDmaCommand(bdlDma);
	releaseDmaCommand(cmdDma);
	releaseBuffer(ctrlBuf);
	releaseBuffer(bdlBuf);
	releaseBuffer(pcmBuf);
	releaseBuffer(cmdBuf);
	if (barMap) {
		barMap->release();
	}
}

void GarnetHDAU::teardown() {
	__atomic_store_n(&fStopping, 1u, __ATOMIC_SEQ_CST);
	__atomic_store_n(&fReady, 0u, __ATOMIC_SEQ_CST);
	releaseHardwareResources();
	if (fDevMapper) {
		fDevMapper->release();
		fDevMapper = nullptr;
	}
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
	if (fFbReplayCall) {
		(void)thread_call_cancel(fFbReplayCall);
		thread_call_free(fFbReplayCall);
		fFbReplayCall = nullptr;
	}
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
