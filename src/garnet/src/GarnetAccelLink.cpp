// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetAccelLink.cpp: GarnetMetalOps ABI 6 table (216 bytes) connecting
// Garnet.kext to GarnetAccel.kext (IOAccelerator2), birth-arming pre_register,
// default-ON structured AppleGVA IORegistry publishing (v0.2.1 contract),
// ABI 5/6 telemetry hooks, and IOAccelSubmitter2 delegation.

#include "GarnetAccelLink.hpp"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "GarnetBootSequencer.hpp"
#include "GarnetDriver.hpp"
#include "GarnetNativeABI.h"
#include "GarnetNativeClient.hpp"
#include "garnet_version.h"
#include "amd/amdgpu_asic.h"
#include "amd/amdgpu_log.h"
#include "amd/garnet_submit_internal.hpp"
#include "amd/garnet_telemetry.hpp"
#include "amd/garnet_vcn_device.h"
#include "amd/native_disp.h"
#include "amd/native_metal_pure.h"
#include "amd/native_open_policy_pure.h"
#include "amd/native_s1c.h"

static_assert(GARNET_METAL_UC_GARNETN == RDNA4N_UC_TYPE,
              "GarnetMetalOps.h and GarnetNativeABI.h 'GRNT' user-client type must match");

namespace {

struct AccelDeviceCtx {
    IOService                *accel    { nullptr };
    IOService                *provider { nullptr };
    IOBufferMemoryDescriptor *stampMd  { nullptr };
    volatile uint32_t        *stampVa  { nullptr };
};

IOLock          *gLinkLock   { nullptr };
IOService       *gAccel      { nullptr };
AccelDeviceCtx  *gDevCtx     { nullptr };
volatile uint32_t gReady     { 0u };
volatile uint32_t gReadyNo   { 0u };
volatile uint32_t gEverLinked { 0u };
garnetmetal::VhookCounts gVhookCounts {};

void ensure_link_lock() {
    if (__atomic_load_n(&gLinkLock, __ATOMIC_ACQUIRE)) return;
    IOLock *l = IOLockAlloc();
    if (l && !OSCompareAndSwapPtr(nullptr, l, &gLinkLock)) {
        IOLockFree(l);
    }
}

void publish_gva_properties(IOService *accel) {
    if (!accel) return;
    uint32_t arg = 1u;
    const bool present = PE_parse_boot_argn("garnet-gva", &arg, sizeof(arg));
    if (!garnetmetal::gva_boot_enabled(present, arg)) return;

    auto &ctx = garnet_bringup_ctx();
    if (amdgpu::vcn5::submit_mask(ctx) == 0u || !amdgpu::vcn5::vt_enabled() || amdgpu::n1c_hung()) {
        return;
    }

    accel->setProperty("IODVDBundleName", "GarnetVADriver");
    accel->setProperty("IOVARendererID", static_cast<uint64_t>(0x01020000u), 32);
    accel->setProperty("IOVARendererSubID", static_cast<uint64_t>(3u), 32);
    accel->setProperty("IOGVACodec", "AMDVCN2");
    accel->setProperty("IOGVAHEVCDecode", "1");
    accel->setProperty("IOGVAHEVCEncode", "1");

    // IOGVAHEVCDecodeCapabilities: profiles [1, 2, 3], VTMaxDecodeLevel = 186 (Level 6.2).
    if (OSDictionary *decCap = OSDictionary::withCapacity(2)) {
        if (OSArray *profs = OSArray::withCapacity(3)) {
            for (uint32_t p = 1u; p <= 3u; ++p) {
                if (OSNumber *n = OSNumber::withNumber(p, 32)) {
                    profs->setObject(n);
                    n->release();
                }
            }
            decCap->setObject("VTSupportedProfileArray", profs);
            profs->release();
        }
        if (OSDictionary *perProf = OSDictionary::withCapacity(3)) {
            const char *pKeys[3] = { "1", "2", "3" };
            for (unsigned i = 0u; i < 3u; ++i) {
                if (OSDictionary *d = OSDictionary::withCapacity(1)) {
                    if (OSNumber *lvl = OSNumber::withNumber(186u, 32)) {
                        d->setObject("VTMaxDecodeLevel", lvl);
                        lvl->release();
                    }
                    perProf->setObject(pKeys[i], d);
                    d->release();
                }
            }
            decCap->setObject("VTPerProfileDetails", perProf);
            perProf->release();
        }
        accel->setProperty("IOGVAHEVCDecodeCapabilities", decCap);
        decCap->release();
    }

    // IOGVAHEVCEncodeCapabilities: profiles [1, 2], VTMaxEncodeLevel = 183 (Level 6.1), Q=50, R=350.
    if (OSDictionary *encCap = OSDictionary::withCapacity(4)) {
        if (OSArray *profs = OSArray::withCapacity(2)) {
            for (uint32_t p = 1u; p <= 2u; ++p) {
                if (OSNumber *n = OSNumber::withNumber(p, 32)) {
                    profs->setObject(n);
                    n->release();
                }
            }
            encCap->setObject("VTSupportedProfileArray", profs);
            profs->release();
        }
        if (OSNumber *lvl = OSNumber::withNumber(183u, 32)) {
            encCap->setObject("VTMaxEncodeLevel", lvl);
            lvl->release();
        }
        if (OSNumber *q = OSNumber::withNumber(50u, 32)) {
            encCap->setObject("VTQualityRating", q);
            q->release();
        }
        if (OSNumber *r = OSNumber::withNumber(350u, 32)) {
            encCap->setObject("VTRating", r);
            r->release();
        }
        accel->setProperty("IOGVAHEVCEncodeCapabilities", encCap);
        encCap->release();
    }

    // IOGVAH264EncodeCapabilities: Q=50, R=350.
    if (OSDictionary *h264Cap = OSDictionary::withCapacity(2)) {
        if (OSNumber *q = OSNumber::withNumber(50u, 32)) {
            h264Cap->setObject("VTQualityRating", q);
            q->release();
        }
        if (OSNumber *r = OSNumber::withNumber(350u, 32)) {
            h264Cap->setObject("VTRating", r);
            r->release();
        }
        accel->setProperty("IOGVAH264EncodeCapabilities", h264Cap);
        h264Cap->release();
    }
}

void *op_device_open(void *accel, void *provider) {
    ensure_link_lock();
    if (!accel || !gLinkLock || amdgpu::n1c_hung()) return nullptr;

    AccelDeviceCtx *c = static_cast<AccelDeviceCtx *>(IOMalloc(sizeof(AccelDeviceCtx)));
    if (!c) return nullptr;
    bzero(c, sizeof(*c));
    c->accel    = static_cast<IOService *>(accel);
    c->provider = static_cast<IOService *>(provider);

    c->stampMd = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared, PAGE_SIZE, PAGE_SIZE);
    if (!c->stampMd) {
        IOFree(c, sizeof(*c));
        return nullptr;
    }
    if (c->stampMd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        c->stampMd->release();
        IOFree(c, sizeof(*c));
        return nullptr;
    }
    IOByteCount segLen = 0;
    const addr64_t stampPhys = c->stampMd->getPhysicalSegment(0, &segLen, 0);
    if (!garnetmetal::stamp_page_ok(static_cast<uint64_t>(stampPhys),
                                    static_cast<uint64_t>(segLen),
                                    static_cast<uint64_t>(c->stampMd->getLength()))) {
        c->stampMd->complete(kIODirectionInOut);
        c->stampMd->release();
        IOFree(c, sizeof(*c));
        return nullptr;
    }
    c->stampVa = static_cast<volatile uint32_t *>(c->stampMd->getBytesNoCopy());
    if (c->stampVa) bzero(const_cast<uint32_t *>(c->stampVa), PAGE_SIZE);

