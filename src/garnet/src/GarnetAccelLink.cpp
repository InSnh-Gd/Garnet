//
//  GarnetAccelLink.cpp - direct-PCI link and ABI 4 ops table shared with GarnetAccel.kext.
//  Plain module (not an IOService): GarnetDriver answers callPlatformFunction(GARNET_METAL_FN_SYMBOL)
//  with garnet_accel_link::ops(), and the accelerator attaches directly to the GPU's IOPCIDevice.
//
#include "GarnetAccelLink.hpp"
#include "GarnetBootSequencer.hpp"
#include "GarnetDriver.hpp"
#include "GarnetMetalOps.h"
#include "garnet_version.h"
#include "GarnetNativeClient.hpp"
#include "amd/native_metal_pure.h"
#include "amd/native_s1b.h"
#include "amd/native_s1c.h"
#include "amd/garnet_multisession_pure.h"
#include "amd/native_disp.h"
#include "amd/native_disp_pure.h"
#include "amd/amdgpu_log.h"
#include "amd/amdgpu_asic.h"
#include "amd/garnet_vcn_device.h"
#include "amd/garnet_telemetry.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>

#define MNLOG(fmt, ...) AMDGPU_LOG("metal", fmt, ##__VA_ARGS__)

IOService *garnet_driver_pci(void);

static_assert(garnetmetal::kNotReady == (uint32_t)kIOReturnNotReady && garnetmetal::kBadArg == (uint32_t)kIOReturnBadArgument && garnetmetal::kNotFound == (uint32_t)kIOReturnNotFound &&
              garnetmetal::kUnsupported == (uint32_t)kIOReturnUnsupported && garnetmetal::kExclusive == (uint32_t)kIOReturnExclusiveAccess &&
              garnetmetal::kBusy == (uint32_t)kIOReturnBusy && garnetmetal::kNoMemory == (uint32_t)kIOReturnNoMemory && garnetmetal::kOk == (uint32_t)kIOReturnSuccess,
              "the pure header's codes are the IOReturn.h values");

static_assert(GARNET_METAL_UC_GARNETN == GARNETN_UC_TYPE, "the aux kext's copy of the 'GRNT' type equals the user-client ABI's");

uint32_t garnetmetal_factory_mask_now(void) {
	uint32_t v = 0;
	const bool present = PE_parse_boot_argn("garnet-metal-fact", &v, sizeof(v));
	return rdna4disp::fact_mask(rdna4disp_latched_on(), garnetmetal::factory_mask(present, v), rdna4disp_fact_bits());
}

