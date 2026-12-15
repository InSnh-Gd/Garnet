// GarnetHDAU.h: PCIe HD Audio controller for the RDNA 4 display-audio function.
// The controller owns CORB/RIRB, codec routing, and one cyclic output stream.
// GarnetDisplayAudio.driver maps the PCM buffer through GarnetHDAUUserClient;
// DDC volume and mute stay in the userspace plug-in.
#pragma once

#include <stdint.h>

#include "hdau_gate_pure.h"

#ifndef GARNET_HDAU_PURE_ONLY

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IONotifier.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/thread_call.h>

#include "dcn/GarnetHDAUABI.h"
#include "hda_controller_pure.h"

class IOPCIDevice;
class IOUserClient;
class GarnetHDAU;

struct GarnetHDAUIo {
	GarnetHDAU *dev { nullptr };
	uint8_t read8(uint32_t off) const;
	uint16_t read16(uint32_t off) const;
	uint32_t read32(uint32_t off) const;
	void write8(uint32_t off, uint8_t value);
	void write16(uint32_t off, uint16_t value);
	void write32(uint32_t off, uint32_t value);
	void delayUs(uint32_t us);
	void ioBarrier();
};

class GarnetHDAU : public IOService {
	OSDeclareDefaultStructors(GarnetHDAU)

public:
	bool init(OSDictionary *properties = nullptr) APPLE_KEXT_OVERRIDE;
	void free() APPLE_KEXT_OVERRIDE;
	IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn setPowerState(unsigned long powerStateOrdinal,
	                       IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	IOReturn powerStateWillChangeTo(IOPMPowerFlags capabilities,
	                                unsigned long stateNumber,
	                                IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	IOReturn powerStateDidChangeTo(IOPMPowerFlags capabilities,
	                               unsigned long stateNumber,
	                               IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	void systemWillShutdown(IOOptionBits specifier) APPLE_KEXT_OVERRIDE;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
	                       OSDictionary *properties,
	                       IOUserClient **handler) APPLE_KEXT_OVERRIDE;

	uint8_t mmioRead8(uint32_t off) const;
	uint16_t mmioRead16(uint32_t off) const;
	uint32_t mmioRead32(uint32_t off) const;
	void mmioWrite8(uint32_t off, uint8_t value);
	void mmioWrite16(uint32_t off, uint16_t value);
	void mmioWrite32(uint32_t off, uint32_t value);
	void mmioDelayUs(uint32_t us);

	bool userStart(const struct garnet_hda_start *request,
	               struct garnet_hda_info *info);
	void userStop();
	void userClientClosed();
	bool userInfo(struct garnet_hda_info *info);
	bool userStatus(struct garnet_hda_status *status);
	IOMemoryDescriptor *copyPcmMemory();
	IOMemoryDescriptor *copyControlMemory();

private:
	bool probeAndBindIommu();
	bool initBar(IOService *provider);
	bool initBuffers();
	bool initController();
	bool initCodec();
	void releaseHardwareResources();
	bool configureFormatLocked(uint32_t rateHz, uint32_t channels,
	                           uint32_t bits, uint32_t endpointHint);
	bool programStreamLocked();
	bool startStreamLocked(IOTimerEventSource **outArmTimer);
	void stopStreamLocked(IOTimerEventSource **outCancelTimer);
	void publishStaticProperties();
	void publishTelemetryLocked(bool force);
	void updateTelemetryLocked();
	void telemetryFired();
	void bindTimerFired();
	void completeGpuBind(IOService *garnetDriver);
	void detachTimersUnlocked();
	static void telemetryTrampoline(OSObject *target, IOTimerEventSource *sender);
	static void bindTimerTrampoline(OSObject *target, IOTimerEventSource *sender);
	static IOReturn stopTimerAction(OSObject *owner, void *arg0, void *arg1,
	                                void *arg2, void *arg3);
	static bool driverPublishedTrampoline(void *target, void *refCon,
	                                      IOService *newService, IONotifier *notifier);
	static bool fbPublishedTrampoline(void *target, void *refCon,
	                                  IOService *newService, IONotifier *notifier);
	static void fbReplayTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	uint32_t endpointHint() const;
	IOService *copyAudioFramebuffer(uint32_t endpointHint) const;
	bool applyDisplayAudioRate(uint32_t rateHz, uint32_t channels, uint32_t endpoint);
	void fillInfoLocked(struct garnet_hda_info *info) const;
	void fillStatusLocked(struct garnet_hda_status *status);
	void publishControlLocked(bool force);
	void teardown();

	IOPCIDevice *fPci { nullptr };
	IOPCIDevice *fGpuPci { nullptr };
	IOService *fBoundDriver { nullptr };
	IOService *fPendingDriver { nullptr };
	IONotifier *fDriverNotifier { nullptr };
	IONotifier *fFbNotifier { nullptr };
	IONotifier *fNubNotifier { nullptr };
	IOMemoryMap *fBarMap { nullptr };
	volatile uint8_t *fMmio { nullptr };
	uint32_t fMmioLength { 0u };

	IOWorkLoop *fWorkLoop { nullptr };
	IOTimerEventSource *fTimer { nullptr };
	IOTimerEventSource *fBindTimer { nullptr };
	thread_call_t fFbReplayCall { nullptr };
	IOLock *fLock { nullptr };
	IOLock *fOpLock { nullptr };

	GarnetHDAUIo fIo {};
	rdna4hda::Controller<GarnetHDAUIo> fCtl { fIo };
	rdna4hda::Caps fCaps {};
	rdna4hda::Topology fTopo {};
	rdna4hda::Route fRoute {};
	rdna4hda::RateReplayCache fRateCache {};
	uint16_t fCodecMask { 0u };

	IOBufferMemoryDescriptor *fCmdBuf { nullptr };
	IOBufferMemoryDescriptor *fPcmBuf { nullptr };
	IOBufferMemoryDescriptor *fBdlBuf { nullptr };
	IOBufferMemoryDescriptor *fCtrlBuf { nullptr };
	class IODMACommand *fCmdDma { nullptr };
	class IODMACommand *fPcmDma { nullptr };
	class IODMACommand *fBdlDma { nullptr };
	class IOMapper *fDevMapper { nullptr };
	uint64_t fCmdPhys { 0u };
	uint64_t fPcmPhys { 0u };
	uint64_t fBdlPhys { 0u };
	uint32_t *fCorb { nullptr };
	uint32_t *fRirb { nullptr };
	int16_t *fPcm { nullptr };
	uint8_t *fBdl { nullptr };
	volatile struct garnet_hda_control *fCtrl { nullptr };

	uint32_t fPcmFrames { kGarnetHDAUPcmBufferBytes / 4u };
	uint32_t fFrameBytes { 4u };
	uint32_t fSampleRate { 48000u };
	uint32_t fChannels { 2u };
	uint32_t fBits { 16u };
	uint16_t fFormat { 0x0011u };
	uint8_t fTag { 1u };
	uint32_t fStreamIndex { 0u };
	uint32_t fEndpointHint { 0xFFFFFFFFu };

	uint32_t fGeneration { 1u };
	uint32_t fLastFrame { 0u };
	uint32_t fWrapCount { 0u };
	uint64_t fFramesPlayed { 0u };
	uint64_t fPlayHostTime { 0u };
	uint64_t fZeroSampleTime { 0u };
	uint64_t fZeroHostTime { 0u };
	uint64_t fWaitStartNs { 0u };
	uint32_t fLpibBytes { 0u };
	uint32_t fStreamStatus { 0u };
	uint32_t fErrors { 0u };
	uint32_t fPublishTick { 0u };
	bool fHaveLpib { false };
	bool fSuspended { false };
	bool fRouteValid { false };
	bool fPmInited { false };
	bool fBindStarted { false };
	bool fDormant { false };
	bool fInterestedRegistered { false };
	bool fIommuActive { false };
	bool fIommuDomainBound { false };
	char fIommuMapperName[64] { "none" };

	volatile uint32_t fReady { 0u };
	volatile uint32_t fStopping { 0u };
	volatile uint32_t fClientOpen { 0u };
	volatile uint32_t fRunning { 0u };
	volatile uint32_t fS5Quiesced { 0u };
	volatile uint32_t fReplayInFlight { 0u };
};

#endif // GARNET_HDAU_PURE_ONLY