    IOLockLock(gLinkLock);
    gAccel = c->accel;
    gDevCtx = c;
    __atomic_store_n(&gEverLinked, 1u, __ATOMIC_RELEASE);
    IOLockUnlock(gLinkLock);
    return c;
}

void op_device_close(void *ctx) {
    if (!ctx) return;
    ensure_link_lock();
    AccelDeviceCtx *c = static_cast<AccelDeviceCtx *>(ctx);
    if (gLinkLock) {
        IOLockLock(gLinkLock);
        if (gDevCtx == c) {
            gDevCtx = nullptr;
            gAccel = nullptr;
        }
        __atomic_store_n(&gReady, 0u, __ATOMIC_RELEASE);
        IOLockUnlock(gLinkLock);
    } else {
        if (gDevCtx == c) {
            gDevCtx = nullptr;
            gAccel = nullptr;
        }
        __atomic_store_n(&gReady, 0u, __ATOMIC_RELEASE);
    }

    if (c->stampMd) {
        c->stampMd->complete(kIODirectionInOut);
        c->stampMd->release();
        c->stampMd = nullptr;
    }
    c->stampVa = nullptr;
    IOFree(c, sizeof(*c));
}

int op_populate_config(uint8_t *cfg, uint32_t bytes) {
    if (!cfg || bytes < 0x90u) return -1;
    const amdgpu::AsicInfo *asic = amdgpu::asic_current();
    const char *name = (asic && asic->family) ? asic->family : "AMD Radeon RX 9000 Series";
    return garnetmetal::config_populate(cfg, bytes, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(name)));
}