namespace {

IOLock                *gLock = nullptr;
GarnetDriver          *gOwner = nullptr;        // borrowed until shutdown; retained locally across create/pre_register
IOService             *gAccel = nullptr;        // retained from pre_register until unlink/shutdown
volatile uint32_t      gLinked = 0;             // 1 while accelerator link is live
volatile uint32_t      gEverLinked = 0;         // sticky: 1 once linked this boot (fbpublish interlock)
volatile uint32_t      gReadyNo = 0;            // sticky: 1 once HUNG latched this boot (Garnet,Ready stays 0)

struct Dev {
	uint32_t                    magic;
	IOBufferMemoryDescriptor   *md;
	volatile uint32_t          *va;
	void                       *accel;   // identity only (NOT retained)
};
constexpr uint32_t kDevMagic = 0x4D44564Eu;
// Static singleton storage so concurrent lock-free readers never observe freed memory.
Dev  gStaticDev {};
Dev *gDev = nullptr;

const char kAccelName[] = "Garnet Accelerator";

uint64_t now_ns() {
	uint64_t t = 0, ns = 0;
	clock_get_uptime(&t);
	absolutetime_to_nanoseconds(t, &ns);
	return ns;
}

void ensure_lock() {
	if (gLock) return;
	IOLock *l = IOLockAlloc();
	if (l && !OSCompareAndSwapPtr(nullptr, l, &gLock)) IOLockFree(l);
}

OSDictionary *build_hevc_caps_dict(const uint32_t *profiles, uint32_t count,
                                   const char *levelKey, uint32_t maxLevel,
                                   bool includeRatings) {
	OSDictionary *caps = OSDictionary::withCapacity(includeRatings ? 4 : 2);
	OSDictionary *perProfile = OSDictionary::withCapacity(count);
	OSArray *profileArr = OSArray::withCapacity(count);
	bool ok = caps && perProfile && profileArr;
	for (uint32_t i = 0; ok && i < count; ++i) {
		char keyBuf[8];
		snprintf(keyBuf, sizeof(keyBuf), "%u", profiles[i]);
		OSDictionary *detail = OSDictionary::withCapacity(1);
		OSNumber *lvl = OSNumber::withNumber((uint64_t)maxLevel, 32);
		OSNumber *profNum = OSNumber::withNumber((uint64_t)profiles[i], 32);
		ok = detail && lvl && profNum &&
		     detail->setObject(levelKey, lvl) &&
		     perProfile->setObject(keyBuf, detail) &&
		     profileArr->setObject(profNum);
		if (detail) detail->release();
		if (lvl) lvl->release();
		if (profNum) profNum->release();
	}
	if (ok) {
		ok = caps->setObject("VTPerProfileDetails", perProfile) &&
		     caps->setObject("VTSupportedProfileArray", profileArr);
	}
	if (ok && includeRatings) {
		OSNumber *qual = OSNumber::withNumber((uint64_t)garnetmetal::kGvaEncodeQualityRating, 32);
		OSNumber *rating = OSNumber::withNumber((uint64_t)garnetmetal::kGvaEncodeVtRating, 32);
		ok = qual && rating &&
		     caps->setObject("VTQualityRating", qual) &&
		     caps->setObject("VTRating", rating);
		if (qual) qual->release();
		if (rating) rating->release();
	}
	if (perProfile) perProfile->release();
	if (profileArr) profileArr->release();
	if (!ok) {
		if (caps) caps->release();
		return nullptr;
	}
	return caps;
}

OSDictionary *build_h264_enc_caps_dict() {
	OSDictionary *caps = OSDictionary::withCapacity(2);
	OSNumber *qual = OSNumber::withNumber((uint64_t)garnetmetal::kGvaEncodeQualityRating, 32);
	OSNumber *rating = OSNumber::withNumber((uint64_t)garnetmetal::kGvaEncodeVtRating, 32);
	const bool ok = caps && qual && rating &&
	                caps->setObject("VTQualityRating", qual) &&
	                caps->setObject("VTRating", rating);
	if (qual) qual->release();
	if (rating) rating->release();
	if (!ok) {
		if (caps) caps->release();
		return nullptr;
	}
	return caps;
}

bool publish_accel_properties(GarnetDriver *owner, IOService *accel) {
	if (!owner || !accel) return false;
	IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, owner->getProvider());
	const uint16_t devId = pci ? pci->configRead16(kIOPCIConfigDeviceID) : 0u;
	const uint8_t pciRev = pci ? pci->configRead8(kIOPCIConfigRevisionID) : 0xFFu;
	char modelName[64];
	snprintf(modelName, sizeof(modelName), "AMD Radeon %s",
	         amdgpu::asic_pci_name_rev(amdgpu::asic_current(), devId, pciRev));
	OSData *model = OSData::withBytes(modelName, static_cast<unsigned int>(strlen(modelName) + 1));
	const rdna4disp::OpsShape shape = rdna4disp::ops_shape(rdna4disp_latched_on());
	OSNumber *abi = OSNumber::withNumber((uint64_t)shape.abi, 32);
	OSNumber *va = OSNumber::withNumber((uint64_t)garnetmetal::kTaskVaSize, 64);
	amdgpu::BringupContext *ctx = owner->bringupContext();
	OSNumber *vram = OSNumber::withNumber(ctx ? ctx->gmc.real_vram_size : 0ull, 64);
	OSNumber *ready = OSNumber::withNumber((uint64_t)garnetmetal::ready_at_publish(__atomic_load_n(&gReadyNo, __ATOMIC_ACQUIRE) != 0u, amdgpu::n1c_hung()), 32);
	const uint64_t visible = ctx ? ctx->gmc.vram_alloc.size() : 0ull;
	const uint64_t high = ctx && ctx->gmc.vram_alloc_hi.is_inited() ? ctx->gmc.vram_alloc_hi.size() : 0ull;
	const uint64_t pool = visible + high;
	const uint64_t largest = visible > high ? visible : high;
	const uint64_t appBudget = rdna4native::g2::app_budget_ceiling(pool, 0ull);
	const char *memoryKeys[] = {"version", "physical", "pool", "visible", "applicationBudget", "maxBuffer", "compositeMaxBuffer"};
	const uint64_t memoryValues[] = {1ull, ctx ? ctx->gmc.real_vram_size : 0ull, pool, visible,
	    appBudget, garnetmetal::max_buffer_bytes(largest),
	    garnetmetal::composite_max_buffer_bytes(largest, appBudget)};
	OSDictionary *memory = OSDictionary::withCapacity(7);
	bool memoryOk = memory != nullptr;
	for (uint32_t i = 0; memoryOk && i < 7; i++) {
		OSNumber *number = OSNumber::withNumber(memoryValues[i], 64);
		memoryOk = number && memory->setObject(memoryKeys[i], number);
		if (number) number->release();
	}
	bool ok = model && abi && va && vram && ready && memoryOk &&
	          accel->setProperty("Garnet,MemoryCaps", memory) &&
	          accel->setProperty("model", model) &&
	          accel->setProperty("Garnet,MetalABI", abi) &&
	          accel->setProperty("Garnet,TaskVASize", va) &&
	          accel->setProperty("Garnet,VRAMBytes", vram) &&
	          accel->setProperty("Garnet,Ready", ready);
	if (model) model->release();
	if (abi) abi->release();
	if (va) va->release();
	if (vram) vram->release();
	if (ready) ready->release();
	if (memory) memory->release();
	if (ok && ctx) {
		uint32_t gvaArg = 1u;
		const bool gvaPresent = PE_parse_boot_argn("garnet-gva", &gvaArg, sizeof(gvaArg));
		const bool gvaEnabled = garnetmetal::gva_boot_enabled(gvaPresent, gvaArg);
		if (garnetmetal::gva_publish_enabled(gvaEnabled, amdgpu::vcn5::submit_mask(*ctx),
		                                     amdgpu::vcn5::vt_enabled(), amdgpu::n1c_hung())) {
			OSString *bundle = OSString::withCString("GarnetVADriver");
			OSNumber *rendId = OSNumber::withNumber((uint64_t)garnetmetal::kGvaRendererId, 32);
			OSNumber *rendSub = OSNumber::withNumber((uint64_t)garnetmetal::kGvaRendererSubId, 32);
			OSString *codec = OSString::withCString("AMDVCN2");
			OSString *hevcDec = OSString::withCString("1");
			OSDictionary *hevcDecCaps = build_hevc_caps_dict(
			    garnetmetal::kGvaHevcDecodeProfiles, 3u, "VTMaxDecodeLevel",
			    garnetmetal::kGvaHevcMaxDecodeLevel, false);
			OSString *hevcEnc = OSString::withCString("1");
			OSDictionary *hevcEncCaps = build_hevc_caps_dict(
			    garnetmetal::kGvaHevcEncodeProfiles, 2u, "VTMaxEncodeLevel",
			    garnetmetal::kGvaHevcMaxEncodeLevel, true);
			OSDictionary *h264EncCaps = build_h264_enc_caps_dict();
			if (bundle && rendId && rendSub && codec && hevcDec && hevcDecCaps &&
			    hevcEnc && hevcEncCaps && h264EncCaps &&
			    accel->setProperty("IODVDBundleName", bundle) &&
			    accel->setProperty("IOVARendererID", rendId) &&
			    accel->setProperty("IOVARendererSubID", rendSub) &&
			    accel->setProperty("IOGVACodec", codec) &&
			    accel->setProperty("IOGVAHEVCDecode", hevcDec) &&
			    accel->setProperty("IOGVAHEVCDecodeCapabilities", hevcDecCaps) &&
			    accel->setProperty("IOGVAHEVCEncode", hevcEnc) &&
			    accel->setProperty("IOGVAHEVCEncodeCapabilities", hevcEncCaps) &&
			    accel->setProperty("IOGVAH264EncodeCapabilities", h264EncCaps)) {
				MNLOG("pre_register: published AppleGVA keys");
			} else {
				MNLOG("pre_register: AppleGVA property publish failed");
			}
			if (bundle) bundle->release();
			if (rendId) rendId->release();
			if (rendSub) rendSub->release();
			if (codec) codec->release();
			if (hevcDec) hevcDec->release();
			if (hevcDecCaps) hevcDecCaps->release();
			if (hevcEnc) hevcEnc->release();
			if (hevcEncCaps) hevcEncCaps->release();
			if (h264EncCaps) h264EncCaps->release();
		}
	}
	return ok;
}

