//
//  GarnetPrimaryFramebuffer.hpp — Built-in IOFramebuffer primary display personality for Garnet.
//
#pragma once

#ifndef GARNET_BOOTKC_LATEBIND
#define GARNET_BOOTKC_LATEBIND 0
#endif

#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#if !GARNET_BOOTKC_LATEBIND
#include <IOKit/graphics/IOFramebuffer.h>
#endif
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/thread.h>

#include "dcn/dcn41_cursor_pure.h"
#include "dcn/dcn41_ddc_pad_pure.h"
#include "dcn/dcn41_det_pure.h"
#include "dcn/dcn41_dpms_pure.h"
#include "dcn/dcn41_fams2_runtime.h"
#include "dcn/dcn41_hpd_pure.h"
#include "dcn/dcn41_vbl_irq_pure.h"
#include "dcn/dcn_audio.h"
#include "dcn/dcn_vrr.h"
#include "dcn/dp_edid_aux.h"
#include "dcn/primary_fb_pure.h"

class IOPCIDevice;
class IOWorkLoop;
class IOTimerEventSource;
class GarnetDriver;

void garnet_primary_fb_notify_driver_ready(GarnetDriver *driver);
void garnet_primary_fb_notify_sleep(GarnetDriver *driver, bool sleeping);
void garnet_primary_fb_notify_wake(GarnetDriver *driver);
void garnet_primary_fb_disarm_fams2_for_sleep(GarnetDriver *driver);
void garnet_primary_fb_disarm_fams2_for_fault();
void garnet_primary_fb_block_system_transitions(bool shutdown);
void garnet_primary_fb_resume_system_transitions();
bool garnet_primary_fb_transitions_blocked();
void garnet_primary_fb_drain_system_transitions();
uint32_t garnet_primary_fb_active_otg();
bool garnet_primary_fb_hdr_state(uint32_t *refWhiteNitsOut);
void garnet_primary_fb_notify_vbl(uint32_t otg);
void garnet_primary_fb_notify_hpd(uint32_t hpd, bool isShortPulse, bool senseHigh);
IOMemoryDescriptor *rdna4_scanout_descriptor(bool viaFramebuffer);

#if !GARNET_BOOTKC_LATEBIND
// Primary IOFramebuffer matched directly against the AMD RDNA4 PCI device (score 200000).
// CoreDisplay::GetGPUVendorForFramebufferService uses the AMD class prefix to identify the vendor.
// Declares ONLY overrides of existing IOService / IOFramebuffer virtual methods so the
// vtable layout remains strictly identical to macOS IOFramebuffer (350 slots).
class AMDGarnetPrimaryFramebuffer : public IOFramebuffer {
	OSDeclareDefaultStructors(AMDGarnetPrimaryFramebuffer)
	using super = IOFramebuffer;

public:
	void free() override;
	IOService *probe(IOService *provider, SInt32 *score) override;
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	IOReturn setProperties(OSObject *properties) override;

	bool isConsoleDevice() override;
	IODeviceMemory *getApertureRange(IOPixelAperture aperture) override;
	IODeviceMemory *getVRAMRange() override;
	IOReturn enableController() override;

	const char *getPixelFormats() override;
	IOItemCount getDisplayModeCount() override;
	IOReturn getDisplayModes(IODisplayModeID *allDisplayModes) override;
	IOReturn getInformationForDisplayMode(IODisplayModeID displayMode,
	                                      IODisplayModeInformation *info) override;
	UInt64 getPixelFormatsForDisplayMode(IODisplayModeID displayMode, IOIndex depth) override;
	IOReturn getPixelInformation(IODisplayModeID displayMode, IOIndex depth,
	                             IOPixelAperture aperture,
	                             IOPixelInformation *pixelInfo) override;
	IOReturn getCurrentDisplayMode(IODisplayModeID *displayMode, IOIndex *depth) override;
	IOReturn setDisplayMode(IODisplayModeID displayMode, IOIndex depth) override;
	IOReturn getStartupDisplayMode(IODisplayModeID *displayMode, IOIndex *depth) override;