void *op_stamp_memory(void *ctx, uint32_t *n) {
    if (n) *n = 0u;
    AccelDeviceCtx *c = static_cast<AccelDeviceCtx *>(ctx);
    return c ? c->stampMd : nullptr;
}

volatile uint32_t *op_stamp_va(void *ctx) {
    AccelDeviceCtx *c = static_cast<AccelDeviceCtx *>(ctx);
    return c ? c->stampVa : nullptr;
}

int op_task_window(void *, uint32_t kind, uint64_t *size, uint64_t *reserve) {
    return garnetmetal::task_window(kind, size, reserve);
}

uint32_t op_factory_mask(void *) {
    uint32_t val = 0u;
    const bool present = PE_parse_boot_argn("garnet-metal-fact", &val, sizeof(val));
    return garnetmetal::factory_mask(present, val);
}

int op_mm_hook(void *, uint32_t, void *) {
    return kIOReturnUnsupported;
}

void op_trace(uint32_t event, uint64_t a, uint64_t b) {
    if (event == GARNET_TR_STARTED) {
        garnet_boot_on_accel_started(a != 0ull);
    }
    (void)b;
}

int op_vhook(void *ctx, uint32_t cls, uint32_t slot, void *, const uint64_t *args,
             uint32_t nargs, uint64_t *ret) {
    const uint32_t mask = op_factory_mask(ctx);
    const int handled = garnetmetal::vhook_handle(mask, cls, slot, args, nargs, ret,
                                                  garnetmetal::kKernelMin);
    ensure_link_lock();
    uint32_t count = 0u;
    if (gLinkLock) {
        IOLockLock(gLinkLock);
        count = garnetmetal::vhook_count(gVhookCounts, cls, slot);
        IOLockUnlock(gLinkLock);
    }
    const uint32_t lk = garnetmetal::vhook_log_kind(count);
    if (lk == garnetmetal::kVhLogFull) {
        AMDGPU_LOG("metal", "vhook cls=%u slot=%u nargs=%u handled=%d count=%u",
                   cls, slot, nargs, handled, count);
    } else if (lk == garnetmetal::kVhLogCount) {
        AMDGPU_LOG("metal", "vhook cls=%u slot=%u count=%u", cls, slot, count);
    }
    return handled;
}

int op_disp_hook(void *, uint32_t, uint32_t, void *, const uint64_t *, uint32_t, uint64_t *) {
    return 0;
}

int32_t op_native_open(void *, void *accel, void *task, void *securityId, uint32_t type, void **handler) {
    if (!handler || !accel || type != GARNET_METAL_UC_GARNETN) return kIOReturnBadArgument;
    IOAccelGarnetNativeClient *nc = IOAccelGarnetNativeClient::create(
        static_cast<IOService *>(accel),
        static_cast<task_t>(task),
        securityId,
        type,
        rdna4native::policy::kRouteAccelerator);
    if (!nc) return kIOReturnNotPrivileged;
    *handler = nc;
    return kIOReturnSuccess;
}