void *op_device_open(void *accel, void *provider) {
	if (!provider || !accel || gDev || !garnet_boot_linking()) return nullptr;
	if (provider != garnet_driver_pci()) return nullptr;
	ensure_lock();
	if (!gLock) return nullptr;
	const mach_vm_address_t mask = garnetmetal::kStampPhysMask;
	IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
		kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone, garnetmetal::kStampBytes, mask);
	if (!md) { MNLOG("device_open: stamp page allocation failed"); return nullptr; }
	if (md->prepare() != kIOReturnSuccess) { md->release(); return nullptr; }
	IOByteCount seg = 0;
	const addr64_t phys = md->getPhysicalSegment(0, &seg, kIOMemoryMapperNone);
	void *cpu = md->getBytesNoCopy();
	if (!cpu || !garnetmetal::stamp_page_ok(phys, seg, md->getLength())) {
		MNLOG("device_open: stamp page unusable (phys %#llx seg %llu len %llu)", (unsigned long long)phys, (unsigned long long)seg, (unsigned long long)md->getLength());
		md->complete(); md->release(); return nullptr;
	}
	bzero(cpu, garnetmetal::kStampBytes);
	IOLockLock(gLock);
	if (__atomic_load_n(&gDev, __ATOMIC_ACQUIRE) != nullptr || !garnet_boot_linking()) {
		IOLockUnlock(gLock);
		md->complete(); md->release();
		return nullptr;
	}
	Dev *d = &gStaticDev;
	d->md = md; d->va = (volatile uint32_t *)cpu; d->accel = accel;
	__atomic_store_n(&d->magic, kDevMagic, __ATOMIC_RELEASE);
	__atomic_store_n(&gDev, d, __ATOMIC_RELEASE);
	IOLockUnlock(gLock);
	MNLOG("device_open: stamp page phys %#llx kva %p", (unsigned long long)phys, cpu);
	return d;
}

