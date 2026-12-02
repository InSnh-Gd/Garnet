//
//  GarnetDisplayNub.hpp - the software nub the Aux-KC framebuffer (GarnetFramebuffer in org.garnet.accel 0.0.4; 0.0.6 adds the monitor A's personality) matches, kext 0.0.652, milestone M5
//  (GarnetFramebuffer design; 0.0.658: one nub PER DISPLAY INDEX, "monitor A (instance 1) plane + framebuffer spec at 1080p60" section 4).
//
//  GarnetDisplayNub : IOService, attached to the GPU's IOPCIDevice (NOT to GarnetDriver: IOAccelDisplayMachine::start finds a framebuffer only two levels below its provider, so
//  PCI -> nub -> framebuffer is found and PCI -> GarnetDriver -> nub -> framebuffer is not; M6 needs that), with GarnetDisplayIndex = 1 (the monitor B) or 2 (the monitor A, 0.0.658). It is published ON DEMAND by the accel verb
//  `fbpublish 2` / `fbpublish 1` (action 105), NEVER at boot, and there is NO withdraw in M5: a reboot is the only way back. Publishing writes no register: it reads the live plane gates and the monitor B's
//  EDID (the DC_I2C engine, exactly as `accel ddcread`) and creates an IORegistry object.
//
//  The nub answers callPlatformFunction("garnet.disp.ops", false, &ops, ...) with the ops table of GarnetDisplayOps.h (ABI 2): the IMMUTABLE snapshot taken at publish, a power hook that only logs
//  and a trace hook. The pure decisions are amd/native_fb_pure.h (host-tested by tests/native_disp_test.cpp).
//
#ifndef GarnetDisplayNub_hpp
#define GarnetDisplayNub_hpp

#include <IOKit/IOService.h>
#include <IOKit/IOReturn.h>
#include "GarnetDisplayOps.h"

class GarnetDriver;

class GarnetDisplayNub : public IOService {
	OSDeclareDefaultStructors(GarnetDisplayNub)
	using super = IOService;

public:
	// The verb `fbpublish 2` (the monitor B) / `fbpublish 1` (the monitor A, 0.0.658) (accel action 105): out[0..12] = the rdna4fb::Status and the published values; returns the status. All gating is rdna4fb::pre_verdict / live_verdict / data_verdict.
	static uint32_t publishVerb(GarnetDriver *owner, uint64_t arg, uint64_t *out, unsigned count);
	// Automatic secondary HDMI nub publication under garnet-dual-display=1 (default OFF).
	// Validates the live HELD plane + DDC EDID directly and registers the matching GarnetDisplayNub.
	static uint32_t autoPublishSecondary(GarnetDriver *owner, uint32_t inst, const uint8_t edid[256]);
	// ABI 3 dynamic-geometry secondary nub publication for arbitrary EDID modes/ports.
	static uint32_t autoPublishSecondaryDynamic(GarnetDriver *owner, const GarnetDispGeom &geom,
	                                            const uint8_t edid[256], uint32_t edidLen);
	// Publish read-only dual-display status properties on GarnetDriver for Garnet.app / garnetctl.
	static void publishDualDisplayProperties(GarnetDriver *owner, bool enabled,
	                                         const char *state, const char *mode, const char *reason);
	// Parameterized secondary HDMI DPMS off/on and S3 suspend/resume helpers.
	static bool setSecondaryPower(uint32_t inst, bool on);
	static void suspendSecondaryForS3();
	static void resumeSecondaryAfterS3();
	// GarnetDriver::stop: terminate the nub if it is published (no-op otherwise).
	static void shutdown();
	// Drain any in-flight secondary op_power() hardware DPMS transition before sleep/shutdown/stop.
	static void drainSystemTransitions();
	// The published nub (NOT retained: an identity), or NULL. 0.0.658: the first one (the monitor B's, else the monitor A's).
	static IOService *published();
	// 0.0.659 (M6 Stage 1a): the GarnetFramebuffer that started on the nub of display index `index` (1 = the monitor B, 2 = the monitor A), RETAINED (the caller releases), or NULL when the nub or its framebuffer does not exist.
	static IOService *framebufferOf(uint32_t index);

	IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2, void *param3, void *param4) override;
	void free() override;
};

#endif /* GarnetDisplayNub_hpp */