int32_t op_pre_register(void *, void *accelVoid) {
    IOService *accel = static_cast<IOService *>(accelVoid);
    if (!accel || amdgpu::n1c_hung()) return kIOReturnAborted;
    if (!garnet_boot_linking()) return kIOReturnNotReady;

    const amdgpu::AsicInfo *asic = amdgpu::asic_current();
    const amdgpu::BringupContext &bctxModel = garnet_bringup_ctx();
    const uint16_t pciDev = bctxModel.dev ? bctxModel.dev->pciDeviceId : 0u;
    const uint8_t pciRev  = bctxModel.dev ? bctxModel.dev->pciRevId : 0u;
    const char *cardName = asic ? amdgpu::asic_pci_name_rev(asic, pciDev, pciRev) : nullptr;
    char modelBuf[64] {};
    if (cardName && strncmp(cardName, "AMD", 3) != 0) {
        snprintf(modelBuf, sizeof(modelBuf), "AMD Radeon %s", cardName);
    } else {
        strlcpy(modelBuf, cardName ? cardName : "AMD Radeon RX 9000 Series", sizeof(modelBuf));
    }
    if (OSData *modelData = OSData::withBytes(modelBuf, static_cast<unsigned int>(strlen(modelBuf) + 1u))) {
        accel->setProperty("model", modelData);
        modelData->release();
    }

    accel->setProperty("MetalPluginName", "GarnetMetal");
    accel->setProperty("MetalPluginClassName", "GarnetDevice");
    const uint32_t readyVal = garnetmetal::ready_at_publish(
        __atomic_load_n(&gReadyNo, __ATOMIC_ACQUIRE) != 0u, amdgpu::n1c_hung());

    // Derive immutable "Garnet,MemoryCaps" (schema v1) and dynamic "Garnet,MaxBufferLength"
    // from real probed VRAM/BAR0 pools so GarnetMetal lazy probes (e.g. Adobe GPUSniffer)
    // see accurate 8/12/16/32 GiB limits instead of 256 MiB / 128 MiB fallbacks.
    const amdgpu::BringupContext &bctx = garnet_bringup_ctx();
    const uint64_t visPool = bctx.gmc.vram_alloc.is_inited() ? bctx.gmc.vram_alloc.size() : 0ull;
    const uint64_t hiPool  = bctx.gmc.vram_alloc_hi.is_inited() ? bctx.gmc.vram_alloc_hi.size() : 0ull;
    const rdna4native::s1c::MemoryCapsSnap mc = rdna4native::s1c::derive_memory_caps(
        bctx.gmc.real_vram_size, visPool, hiPool,
        bctx.gmc.visible_vram_size, amdgpu::app_vram_cap_bytes());
    const uint64_t maxBufLen = mc.valid ? mc.compositeMaxBuffer : static_cast<uint64_t>(4ull << 30);
    accel->setProperty("Garnet,MaxBufferLength", maxBufLen, 64);
    if (mc.valid) {
        if (OSDictionary *capsDict = OSDictionary::withCapacity(7u)) {
            const char *keys[7] = {
                "version", "physical", "pool", "visible",
                "application_budget", "max_buffer", "composite_max_buffer"
            };
            const uint64_t vals[7] = {
                mc.version, mc.physical, mc.pool, mc.visible,
                mc.applicationBudget, mc.maxBuffer, mc.compositeMaxBuffer
            };
            bool ok = true;
            for (unsigned i = 0u; ok && i < 7u; ++i) {
                OSNumber *num = OSNumber::withNumber(vals[i], 64u);
                ok = num && capsDict->setObject(keys[i], num);
                if (num) num->release();
            }
            if (ok) {
                accel->setProperty("Garnet,MemoryCaps", capsDict);
            }
            capsDict->release();
        }
    }
    accel->setProperty("Garnet,KextBuild", static_cast<uint64_t>(GARNET_KEXT_BUILD), 32);
    accel->setProperty("Garnet,Ready", static_cast<uint64_t>(readyVal), 32);

    publish_gva_properties(accel);

    __atomic_store_n(&gReady, readyVal, __ATOMIC_RELEASE);
    garnet_boot_note_pre_register(garnetboot::Reason::None, 0ull, 1u);
    return kIOReturnSuccess;
}

int32_t op_get_telemetry(void *, int32_t *tempC, uint32_t *fanRpm, uint32_t *validMask) {
    IOService *svc = garnet_driver_service_retained();
    if (!svc) return kIOReturnNotReady;
    const IOReturn rc = static_cast<GarnetDriver *>(svc)->readThermalTelemetry(tempC, fanRpm, validMask);
    svc->release();
    return rc;
}

int32_t op_get_telemetry_v2(void *, struct GarnetTelemetryV2 *out) {
    return amdgpu::telemetry_v2_read(out);
}