void op_device_close(void *ctx) {
	Dev *d = (Dev *)ctx;
	if (!d || d != __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) || d->magic != kDevMagic) return;
	ensure_lock();
	IOService *acc = nullptr;
	IOBufferMemoryDescriptor *md = nullptr;
	if (gLock) {
		IOLockLock(gLock);
		if (d != __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) || d->magic != kDevMagic) {
			IOLockUnlock(gLock);
			return;
		}
		__atomic_store_n(&gDev, static_cast<Dev *>(nullptr), __ATOMIC_RELEASE);
		__atomic_store_n(&gLinked, 0u, __ATOMIC_RELEASE);
		__atomic_store_n(&d->magic, 0u, __ATOMIC_RELEASE);
		__atomic_store_n(&d->accel, static_cast<void *>(nullptr), __ATOMIC_RELEASE);
		__atomic_store_n(&d->va, static_cast<volatile uint32_t *>(nullptr), __ATOMIC_RELEASE);
		md = d->md; d->md = nullptr;
		acc = gAccel; gAccel = nullptr;
		IOLockUnlock(gLock);
	} else {
		__atomic_store_n(&gDev, static_cast<Dev *>(nullptr), __ATOMIC_RELEASE);
		__atomic_store_n(&gLinked, 0u, __ATOMIC_RELEASE);
		__atomic_store_n(&d->magic, 0u, __ATOMIC_RELEASE);
		__atomic_store_n(&d->accel, static_cast<void *>(nullptr), __ATOMIC_RELEASE);
		__atomic_store_n(&d->va, static_cast<volatile uint32_t *>(nullptr), __ATOMIC_RELEASE);
		md = d->md; d->md = nullptr;
	}
	rdna4disp_on_unlink();
	if (acc) acc->release();
	if (md) { md->complete(); md->release(); }
	MNLOG("device_close");
}

int op_populate_config(uint8_t *cfg, uint32_t bytes) {
	const int rc = garnetmetal::config_populate(cfg, bytes, (uint64_t)(uintptr_t)kAccelName);
	if (rc != 0) { MNLOG("populate_config: REFUSED rc %d (a limit the family default left at zero would cap every IOSurface for the boot)", rc); return rc; }
	MNLOG("populate_config: ok; IOSurface limits +0x30 %llu +0x32 %llu +0x4c %llu +0x50 %llu +0x54 %llu, +0x47 (type-4 pipe) %u",
	      (unsigned long long)garnetmetal::ld_le(cfg + garnetmetal::kOffLim30, 2), (unsigned long long)garnetmetal::ld_le(cfg + garnetmetal::kOffLim32, 2),
	      (unsigned long long)garnetmetal::ld_le(cfg + garnetmetal::kOffLim4c, 4), (unsigned long long)garnetmetal::ld_le(cfg + garnetmetal::kOffLim50, 4),
	      (unsigned long long)garnetmetal::ld_le(cfg + garnetmetal::kOffLim54, 4), (unsigned)cfg[garnetmetal::kOffPipeUC]);
	for (uint32_t o = 0; o < garnetmetal::kCfgBytes; o += 0x30)
		MNLOG("populate_config: cfg[%#x..] %016llx %016llx %016llx %016llx %016llx %016llx", o,
		      (unsigned long long)garnetmetal::ld_le(cfg + o, 8), (unsigned long long)garnetmetal::ld_le(cfg + o + 8, 8), (unsigned long long)garnetmetal::ld_le(cfg + o + 16, 8),
		      (unsigned long long)garnetmetal::ld_le(cfg + o + 24, 8), (unsigned long long)garnetmetal::ld_le(cfg + o + 32, 8), (unsigned long long)garnetmetal::ld_le(cfg + o + 40, 8));
	return rc;
}

void *op_stamp_memory(void *ctx, uint32_t *n) {
	Dev *d = (Dev *)ctx;
	if (n) *n = 0;
	if (!d || !gLock) return nullptr;
	IOLockLock(gLock);
	void *md = (d == __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) && d->magic == kDevMagic) ? (void *)d->md : nullptr;
	IOLockUnlock(gLock);
	return md;
}

volatile uint32_t *op_stamp_va(void *ctx) {
	Dev *d = (Dev *)ctx;
	if (!d || !gLock) return nullptr;
	IOLockLock(gLock);
	volatile uint32_t *va = (d == __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) && d->magic == kDevMagic) ? d->va : nullptr;
	IOLockUnlock(gLock);
	return va;
}