	IOReturn setAttribute(IOSelect attribute, uintptr_t value) override;
	IOReturn getAttribute(IOSelect attribute, uintptr_t *value) override;
	IOReturn getTimingInfoForDisplayMode(IODisplayModeID displayMode,
	                                     IOTimingInformation *info) override;
	IOReturn validateDetailedTiming(void *description, IOByteCount descripSize) override;
	IOReturn setDetailedTimings(OSArray *array) override;
	IOReturn setGammaTable(UInt32 channelCount, UInt32 dataCount,
	                       UInt32 dataWidth, void *data) override;
	IOReturn setGammaTable(UInt32 channelCount, UInt32 dataCount,
	                       UInt32 dataWidth, void *data, bool syncToVBL) override;

	IOItemCount getConnectionCount() override;
	IOReturn setAttributeForConnection(IOIndex connectIndex, IOSelect attribute,
	                                   uintptr_t value) override;
	IOReturn getAttributeForConnection(IOIndex connectIndex, IOSelect attribute,
	                                   uintptr_t *value) override;
	bool hasDDCConnect(IOIndex connectIndex) override;
	IOReturn getDDCBlock(IOIndex connectIndex, UInt32 blockNumber, IOSelect blockType,
	                     IOOptionBits options, UInt8 *data, IOByteCount *length) override;
	IOReturn registerForInterruptType(IOSelect interruptType,
	                                  IOFBInterruptProc proc, OSObject *target,
	                                  void *ref, void **interruptRef) override;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Woverloaded-virtual"
	IOReturn unregisterInterrupt(void *interruptRef) override;
#pragma clang diagnostic pop
	IOReturn setInterruptState(void *interruptRef, UInt32 state) override;
	IOReturn setCursorImage(void *cursorImage) override;
	IOReturn setCursorState(SInt32 x, SInt32 y, bool visible) override;

