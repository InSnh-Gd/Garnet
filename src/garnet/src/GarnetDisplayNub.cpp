// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetDisplayNub.cpp: Dynamic ABI 3 secondary display nub lifecycle and
// GarnetDispOps platform-function provider.
#include "GarnetDisplayNub.hpp"
#include "GarnetDriver.hpp"
#include "garnet_version.h"
#include "amd/amdgpu_log.h"
#include "amd/native_edid_map_pure.h"
#include "dcn/dcn_secondary_plane.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <string.h>

#define NUBLOG(fmt, ...) AMDGPU_LOG("dispnub", fmt, ##__VA_ARGS__)

#define super IOService
OSDefineMetaClassAndStructors(GarnetDisplayNub, IOService)

namespace {

IOLock *gNubLock = nullptr;
GarnetDisplayNub *gNubs[GARNET_DISP_INDEX_MAX] {};
volatile uint32_t gPublishedCount = 0u;

void ensure_nub_lock() {
	if (gNubLock) return;
	IOLock *l = IOLockAlloc();
	if (l && !OSCompareAndSwapPtr(nullptr, l, &gNubLock)) IOLockFree(l);
}

void recount_published_locked() {
	uint32_t cnt = 0u;
	for (uint32_t i = 0u; i < GARNET_DISP_INDEX_MAX; ++i) {
		if (gNubs[i] != nullptr) ++cnt;
	}
	__atomic_store_n(&gPublishedCount, cnt, __ATOMIC_RELEASE);
}

bool nub_owned_locked(const void *raw, uint32_t *indexOut) {
	if (!raw) return false;
	for (uint32_t i = 0u; i < GARNET_DISP_INDEX_MAX; ++i) {
		if (gNubs[i] == raw) {
			if (indexOut) *indexOut = i + 1u;
			return true;
		}
	}
	return false;
}

} // namespace

const GarnetDispOps GarnetDisplayNub::kDispOps = {
	GARNET_DISP_OPS_MAGIC,
	GARNET_DISP_ABI,
	GARNET_DISP_OPS_MIN,
	GARNET_KEXT_BUILD,
	GARNET_DISP_F_DYNAMIC_GEOM,
	0u,
	&GarnetDisplayNub::opSnapshot,
	&GarnetDisplayNub::opPower,
	&GarnetDisplayNub::opTrace,
	nullptr,
	nullptr,
	nullptr,
};