int op_task_window(void *ctx, uint32_t kind, uint64_t *size, uint64_t *reserve) {
	(void)ctx;
	return garnetmetal::task_window(kind, size, reserve);
}

uint32_t op_factory_mask(void *ctx) {
	(void)ctx;
	return garnetmetal_factory_mask_now();
}

int op_mm_hook(void *ctx, uint32_t op, void *obj) {
	(void)ctx; (void)op; (void)obj;
	return (int)kIOReturnUnsupported;
}

void op_trace(uint32_t event, uint64_t a, uint64_t b) {
	MNLOG("aux trace: event %u a %#llx b %#llx", event, (unsigned long long)a, (unsigned long long)b);
	rdna4disp_on_trace(event, a, b);
	if (event == GARNET_TR_STARTED) garnet_boot_on_accel_started(a != 0ull);
}

static garnetmetal::VhookCounts gVhCounts;
int op_vhook(void *ctx, uint32_t cls, uint32_t slot, void *self, const uint64_t *args, uint32_t nargs, uint64_t *ret) {
	(void)ctx;
	const uint32_t n = garnetmetal::vhook_count(gVhCounts, cls, slot);
	uint32_t mask = 0;
	if (cls == GARNET_VC_VIDMEMORY || cls == GARNET_VC_RESOURCE) mask = op_factory_mask(nullptr);
	int h = 0;
	if (cls == GARNET_VC_RESOURCE && slot == 62u) h = rdna4disp_res62(self, args, nargs, ret);
	if (!h) h = garnetmetal::vhook_handle(mask, cls, slot, args, nargs, ret, garnetmetal::kKernelMin);
	const uint32_t k = garnetmetal::vhook_log_kind(n);
	if (k == garnetmetal::kVhLogFull) MNLOG("vhook: cls %u slot %u nargs %u call %u: %s", cls, slot, nargs, n, h ? "handled" : "not handled (default)");
	else if (k == garnetmetal::kVhLogCount) MNLOG("vhook: cls %u slot %u nargs %u: %u calls so far (last %s)", cls, slot, nargs, n, h ? "handled" : "default");
	return h;
}

// Lock order: gLock is dropped BEFORE create (create takes the client lock; hung_latched takes gLock under it).
int32_t op_native_open(void *ctx, void *accel, void *task, void *securityID, uint32_t type, void **handler) {
	if (!handler) return (int32_t)kIOReturnBadArgument;
	Dev *d = (Dev *)ctx;
	bool live = false;
	bool isAccel = false;
	GarnetDriver *owner = nullptr;
	bool linkLive = false;
	if (gLock) {
		IOLockLock(gLock);
		live = d != nullptr && d == __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) && d->magic == kDevMagic;
		isAccel = live && accel != nullptr && accel == d->accel;
		linkLive = __atomic_load_n(&gLinked, __ATOMIC_ACQUIRE) != 0u;
		owner = gOwner;
		if (owner) owner->retain();
		IOLockUnlock(gLock);
	}
	const uint32_t v = garnetmetal::native_open_verdict(type == GARNET_METAL_UC_GARNETN, live, isAccel, linkLive && owner != nullptr);
	if (v != garnetmetal::kOk) {
		if (owner) owner->release();
		return (int32_t)v;
	}
	IOUserClient *uc = nullptr;
	IOReturn rc = IOAccelGarnetNativeClient::create(owner, static_cast<IOService *>(accel), rdna4native::policy::kRouteAccelerator, (task_t)task, securityID, type, nullptr, &uc);
	if (rc == kIOReturnSuccess) {
		if (uc) *handler = uc;
		else rc = kIOReturnInternalError;
	}
	owner->release();
	return (int32_t)rc;
}

int op_disp_hook(void *ctx, uint32_t cls, uint32_t slot, void *self, const uint64_t *args, uint32_t nargs, uint64_t *ret) {
	return rdna4disp_hook(ctx, cls, slot, self, args, nargs, ret);
}

int32_t op_get_telemetry(void *ctx, int32_t *temp_c, uint32_t *fan_rpm, uint32_t *valid_mask) {
	if (!temp_c || !fan_rpm || !valid_mask) return (int32_t)kIOReturnBadArgument;
	*temp_c = 0; *fan_rpm = 0u; *valid_mask = 0u;
	Dev *d = (Dev *)ctx;
	if (!d || !gLock) return (int32_t)kIOReturnNotReady;
	if (!IOLockTryLock(gLock)) return (int32_t)kIOReturnBusy;
	const bool live = d == __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) && d->magic == kDevMagic &&
	                  __atomic_load_n(&gLinked, __ATOMIC_ACQUIRE) != 0u;
	GarnetDriver *owner = live ? gOwner : nullptr;
	if (owner) owner->retain();
	IOLockUnlock(gLock);
	if (!owner) return (int32_t)kIOReturnNotReady;
	const int32_t rc = owner->readThermalTelemetry(temp_c, fan_rpm, valid_mask);
	owner->release();
	return rc;
}