	void onDriverReady(GarnetDriver *driver);
	void onSystemSleep(bool sleeping);
	void onSystemWake(GarnetDriver *driver);
	void disarmFams2ForSleep(GarnetDriver *driver);
	void disarmFams2ForFault();
	void drainSystemTransitions();
	void onHardwareVbl(uint32_t otg);
	void onHardwareHpd(uint32_t hpd, bool isShortPulse, bool senseHigh);

private:
	void initForPM();
	void registerPeerLocked(GarnetDriver *driver);
	void readProviderEdid(IOService *provider);
	bool readLiveHardwareEdid(IOPCIDevice *pci, GarnetDriver *driver);
	void queryClockCaps(IOPCIDevice *pci, GarnetDriver *driver);
	void rebuildModeTable(uint32_t w, uint32_t h, uint32_t rb);
	void publishTimingRangeProperty();
	void recordAttrTelemetry(uint8_t op, IOSelect attribute, uintptr_t value);
	void publishAttrTelemetry();
	void recordGammaTelemetry(UInt32 channelCount, UInt32 dataCount,
	                          UInt32 dataWidth, void *data, bool syncToVBL);
	void publishHdrAtomicStateLocked(bool active, uint32_t refWhiteNits);
	void syncHdr10SignalingLocked(GarnetDriver *knownDriver, IOIndex effectiveDepth,
	                              const void *existingModesetHw = nullptr);
	void refreshAudioAndVrrCapsLocked();
	void syncAudioAndVrrLocked(GarnetDriver *knownDriver,
	                           const rdna4edidmodes::DetailedTiming *overrideTiming = nullptr,
	                           const void *existingModesetHw = nullptr);
	void teardownAudioAndVrrLocked(GarnetDriver *knownDriver, const char *reason,
	                               const void *existingModesetHw = nullptr);
	bool allow30Bit() const;
	bool applyPlaneDepthOnlyLocked(IOIndex depth, GarnetDriver *driver);
	void clearConsoleVram(uint32_t bytes);
	bool applyHardwareModeLocked(const rdna4edidmodes::DetailedTiming &target,
	                             bool forceRetrain = false,
	                             GarnetDriver *knownDriver = nullptr,
	                             bool deferPostModePolicy = false,
	                             int32_t targetDepth = -1);
	bool applyDpmsLocked(bool wantOn, GarnetDriver *knownDriver = nullptr, bool systemWake = false);
	void updateUclkPolicyLocked(GarnetDriver *driver, const rdna4det::Hw &detHw,
	                            uint32_t hActive, uint32_t hTotal,
	                            uint32_t vActive, uint32_t vTotal,
	                            uint64_t pixelClockHz, bool dscEnabled);
	void optimizeDet0AndUclkLocked(GarnetDriver *driver);
	void syncFams2AtomicsLocked();
	void publishSubvpStatusLocked(GarnetDriver *driver, const char *status);
	rdna4pwr::Fams2ModeProof currentFams2ProofLocked() const;
	uint32_t currentDet0BytesLocked() const;
	void resetFams2AfterWakeLocked();
	void disarmFams2Locked(GarnetDriver *driver, const rdna4det::Hw *existingHw,
	                       rdna4fams2rt::DisarmReason reason, bool pinUclk);
	void disarmFams2ForSystemTransitionLocked();
	void configureDmlFams2AndDetLocked(GarnetDriver *driver, const rdna4det::Hw &detHw,
	                                   const rdna4edidmodes::DetailedTiming *overrideTiming,
	                                   bool dscEnabled);
	void checkSubvpCursorEligibility(GarnetDriver *driver, bool visible, uint32_t w, uint32_t h);
	uint64_t acquireUclkWatchLeaseLocked(GarnetDriver *driver);
	bool pinUclkForModesetLocked(GarnetDriver *driver, bool systemWake = false);
	bool ensureUclkWatchdog();
	void scheduleUclkWatchdogLocked();
	void syncUclkWatchdog();
	void teardownUclkWatchdog();
	static void onUclkWatchdog(OSObject *owner, IOTimerEventSource *sender);
	bool captureConsoleAndBar0(IOPCIDevice *pci);
	bool ensureVblTimer();
	void teardownVblTimer();
	uint32_t vblPeriodUs() const;
	uint64_t vblNowNs() const;
	bool vblHwActive() const;
	uint32_t vblInitialTimeoutUs() const;
	void syncHardwareVbl(bool want);
	void recoverHardwareVblAckIfNeeded();
	void vblDispatchEnter();
	void vblDispatchExit();
	void vblDispatchDrain();
	static void vblRetainTarget(OSObject *target);
	static void vblReleaseTarget(OSObject *target);
	static void onVblTimer(OSObject *owner, IOTimerEventSource *sender);
	bool ensureHpdTimer();
	void teardownHpdTimer();
	uint64_t hpdNowMs() const;
	void applyHpdTimerAction(const rdna4hpd::Action &act, IOTimerEventSource *retainedTimer);
	void scheduleHpdWatchdogIfNeeded();
	void syncHardwareHpd(bool want, GarnetDriver *knownDriver = nullptr);
	bool runHpdRecoveryLocked(rdna4hpd::Reason reason, bool *outSenseStillHigh);
	static void onHpdTimer(OSObject *owner, IOTimerEventSource *sender);
	void initCursorSlot(GarnetDriver *driver);
	void teardownCursorSlot();
	void disableCursorLocked(GarnetDriver *driver);
	void reprogramCursorAfterModesetLocked(GarnetDriver *driver);
	uint32_t currentPixelClockKhz() const;