IOReturn GarnetDisplayNub::callPlatformFunction(const OSSymbol *functionName,
                                                bool waitForFunction,
                                                void *param1,
                                                void *param2,
                                                void *param3,
                                                void *param4) {
	if (functionName && strcmp(functionName->getCStringNoCopy(), GARNET_DISP_FN_SYMBOL) == 0) {
		if (!param1) return kIOReturnBadArgument;
		*static_cast<const GarnetDispOps **>(param1) = &kDispOps;
		return kIOReturnSuccess;
	}
	return super::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

void GarnetDisplayNub::free(void) {
	if (fOwner) {
		fOwner->release();
		fOwner = nullptr;
	}
	super::free();
}

int GarnetDisplayNub::opSnapshot(void *nub, struct GarnetDispSnap *out) {
	if (!nub || !out || !gNubLock) return -1;
	IOLockLock(gNubLock);
	uint32_t idx = 0u;
	if (!nub_owned_locked(nub, &idx)) {
		IOLockUnlock(gNubLock);
		return -1;
	}
	GarnetDisplayNub *self = gNubs[idx - 1u];
	if (!self || !self->fSnapValid || self->fSnap.index != idx) {
		IOLockUnlock(gNubLock);
		return -1;
	}
	*out = self->fSnap;
	IOLockUnlock(gNubLock);
	return (garnetdisp_snap_valid_dynamic(out) == GARNET_DSV_OK) ? 0 : -1;
}

int GarnetDisplayNub::opPower(void *nub, uint32_t state) {
	if (!nub || !gNubLock) return -1;
	GarnetDriver *owner = nullptr;
	uint32_t idx = 0u;
	IOLockLock(gNubLock);
	if (nub_owned_locked(nub, &idx)) {
		GarnetDisplayNub *self = gNubs[idx - 1u];
		if (self && self->fOwner) {
			owner = self->fOwner;
			owner->retain();
		}
	}
	IOLockUnlock(gNubLock);
	if (!owner || idx == 0u) return -1;

	const bool powerOn = (state >= 2u);
	const bool ok = rdna4dcn::setSecondaryPlanePower(owner, idx, powerOn);
	owner->release();
	return ok ? 0 : -1;
}

void GarnetDisplayNub::opTrace(uint32_t ev, uint64_t a, uint64_t b) {
	NUBLOG("trace ev=%u a=%#llx b=%llu",
	       ev, static_cast<unsigned long long>(a), static_cast<unsigned long long>(b));
}

bool GarnetDisplayNub::publishDynamic(GarnetDriver *owner,
                                      const GarnetDispSnap &snap,
                                      uint32_t hTotal,
                                      uint32_t vTotal,
                                      bool isDp) {
	if (!owner || !owner->pci()) return false;
	const uint32_t sv = garnetdisp_snap_valid_dynamic(&snap);
	if (sv != GARNET_DSV_OK) {
		NUBLOG("publish refused: snapshot invalid (code=%u index=%u)", sv, snap.index);
		return false;
	}

	ensure_nub_lock();
	if (!gNubLock) return false;

	// Replace any existing nub on this display index cleanly.
	withdraw(snap.index);

	GarnetDisplayNub *nub = OSTypeAlloc(GarnetDisplayNub);
	if (!nub) return false;
	if (!nub->init()) {
		nub->release();
		return false;
	}

	owner->retain();
	nub->fOwner = owner;
	nub->fSnap = snap;
	nub->fHTotal = hTotal;
	nub->fVTotal = vTotal;
	nub->fIsDp = isDp;
	nub->fSnapValid = true;

	nub->setProperty(GARNET_DISP_INDEX_KEY, snap.index, 32);
	nub->setProperty("Garnet,DisplayTransport", isDp ? "DP" : "HDMI");
	nub->setProperty("Garnet,DisplayOTG", snap.otg, 32);

	IOPCIDevice *pci = owner->pci();
	if (!nub->attach(pci)) {
		NUBLOG("publish index=%u attach to IOPCIDevice failed", snap.index);
		nub->release();
		return false;
	}

	IOLockLock(gNubLock);
	gNubs[snap.index - 1u] = nub;
	recount_published_locked();
	IOLockUnlock(gNubLock);

	nub->registerService();
	NUBLOG("published index=%u otg=%u %ux%u pitch=%u %s",
	       snap.index, snap.otg, snap.w, snap.h, snap.pitchBytes, isDp ? "DP" : "HDMI");
	return true;
}

void GarnetDisplayNub::withdraw(uint32_t index) {
	if (index < 1u || index > GARNET_DISP_INDEX_MAX || !gNubLock) return;
	GarnetDisplayNub *nub = nullptr;
	IOLockLock(gNubLock);
	nub = gNubs[index - 1u];
	gNubs[index - 1u] = nullptr;
	recount_published_locked();
	IOLockUnlock(gNubLock);

	if (!nub) return;
	nub->fSnapValid = false;
	IOService *prov = nub->getProvider();
	(void)nub->terminate(kIOServiceRequired | kIOServiceSynchronous);
	if (prov) {
		nub->detach(prov);
	}
	nub->release();
	NUBLOG("withdrew index=%u", index);
}

void GarnetDisplayNub::shutdownAll() {
	for (uint32_t idx = 1u; idx <= GARNET_DISP_INDEX_MAX; ++idx) {
		withdraw(idx);
	}
}

bool GarnetDisplayNub::anyPublished() {
	return __atomic_load_n(&gPublishedCount, __ATOMIC_ACQUIRE) != 0u;
}

uint32_t GarnetDisplayNub::publishedCount() {
	return __atomic_load_n(&gPublishedCount, __ATOMIC_ACQUIRE);
}

IOService *GarnetDisplayNub::framebufferOf(uint32_t index) {
	if (index < 1u || index > GARNET_DISP_INDEX_MAX || !gNubLock) return nullptr;

	GarnetDisplayNub *nub = nullptr;
	bool snapValid = false;
	uint32_t snapIndex = 0u;
	IOLockLock(gNubLock);
	nub = gNubs[index - 1u];
	if (nub) {
		nub->retain();
		snapValid = nub->fSnapValid;
		snapIndex = nub->fSnap.index;
	}
	IOLockUnlock(gNubLock);
	if (!nub) return nullptr;

	const bool opsOk = (garnetdisp_ops_check_for(&kDispOps, index) == GARNET_DOV_OK);
	const bool indexOk = (snapIndex == index);

	IOService *foundFb = nullptr;
	uint32_t fbChildren = 0u;
	bool classOk = false;
	if (OSIterator *it = nub->getChildIterator(gIOServicePlane)) {
		while (OSObject *obj = it->getNextObject()) {
			IOService *child = OSDynamicCast(IOService, obj);
			if (!child) continue;
			++fbChildren;
			const OSMetaClass *mc = child->getMetaClass();
			const char *cname = mc ? mc->getClassName() : nullptr;
			if (cname && strcmp(cname, "GarnetFramebuffer") == 0) {
				classOk = true;
				foundFb = child;
			}
		}
		it->release();
	}

	const rdna4edid::FbVerdict v = rdna4edid::framebuffer_verdict(
	    /*ownNub=*/true, opsOk, indexOk, snapValid, fbChildren, classOk);
	if (v != rdna4edid::kFbOk || !foundFb) {
		nub->release();
		return nullptr;
	}
	foundFb->retain();
	nub->release();
	return foundFb;
}

bool GarnetDisplayNub::activeRegionForIndex(uint32_t index,
                                            uint64_t *w,
                                            uint64_t *h,
                                            uint64_t *stride,
                                            uint64_t *bytes) {
	if (!w || !h || !stride || !bytes || index < 1u || index > GARNET_DISP_INDEX_MAX) return false;
	rdna4dcn::SecondaryPlaneInfo info {};
	if (!rdna4dcn::querySecondaryPlane(index, &info) || !info.active) return false;
	*w = info.width;
	*h = info.height;
	*stride = info.pitchBytes;
	*bytes = info.frameBytes;
	return true;
}

bool GarnetDisplayNub::writeRegion(uint32_t index, uint64_t offset, const void *src, size_t len) {
	return rdna4dcn::writeSecondaryPlaneRegion(index, offset, src, len);
}

bool GarnetDisplayNub::timingForIndex(uint32_t index, uint32_t *otgOut, uint64_t *pixHzOut) {
	if (index < 1u || index > GARNET_DISP_INDEX_MAX || !gNubLock) return false;
	IOLockLock(gNubLock);
	GarnetDisplayNub *nub = gNubs[index - 1u];
	if (!nub || !nub->fSnapValid) {
		IOLockUnlock(gNubLock);
		return false;
	}
	if (otgOut) *otgOut = nub->fSnap.otg;
	if (pixHzOut) *pixHzOut = nub->fSnap.pixHz;
	IOLockUnlock(gNubLock);
	return true;
}