int32_t op_get_telemetry_v2(void *ctx, struct GarnetTelemetryV2 *out) {
	if (!out) return (int32_t)kIOReturnBadArgument;
	Dev *d = (Dev *)ctx;
	if (!d || d != __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&d->magic, __ATOMIC_ACQUIRE) != kDevMagic ||
	    __atomic_load_n(&gLinked, __ATOMIC_ACQUIRE) == 0u) {
		*out = GarnetTelemetryV2 {};
		return (int32_t)kIOReturnNotReady;
	}
	return amdgpu::telemetry_v2_read(out);
}

int32_t op_get_client_gpu_time(void *ctx, void *token, uint64_t *last_submitted_abs_time, uint64_t *accumulated_gpu_time_ns) {
	(void)ctx;
	if (!token || !last_submitted_abs_time || !accumulated_gpu_time_ns) return (int32_t)kIOReturnBadArgument;
	auto *uc = static_cast<IOAccelGarnetNativeClient *>(token);
	uc->readGpuTime(last_submitted_abs_time, accumulated_gpu_time_ns);
	return (int32_t)kIOReturnSuccess;
}

int32_t op_submitter_open(void *ctx, void *accel, void *task, void *securityID, uint32_t type, void *userClient, void **tokenOut) {
	if (!userClient || !tokenOut) return (int32_t)kIOReturnBadArgument;
	*tokenOut = nullptr;
	Dev *d = (Dev *)ctx;
	bool live = false;
	bool isAccel = false;
	GarnetDriver *owner = nullptr;
	bool linkLive = false;
	if (gLock) {
		IOLockLock(gLock);
		live = d != nullptr && d == __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) && d->magic == kDevMagic;
		isAccel = live && accel != nullptr && accel == d->accel;
		linkLive = __atomic_load_n(&gLinked, __ATOMIC_ACQUIRE) != 0u;
		owner = gOwner;
		if (owner) owner->retain();
		IOLockUnlock(gLock);
	}
	const uint32_t v = garnetmetal::native_open_verdict(type == GARNET_METAL_UC_GARNETN, live, isAccel, linkLive && owner != nullptr);
	if (v != garnetmetal::kOk) {
		if (owner) owner->release();
		return (int32_t)v;
	}
	IOAccelGarnetNativeClient *uc = nullptr;
	const IOReturn rc = IOAccelGarnetNativeClient::createDelegated(
	    owner, static_cast<IOService *>(accel), (task_t)task, securityID, type,
	    static_cast<IOUserClient *>(userClient), &uc);
	if (rc == kIOReturnSuccess) {
		if (uc) *tokenOut = uc;
		else { owner->release(); return (int32_t)kIOReturnInternalError; }
	}
	owner->release();
	return (int32_t)rc;
}

void op_submitter_close(void *ctx, void *token, uint32_t flags) {
	(void)ctx;
	if (!token) return;
	auto *uc = static_cast<IOAccelGarnetNativeClient *>(token);
	uc->closeDelegated((flags & GARNET_SUBMITTER_CLOSE_RELEASE) != 0u ? "submitter-free" : "submitter-close");
	if ((flags & GARNET_SUBMITTER_CLOSE_RELEASE) != 0u) {
		uc->release();
	}
}

int32_t op_submitter_external_method(void *ctx, void *token, uint32_t selector, void *args, void *dispatch, void *target, void *reference) {
	(void)ctx;
	if (!token || !args) return (int32_t)kIOReturnBadArgument;
	auto *uc = static_cast<IOAccelGarnetNativeClient *>(token);
	return (int32_t)uc->externalMethod(selector,
	                                   static_cast<IOExternalMethodArguments *>(args),
	                                   static_cast<IOExternalMethodDispatch *>(dispatch),
	                                   static_cast<OSObject *>(target),
	                                   reference);
}

int32_t op_submitter_client_memory(void *ctx, void *token, uint32_t type, uint32_t *options, void **memoryOut) {
	(void)ctx;
	if (!token || !memoryOut) return (int32_t)kIOReturnBadArgument;
	auto *uc = static_cast<IOAccelGarnetNativeClient *>(token);
	IOOptionBits opts = options ? static_cast<IOOptionBits>(*options) : 0u;
	IOMemoryDescriptor *md = nullptr;
	const IOReturn rc = uc->clientMemoryForType(type, options ? &opts : nullptr, &md);
	if (options) *options = static_cast<uint32_t>(opts);
	*memoryOut = md;
	return (int32_t)rc;
}