	IOPCIDevice *fPci { nullptr };
	rdna4fbprimary::ModeTable fModeTable {};
	rdna4aux::ActiveOutput fActiveOutput {};
	rdna4aux::DpcdCaps fDpcdCaps {};
	uint32_t fMaxDispClkKhz { 0u };
	uint32_t fMaxDppClkKhz { 0u };
	uint8_t fActiveLinkRate { 0u };
	uint8_t fLinkBpcCap { 10u };
	uint8_t fActiveLinkBpc { 8u };
	uint16_t fActiveDscBppX16 { 0u };
	bool fActiveDscOn { false };
	bool fFb30Gate { false };
	bool fHdrAdvGate { false };
	bool fHdr10Gate { false };
	bool fHdrRequested { false };
	bool fHdrMetaValid { false };
	bool fHdr10Active { false };
	uint32_t fHdrRefWhiteNits { 0u };
	uint8_t fHdrMetaV1Raw[64] {};
	rdna4edidmodes::CtaColorCaps fCtaCaps {};
	IOLock *fTelemetryLock { nullptr };
	rdna4fbprimary::FbTelemetryState *fTelemetry { nullptr };
	uint8_t fEdid[rdna4edidmodes::BlockSize * rdna4edidmodes::MaxBlocks] {};
	size_t fEdidLen { 0u };
	uint64_t fBar0Phys { 0u };
	uint64_t fBar0Size { 0u };
	uint64_t fConsolePhys { 0u };
	uint64_t fConsoleLen { 0u };
	IODisplayModeID fCurrentMode { 1 };
	IOIndex fCurrentDepth { 0 };
	uint32_t fPowerState { 2u };
	uint32_t fConnPower { 1u };
	IOLock *fDpmsLock { nullptr };
	bool fDpmsAllowed { true };
	bool fDpmsOff { false };
	rdna4dpms::HdmiSavedState fHdmiDpmsSaved {};
	bool fDpmsSavedCursorVisible { false };
	bool fDet0Allowed { true };
	bool fUclkForcePin { false };
	bool fFams2Allowed { true };
	bool fMallAllowed { false };
	rdna4pwr::SubvpStage fSubvpStage { rdna4pwr::SubvpStage::kOff };
	bool fDet0Expanded { false };
	uint64_t fModeGeneration { 0u };
	rdna4fams2rt::RuntimeState fFams2State {};
	volatile uint32_t fFams2Live { 0u };
	volatile uint32_t fSubvpActive { 0u };
	enum class UclkFloor { Unmanaged, Pinned, MayBeLowered };
	UclkFloor fUclkFloor { UclkFloor::Unmanaged };
	bool fUclkUnpinTripped { false };
	IOLock *fUclkTimerLock { nullptr };
	IOWorkLoop *fUclkWorkLoop { nullptr };
	IOTimerEventSource *fUclkTimer { nullptr };
	volatile uint32_t fUclkTimerReady { 0u };
	uintptr_t fUclkWatchGeneration { 0u };
	uintptr_t fUclkWatchArmedGeneration { 0u };
	bool fUclkWatchNeedsArm { false };
	uint8_t fUclkWatchLeaseMisses { 0u };
	bool fUclkLeasePinPending { false };
	uint8_t fUclkRecoveryAttempts { 0u };
	bool fPmRegistered { false };
	IOPMDriverAssertionID fIdleSleepAssertion { 0 };
	bool fPeerRegistered { false };
	uint64_t fPeerGeneration { 0u };
	IOLock *fVblLock { nullptr };
	IOLock *fVblDispatchLock { nullptr };
	thread_t fVblDispatchOwner { nullptr };
	IOWorkLoop *fVblWorkLoop { nullptr };
	IOTimerEventSource *fVblTimer { nullptr };
	IOFBInterruptProc fVblProc { nullptr };
	OSObject *fVblTarget { nullptr };
	void *fVblRef { nullptr };
	bool fVblEnabled { false };
	bool fVblIrqAllowed { true };
	bool fVblHwArmed { false };
	uint32_t fVblOtg { 0u };
	uint64_t fVblLastHwNs { 0u };
	uint64_t fVblHwCount { 0u };
	uint64_t fVblTimerCount { 0u };
	bool fStopping { false };

	IOLock *fCursorLock { nullptr };
	IODeviceMemory *fCursorMem { nullptr };
	IOMemoryMap *fCursorMap { nullptr };
	uint32_t *fCursorVram { nullptr };
	uint32_t *fCursorStaging { nullptr };
	uint64_t fCursorMcAddr { 0u };
	uint32_t fCursorPipe { 0u };
	uint32_t fCursorW { 0u };
	uint32_t fCursorH { 0u };
	uint32_t fCursorHotX { 0u };
	uint32_t fCursorHotY { 0u };
	int32_t fCursorX { 0 };
	int32_t fCursorY { 0 };
	bool fCursorVisible { false };
	bool fCursorHwAvailable { false };
	bool fCursorNeedsProgram { false };
	bool fCursorDpmsSuspended { false };

	IOLock *fHpdLock { nullptr };
	IOWorkLoop *fHpdWorkLoop { nullptr };
	IOTimerEventSource *fHpdTimer { nullptr };
	rdna4hpd::StateMachine fHpdState {};
	bool fHpdRecoverAllowed { true };
	bool fHpdHwArmed { false };
	bool fHpdDestWriteFailed { false };
	bool fSystemSleeping { false };
	uint32_t fHpdPin { 0u };
	rdna4dcn::AudioRuntimeState fAudioState {};
	rdna4dcn::VrrRuntimeState fVrrState {};
};
#endif // !GARNET_BOOTKC_LATEBIND