int32_t op_get_client_gpu_time(void *, void *token, uint64_t *lastSubmittedAbsTime,
                               uint64_t *accumulatedGpuTimeNs) {
    if (!token) return kIOReturnBadArgument;
    auto *nc = static_cast<IOAccelGarnetNativeClient *>(token);
    return nc->readGpuTime(lastSubmittedAbsTime, accumulatedGpuTimeNs) ? kIOReturnSuccess : kIOReturnNotReady;
}

int32_t op_submitter_open(void *, void *accel, void *task, void *securityId,
                          uint32_t type, void *userClient, void **tokenOut) {
    if (!tokenOut || !accel || !userClient) return kIOReturnBadArgument;
    *tokenOut = nullptr;
    IOAccelGarnetNativeClient *nc = IOAccelGarnetNativeClient::createDelegated(
        static_cast<IOService *>(accel),
        static_cast<task_t>(task),
        securityId,
        type,
        static_cast<IOUserClient *>(userClient));
    if (!nc) return kIOReturnNotPrivileged;
    *tokenOut = nc;
    return kIOReturnSuccess;
}

void op_submitter_close(void *, void *token, uint32_t flags) {
    if (!token) return;
    auto *nc = static_cast<IOAccelGarnetNativeClient *>(token);
    nc->closeDelegated((flags & GARNET_SUBMITTER_CLOSE_RELEASE) != 0u);
}

int32_t op_submitter_external_method(void *, void *token, uint32_t selector,
                                     void *args, void *dispatch, void *target, void *reference) {
    if (!token || !args) return kIOReturnBadArgument;
    auto *nc = static_cast<IOAccelGarnetNativeClient *>(token);
    return nc->externalMethod(selector,
                              static_cast<IOExternalMethodArguments *>(args),
                              static_cast<IOExternalMethodDispatch *>(dispatch),
                              static_cast<OSObject *>(target),
                              reference);
}

int32_t op_submitter_client_memory(void *, void *token, uint32_t type,
                                   uint32_t *options, void **memoryOut) {
    if (!token || !memoryOut) return kIOReturnBadArgument;
    auto *nc = static_cast<IOAccelGarnetNativeClient *>(token);
    IOOptionBits opts = options ? static_cast<IOOptionBits>(*options) : 0u;
    IOMemoryDescriptor *md = nullptr;
    const IOReturn rc = nc->clientMemoryForType(type, &opts, &md);
    if (options) *options = static_cast<uint32_t>(opts);
    *memoryOut = md;
    return rc;
}

constexpr uint64_t kAllCaps =
    GARNET_CAP_VHOOK | GARNET_CAP_NATIVE_OPEN | GARNET_CAP_PRE_REGISTER |
    GARNET_CAP_TELEMETRY | GARNET_CAP_TELEMETRY_V2;

const GarnetMetalOps gOps = {
    /* magic        */ GARNET_METAL_OPS_MAGIC,
    /* abi          */ GARNET_METAL_ABI,
    /* size         */ sizeof(GarnetMetalOps),
    /* kext_build   */ GARNET_KEXT_BUILD,
    /* flags        */ GARNET_METAL_F_SOFTWARE_ONLY,
    /* reserved0    */ 0u,
    /* device_open  */ &op_device_open,
    /* device_close */ &op_device_close,
    /* populate_cfg */ &op_populate_config,
    /* stamp_memory */ &op_stamp_memory,
    /* stamp_va     */ &op_stamp_va,
    /* task_window  */ &op_task_window,
    /* factory_mask */ &op_factory_mask,
    /* mm_hook      */ &op_mm_hook,
    /* trace        */ &op_trace,
    /* vhook        */ &op_vhook,
    /* caps         */ kAllCaps,
    /* reserved1    */ 0ull,
    /* disp_flags   */ GARNET_DISP_F_ON,
    /* reserved2    */ 0u,
    /* disp_hook    */ &op_disp_hook,
    /* pci_device   */ nullptr,
    /* native_open  */ &op_native_open,
    /* pre_register */ &op_pre_register,
    /* get_telem    */ &op_get_telemetry,
    /* get_telem_v2 */ &op_get_telemetry_v2,
    /* get_gpu_time */ &op_get_client_gpu_time,
    /* sub_open     */ &op_submitter_open,
    /* sub_close    */ &op_submitter_close,
    /* sub_extmeth  */ &op_submitter_external_method,
    /* sub_clmem    */ &op_submitter_client_memory,
};