// Called by GarnetAccelerator::start after IOGraphicsAccelerator2::start and BEFORE registerService().
// Non-zero causes the aux kext to unwind family start and never register the accelerator.
int32_t op_pre_register(void *ctx, void *accelPtr) {
	Dev *d = (Dev *)ctx;
	ensure_lock();
	GarnetDriver *owner = nullptr;
	bool live = false;
	if (gLock) {
		IOLockLock(gLock);
		live = d != nullptr && d == __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) && d->magic == kDevMagic &&
		       accelPtr != nullptr && accelPtr == d->accel;
		owner = live ? gOwner : nullptr;
		if (owner) owner->retain();
		IOLockUnlock(gLock);
	}
	if (!live || !garnet_boot_linking()) {
		if (owner) owner->release();
		if (!garnet_boot_linking()) garnet_boot_note_pre_register(garnetboot::Reason::HoldTimeout, 0, 0);
		return (int32_t)kIOReturnNotReady;
	}
	if (!owner) return (int32_t)kIOReturnNotReady;

	IOService *accel = static_cast<IOService *>(accelPtr);
	if (!publish_accel_properties(owner, accel)) {
		owner->release();
		return (int32_t)kIOReturnNoMemory;
	}

	// Retain gAccel before birth_arm so set_accel_* property writes work during adopt/arm.
	accel->retain();
	IOLockLock(gLock);
	IOService *prev = gAccel;
	gAccel = accel;
	IOLockUnlock(gLock);
	if (prev) prev->release();

	if (garnetboot::display_boot_enabled(rdna4disp_latched_on(), owner->hasConsoleFramebuffer())) {
		const uint64_t tArm = now_ns();
		uint64_t birthOut[13] = { 0 };
		uint32_t failStep = 0;
		uint32_t pipes = 0;
		const uint32_t st = rdna4disp_birth_arm(accel, birthOut, &failStep, &pipes);
		const uint64_t curNs = now_ns();
		const uint64_t msArm = curNs >= tArm ? (curNs - tArm) / 1000000ull : 0ull;
		if (st != rdna4disp::kOk || !garnet_boot_linking()) {
			const garnetboot::Reason why = !garnet_boot_linking() ? garnetboot::Reason::HoldTimeout
			                             : (failStep == 1u ? garnetboot::Reason::Adopt : garnetboot::Reason::Arm);
			garnet_boot_note_pre_register(why, msArm, pipes);
			IOLockLock(gLock);
			IOService *drop = gAccel;
			gAccel = nullptr;
			IOLockUnlock(gLock);
			rdna4disp_on_unlink();
			if (drop) drop->release();
			owner->release();
			MNLOG("pre_register: birth-arm refused (status %u, failStep %u, linking %d)",
			      (unsigned)st, (unsigned)failStep, (int)garnet_boot_linking());
			return (int32_t)kIOReturnNotReady;
		}
		accel->setProperty("Garnet,DisplayActive", kOSBooleanTrue);
		__atomic_store_n(&gLinked, 1u, __ATOMIC_RELEASE);
		__atomic_store_n(&gEverLinked, 1u, __ATOMIC_RELEASE);
		garnet_boot_note_pre_register(garnetboot::Reason::None, msArm, pipes);
	} else {
		if (!garnet_boot_linking()) {
			garnet_boot_note_pre_register(garnetboot::Reason::HoldTimeout, 0, 0);
			IOLockLock(gLock);
			IOService *drop = gAccel;
			gAccel = nullptr;
			IOLockUnlock(gLock);
			if (drop) drop->release();
			owner->release();
			return (int32_t)kIOReturnNotReady;
		}
		accel->setProperty("Garnet,DisplayActive", kOSBooleanFalse);
		__atomic_store_n(&gLinked, 1u, __ATOMIC_RELEASE);
		__atomic_store_n(&gEverLinked, 1u, __ATOMIC_RELEASE);
		garnet_boot_note_pre_register(garnetboot::Reason::None, 0, 0);
	}

	owner->release();
	return (int32_t)kIOReturnSuccess;
}

// ABI 6 tables: pci_device is NULL (direct IOPCIDevice provider); pre_register, get_telemetry, telemetry v2, and submitter hooks are populated in both.
const GarnetMetalOps gOps = {
	GARNET_METAL_OPS_MAGIC, GARNET_METAL_ABI, (uint32_t)sizeof(GarnetMetalOps), GARNET_KEXT_BUILD, garnetmetal::kOpsFlags, 0u,
	op_device_open, op_device_close, op_populate_config, op_stamp_memory, op_stamp_va, op_task_window,
	op_factory_mask, op_mm_hook, op_trace,
	op_vhook, garnetmetal::kOpsCaps, 0,
	GARNET_DISP_F_ON, 0u, op_disp_hook, nullptr,
	op_native_open,
	op_pre_register,
	op_get_telemetry,
	op_get_telemetry_v2,
	op_get_client_gpu_time,
	op_submitter_open,
	op_submitter_close,
	op_submitter_external_method,
	op_submitter_client_memory,
};

