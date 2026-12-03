// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetDisplayNub.hpp: IOService nub published under IOPCIDevice for each
// active secondary display pipe, exposing "garnet.disp.ops" (ABI 3) so
// GarnetFramebuffer in GarnetAccel.kext attaches cleanly.
#pragma once

#include <IOKit/IOService.h>
#include <stddef.h>
#include <stdint.h>

#include "GarnetDisplayOps.h"

class GarnetDriver;

class GarnetDisplayNub : public IOService {
	OSDeclareDefaultStructors(GarnetDisplayNub)

public:
	using IOService::callPlatformFunction;

	IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
	                              void *param1, void *param2, void *param3, void *param4) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

	static bool publishDynamic(GarnetDriver *owner,
	                           const GarnetDispSnap &snap,
	                           uint32_t hTotal,
	                           uint32_t vTotal,
	                           bool isDp);
	static void withdraw(uint32_t index);
	static void shutdownAll();

	static bool anyPublished();
	static uint32_t publishedCount();
	static IOService *framebufferOf(uint32_t index);

	static bool activeRegionForIndex(uint32_t index,
	                                 uint64_t *w,
	                                 uint64_t *h,
	                                 uint64_t *stride,
	                                 uint64_t *bytes);
	static bool writeRegion(uint32_t index, uint64_t offset, const void *src, size_t len);
	static bool timingForIndex(uint32_t index, uint32_t *otgOut, uint64_t *pixHzOut);

private:
	static const GarnetDispOps kDispOps;
	static int opSnapshot(void *nub, struct GarnetDispSnap *out);
	static int opPower(void *nub, uint32_t state);
	static void opTrace(uint32_t ev, uint64_t a, uint64_t b);

	GarnetDriver  *fOwner { nullptr };
	GarnetDispSnap fSnap {};
	uint32_t       fHTotal { 0u };
	uint32_t       fVTotal { 0u };
	bool           fIsDp { false };
	bool           fSnapValid { false };
};