const GarnetMetalOps gOpsOff = {
    /* magic        */ GARNET_METAL_OPS_MAGIC,
    /* abi          */ GARNET_METAL_ABI,
    /* size         */ sizeof(GarnetMetalOps),
    /* kext_build   */ GARNET_KEXT_BUILD,
    /* flags        */ GARNET_METAL_F_SOFTWARE_ONLY,
    /* reserved0    */ 0u,
    /* device_open  */ &op_device_open,
    /* device_close */ &op_device_close,
    /* populate_cfg */ &op_populate_config,
    /* stamp_memory */ &op_stamp_memory,
    /* stamp_va     */ &op_stamp_va,
    /* task_window  */ &op_task_window,
    /* factory_mask */ &op_factory_mask,
    /* mm_hook      */ &op_mm_hook,
    /* trace        */ &op_trace,
    /* vhook        */ &op_vhook,
    /* caps         */ kAllCaps,
    /* reserved1    */ 0ull,
    /* disp_flags   */ 0u,
    /* reserved2    */ 0u,
    /* disp_hook    */ nullptr,
    /* pci_device   */ nullptr,
    /* native_open  */ &op_native_open,
    /* pre_register */ &op_pre_register,
    /* get_telem    */ &op_get_telemetry,
    /* get_telem_v2 */ &op_get_telemetry_v2,
    /* get_gpu_time */ &op_get_client_gpu_time,
    /* sub_open     */ &op_submitter_open,
    /* sub_close    */ &op_submitter_close,
    /* sub_extmeth  */ &op_submitter_external_method,
    /* sub_clmem    */ &op_submitter_client_memory,
};

} // namespace

namespace garnet_accel_link {

const GarnetMetalOps *ops() {
    IOService *svc = garnet_driver_service_retained();
    const bool hasConsole = svc ? static_cast<GarnetDriver *>(svc)->hasConsoleFramebuffer() : false;
    if (svc) svc->release();
    return garnetboot::display_boot_enabled(rdna4disp_latched_on(), hasConsole) ? &gOps : &gOpsOff;
}

IOReturn offer(GarnetDriver *d) {
    if (!d || !d->pci()) return kIOReturnBadArgument;
    d->pci()->setProperty(GARNET_METAL_LINK_PROPERTY, kOSBooleanTrue);
    d->pci()->registerService();
    return kIOReturnSuccess;
}

void rematch(GarnetDriver *d) {
    if (!d || !d->pci()) return;
    d->pci()->setProperty(GARNET_METAL_LINK_PROPERTY, kOSBooleanTrue);
    d->pci()->registerService();
}

void withdraw_offer(GarnetDriver *d) {
    if (!d || !d->pci()) return;
    d->pci()->removeProperty(GARNET_METAL_LINK_PROPERTY);
}

IOService *accelerator() {
    return __atomic_load_n(&gAccel, __ATOMIC_ACQUIRE);
}

void hung_latched() {
    __atomic_store_n(&gReadyNo, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gReady, garnetmetal::kReadyNo, __ATOMIC_RELEASE);
    IOService *a = __atomic_load_n(&gAccel, __ATOMIC_ACQUIRE);
    if (a) a->setProperty("Garnet,Ready", static_cast<uint64_t>(garnetmetal::kReadyNo), 32);
}

bool set_accel_data(const char *key, const void *b, uint32_t n) {
    IOService *a = __atomic_load_n(&gAccel, __ATOMIC_ACQUIRE);
    if (!a || !key || !b || n == 0u) return false;
    OSData *d = OSData::withBytes(b, n);
    if (!d) return false;
    const bool ok = a->setProperty(key, d);
    d->release();
    return ok;
}

bool set_accel_number(const char *key, uint64_t v) {
    IOService *a = __atomic_load_n(&gAccel, __ATOMIC_ACQUIRE);
    if (!a || !key) return false;
    return a->setProperty(key, v, 64);
}

bool ready() {
    return __atomic_load_n(&gReady, __ATOMIC_ACQUIRE) != 0u && !amdgpu::n1c_hung();
}

bool ever_linked() {
    return __atomic_load_n(&gEverLinked, __ATOMIC_ACQUIRE) != 0u;
}

void shutdown(GarnetDriver *d) {
    withdraw_offer(d);
    __atomic_store_n(&gReady, 0u, __ATOMIC_RELEASE);
}

} // namespace garnet_accel_link