const GarnetMetalOps gOpsOff = {
	GARNET_METAL_OPS_MAGIC, GARNET_METAL_ABI, (uint32_t)sizeof(GarnetMetalOps), GARNET_KEXT_BUILD, garnetmetal::kOpsFlags, 0u,
	op_device_open, op_device_close, op_populate_config, op_stamp_memory, op_stamp_va, op_task_window,
	op_factory_mask, op_mm_hook, op_trace,
	op_vhook, garnetmetal::kOpsCaps, 0,
	0u, 0u, nullptr, nullptr,
	op_native_open,
	op_pre_register,
	op_get_telemetry,
	op_get_telemetry_v2,
	op_get_client_gpu_time,
	op_submitter_open,
	op_submitter_close,
	op_submitter_external_method,
	op_submitter_client_memory,
};

} // namespace

namespace garnet_accel_link {

const GarnetMetalOps *ops() {
	return rdna4disp::ops_shape(rdna4disp_latched_on()).dispFlags != 0u ? &gOps : &gOpsOff;
}

IOReturn offer(GarnetDriver *d) {
	IOService *pci = garnet_driver_pci();
	if (!d || !pci) return kIOReturnNotReady;
	ensure_lock();
	if (!gLock) return kIOReturnNoMemory;
	IOLockLock(gLock);
	gOwner = d;
	IOLockUnlock(gLock);
	pci->setProperty(GARNET_METAL_LINK_PROPERTY, kOSBooleanTrue);
	pci->registerService(kIOServiceAsynchronous);
	return kIOReturnSuccess;
}

void rematch(GarnetDriver *d) {
	(void)d;
	IOService *pci = garnet_driver_pci();
	if (pci) pci->registerService(kIOServiceAsynchronous);
}

void withdraw_offer(GarnetDriver *d) {
	(void)d;
	IOService *pci = garnet_driver_pci();
	if (pci) pci->removeProperty(GARNET_METAL_LINK_PROPERTY);
}

IOService *accelerator() {
	if (!gLock) return nullptr;
	IOLockLock(gLock);
	Dev *d = __atomic_load_n(&gDev, __ATOMIC_ACQUIRE);
	IOService *acc = (d && d->magic == kDevMagic) ? static_cast<IOService *>(d->accel) : nullptr;
	IOLockUnlock(gLock);
	return acc;
}

void hung_latched() {
	__atomic_store_n(&gReadyNo, garnetmetal::ready_sticky_after(__atomic_load_n(&gReadyNo, __ATOMIC_ACQUIRE) != 0u, true) ? 1u : 0u, __ATOMIC_RELEASE);
	rdna4disp_on_hung();
	if (!gLock) { MNLOG("HUNG latched: Garnet,Ready = 0 (no accelerator linked)"); return; }
	IOLockLock(gLock);
	IOService *acc = gAccel;
	if (acc) acc->retain();
	IOLockUnlock(gLock);
	if (acc) {
		acc->setProperty("Garnet,Ready", (unsigned long long)garnetmetal::kReadyNo, 32);
		acc->release();
	}
	MNLOG("HUNG latched: Garnet,Ready = 0 (%s)", acc ? "written on GarnetAccelerator" : "no accelerator linked");
}

bool set_accel_data(const char *key, const void *bytes, uint32_t len) {
	if (!key || !bytes || !len || !gLock) return false;
	OSData *d = OSData::withBytes(bytes, len);
	if (!d) return false;
	IOLockLock(gLock);
	IOService *acc = gAccel;
	if (acc) acc->retain();
	IOLockUnlock(gLock);
	const bool ok = acc && acc->setProperty(key, d);
	if (acc) acc->release();
	d->release();
	return ok;
}

bool set_accel_number(const char *key, uint64_t v) {
	if (!key || !gLock) return false;
	IOLockLock(gLock);
	IOService *acc = gAccel;
	if (acc) acc->retain();
	IOLockUnlock(gLock);
	const bool ok = acc && acc->setProperty(key, v, 32);
	if (acc) acc->release();
	return ok;
}

bool ready() {
	return __atomic_load_n(&gLinked, __ATOMIC_ACQUIRE) != 0u && __atomic_load_n(&gReadyNo, __ATOMIC_ACQUIRE) == 0u;
}

bool ever_linked() {
	return __atomic_load_n(&gEverLinked, __ATOMIC_ACQUIRE) != 0u;
}

void shutdown(GarnetDriver *d) {
	withdraw_offer(d);
	IOService *acc = nullptr;
	if (gLock) {
		IOLockLock(gLock);
		gOwner = nullptr;
		acc = gAccel;
		gAccel = nullptr;
		__atomic_store_n(&gLinked, 0u, __ATOMIC_RELEASE);
		IOLockUnlock(gLock);
	} else {
		__atomic_store_n(&gLinked, 0u, __ATOMIC_RELEASE);
	}
	// Disarm gate byte first while acc is still retained, then terminate and release.
	rdna4disp_on_unlink();
	if (acc) {
		acc->terminate();
		acc->release();
		MNLOG("accelerator terminated at kext stop");
	}
}

} // namespace garnet_accel_link
