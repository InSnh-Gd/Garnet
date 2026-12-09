// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// SMCGarnetGPU.kext: VirtualSMC plugin exposing Garnet RDNA 4 GPU thermal,
// power, and opt-in fan telemetry through standard Apple SMC keys.

#include <Headers/kern_api.hpp>
#include <Headers/kern_util.hpp>
#include <Headers/kern_version.hpp>
#include <Headers/plugin_start.hpp>
#include <VirtualSMCSDK/kern_vsmcapi.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>

#include "amd/garnet_boot_watchdog_pure.h"
#include "smc_fan_bridge.hpp"

OSDefineMetaClassAndStructors(SMCGarnetGPU, IOService)

bool ADDPR(debugEnabled) = false;
uint32_t ADDPR(debugPrintDelay) = 0;

namespace {

bool gPluginAllowed = false;
bool gGarnetDisabled = false;
bool gEnableFans = false;

static const char *kBootArgOff[] = {
    "-garnet-smcoff",
};

static const char *kBootArgDebug[] = {
    "-garnet-smcdbg",
};

static const char *kBootArgBeta[] = {
    "-garnet-smcbeta",
};

void parse_garnet_smc_boot_args() {
    uint32_t garnetVal = 1u;
    if (PE_parse_boot_argn("garnet", &garnetVal, sizeof(garnetVal)) && garnetVal == 0u) {
        gGarnetDisabled = true;
    } else {
        gGarnetDisabled = false;
    }

    uint32_t fansVal = 0u;
    if (PE_parse_boot_argn("garnet-smc-fans", &fansVal, sizeof(fansVal)) && fansVal == 1u) {
        gEnableFans = true;
    } else {
        gEnableFans = false;
    }
}

bool is_garnet_watchdog_parked(const IOService *boundDriver) {
    uint32_t wdArg = 1u;
    const bool wdBypass =
        PE_parse_boot_argn("garnet-watchdog", &wdArg, sizeof(wdArg)) && wdArg == 0u;
    if (wdBypass) return false;
    // If a live GarnetDriver is already bound or published in IORegistry, it is active.
    if (boundDriver != nullptr) return false;
    if (OSDictionary *drvMatch = IOService::serviceMatching("GarnetDriver")) {
        IOService *drv = IOService::copyMatchingService(drvMatch);
        drvMatch->release();
        if (drv) {
            drv->release();
            return false;
        }
    }
    OSDictionary *nvMatch = IOService::serviceMatching("IODTNVRAM");
    if (!nvMatch) return false;
    IOService *nvram = IOService::waitForMatchingService(nvMatch, 0);
    nvMatch->release();
    if (!nvram) return false;
    OSObject *prop = nvram->copyProperty(GARNET_WATCHDOG_NVRAM_KEY);
    nvram->release();
    if (!prop) return false;
    uint32_t count = 0u;
    if (OSData *data = OSDynamicCast(OSData, prop)) {
        count = garnet_watchdog_parse_count(
            static_cast<const uint8_t *>(data->getBytesNoCopy()), data->getLength());
    } else if (OSString *str = OSDynamicCast(OSString, prop)) {
        count = garnet_watchdog_parse_count(
            reinterpret_cast<const uint8_t *>(str->getCStringNoCopy()), str->getLength());
    }
    prop->release();
    return garnet_watchdog_decide(true, wdBypass, count).decision == kWatchdogPark;
}

SMC_KEY_TYPE wire_to_smc_type(garnet_smc::SmcWireType t) {
    switch (t) {
    case garnet_smc::SmcWireType::Sp78:   return SmcKeyTypeSp78;
    case garnet_smc::SmcWireType::Flt:    return SmcKeyTypeFloat;
    case garnet_smc::SmcWireType::Fpe2:   return SmcKeyTypeFpe2;
    case garnet_smc::SmcWireType::Uint8:  return SmcKeyTypeUint8;
    case garnet_smc::SmcWireType::Uint16: return SmcKeyTypeUint16;
    case garnet_smc::SmcWireType::Fds:    return SmcKeyTypeFds;
    }
    return SmcKeyTypeUint8;
}

class GarnetReadOnlyValue : public VirtualSMCValue {
public:
    GarnetReadOnlyValue(const SMCGarnetGPU *owner, garnet_smc::SmcKeyKind kind)
        : owner_(owner), kind_(kind) {}

protected:
    SMC_RESULT readAccess() override {
        garnet_smc::smc_eval_key_read(owner_->binding(), kind_, data, size);
        return SmcSuccess;
    }

private:
    const SMCGarnetGPU    *owner_;
    garnet_smc::SmcKeyKind kind_;
};

void garnet_smc_plugin_start() {
    parse_garnet_smc_boot_args();
    gPluginAllowed = true;
}

} // namespace

PluginConfiguration ADDPR(config) {
    xStringify(PRODUCT_NAME),
    parseModuleVersion(xStringify(MODULE_VERSION)),
    LiluAPI::AllowNormal | LiluAPI::AllowInstallerRecovery | LiluAPI::AllowSafeMode,
    kBootArgOff,
    arrsize(kBootArgOff),
    kBootArgDebug,
    arrsize(kBootArgDebug),
    kBootArgBeta,
    arrsize(kBootArgBeta),
    KernelVersion::BigSur,
    KernelVersion::Tahoe,
    garnet_smc_plugin_start,
};

IOService *SMCGarnetGPU::probe(IOService *provider, SInt32 *score) {
    if (!gPluginAllowed) {
        return nullptr;
    }
    return IOService::probe(provider, score);
}

void SMCGarnetGPU::setupKeys() {
    garnet_smc::SmcKeyDesc descs[garnet_smc::kSmcMaxKeyCount]{};
    size_t count = garnet_smc::smc_collect_keys(gEnableFans, descs, garnet_smc::kSmcMaxKeyCount);

    static const SMC_DATA zeroBuf[16] = {};
    SMC_DATA f0idBuf[16] = {};
    garnet_smc::smc_fill_f0id(f0idBuf);

    for (size_t i = 0; i < count; ++i) {
        const auto &d = descs[i];
        VirtualSMCValue *val = nullptr;
        if (d.kind == garnet_smc::SmcKeyKind::FanNum) {
            val = VirtualSMCAPI::valueWithUint8(
                1u, nullptr, SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ);
        } else if (d.kind == garnet_smc::SmcKeyKind::FanId) {
            val = VirtualSMCAPI::valueWithData(
                f0idBuf, sizeof(f0idBuf), SmcKeyTypeFds, nullptr,
                SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ);
        } else if (d.kind == garnet_smc::SmcKeyKind::FanTarget) {
            val = garnet_smc_make_fan_target_value(this);
        } else if (d.kind == garnet_smc::SmcKeyKind::FanMode) {
            val = garnet_smc_make_fan_mode_value(this);
        } else if (d.kind == garnet_smc::SmcKeyKind::FanForceMask) {
            val = garnet_smc_make_fan_force_mask_value(this);
        } else {
            val = VirtualSMCAPI::valueWithData(
                zeroBuf, d.size, wire_to_smc_type(d.wire_type),
                new GarnetReadOnlyValue(this, d.kind),
                SMC_KEY_ATTRIBUTE_READ);
        }
        if (val) {
            VirtualSMCAPI::addKey(d.key, vsmcPlugin.data, val);
        }
    }

    qsort(const_cast<VirtualSMCKeyValue *>(vsmcPlugin.data.data()),
          vsmcPlugin.data.size(),
          sizeof(VirtualSMCKeyValue),
          VirtualSMCKeyValue::compare);
}

bool SMCGarnetGPU::start(IOService *provider) {
    if (!gPluginAllowed) {
        return false;
    }
    if (!IOService::start(provider)) {
        SYSLOG("gsmc", "failed to start parent IOService");
        return false;
    }

    setProperty("VersionInfo", kextVersion);
    setProperty("Garnet,SMCBound", 0ULL, 32u);
    setProperty("Garnet,SMCFansEnabled", gEnableFans ? 1ULL : 0ULL, 32u);

    if (!garnet_smc::smc_should_submit_plugin(gGarnetDisabled)) {
        SYSLOG("gsmc", "garnet=0 active; skipping VirtualSMC plugin registration");
        return true;
    }
    if (is_garnet_watchdog_parked(boundDriver_)) {
        setProperty("Garnet,SMCParked", 1ULL, 32u);
        SYSLOG("gsmc", "boot watchdog parked; skipping VirtualSMC GPU sensor registration");
        return true;
    }

    if (gEnableFans) {
        fanDebounceCall_ = thread_call_allocate(fanDebounceEntry, this);
    }

    OSDictionary *matchPublish = IOService::serviceMatching("GarnetDriver");
    if (matchPublish) {
        publishNotifier_ = IOService::addMatchingNotification(
            gIOPublishNotification, matchPublish,
            driverPublishHandler, this, nullptr, 0);
        matchPublish->release();
    }

    OSDictionary *matchTerm = IOService::serviceMatching("GarnetDriver");
    if (matchTerm) {
        terminateNotifier_ = IOService::addMatchingNotification(
            gIOTerminatedNotification, matchTerm,
            driverTerminateHandler, this, nullptr, 0);
        matchTerm->release();
    }

    vsmcNotifier_ = VirtualSMCAPI::registerHandler(vsmcNotificationHandler, this);
    if (!vsmcNotifier_) {
        SYSLOG("gsmc", "VirtualSMCAPI::registerHandler failed");
        return false;
    }

    registerService();
    return true;
}

void SMCGarnetGPU::stop(IOService *provider) {
    if (publishNotifier_) {
        publishNotifier_->remove();
        publishNotifier_ = nullptr;
    }
    if (terminateNotifier_) {
        terminateNotifier_->remove();
        terminateNotifier_ = nullptr;
    }
    if (fanDebounceCall_) {
        thread_call_cancel_wait(fanDebounceCall_);
        thread_call_free(fanDebounceCall_);
        fanDebounceCall_ = nullptr;
    }
    binding_.unbind();
    boundDriver_ = nullptr;
    setProperty("Garnet,SMCBound", 0ULL, 32u);
    IOService::stop(provider);
}

void SMCGarnetGPU::onGarnetDriverMatched(IOService *driver) {
    if (!driver) return;
    const GarnetSmcOpsV1 *ops = nullptr;
    IOReturn ret = driver->callPlatformFunction(
        GARNET_SMC_FN_SYMBOL, false, &ops, nullptr, nullptr, nullptr);
    if (ret != kIOReturnSuccess || !ops) {
        DBGLOG("gsmc", "GarnetDriver platform ops unavailable (%X)", ret);
        return;
    }
    if (!binding_.bind(ops)) {
        SYSLOG("gsmc", "GarnetSmcOpsV1 validation failed");
        return;
    }
    // Never retain GarnetDriver; track pointer only to match terminate events.
    boundDriver_ = driver;
    setProperty("Garnet,SMCBound", 1ULL, 32u);
    DBGLOG("gsmc", "bound to GarnetDriver (epoch=%llu)",
           static_cast<unsigned long long>(binding_.epoch()));
}

void SMCGarnetGPU::onGarnetDriverTerminated(IOService *driver) {
    if (!driver || (boundDriver_ && driver != boundDriver_)) return;
    binding_.unbind();
    boundDriver_ = nullptr;
    setProperty("Garnet,SMCBound", 0ULL, 32u);
    DBGLOG("gsmc", "unbound from GarnetDriver (epoch=%llu)",
           static_cast<unsigned long long>(binding_.epoch()));
}

bool SMCGarnetGPU::vsmcNotificationHandler(void *sensors, void *,
                                           IOService *vsmc, IONotifier *) {
    auto *self = static_cast<SMCGarnetGPU *>(sensors);
    if (!self || !vsmc) return false;
    if (!garnet_smc::smc_should_submit_plugin(gGarnetDisabled) ||
        is_garnet_watchdog_parked(self->boundDriver_)) {
        return false;
    }
    if (__atomic_exchange_n(&self->keysSubmitted_, 1u, __ATOMIC_ACQ_REL) == 0u) {
        self->setupKeys();
    }
    auto ret = vsmc->callPlatformFunction(
        VirtualSMCAPI::SubmitPlugin, true, self, &self->vsmcPlugin,
        nullptr, nullptr);
    if (ret == kIOReturnSuccess) {
        DBGLOG("gsmc", "submitted plugin to VirtualSMC");
        return true;
    }
    if (ret != kIOReturnUnsupported) {
        SYSLOG("gsmc", "VirtualSMC plugin submission failed (%X)", ret);
    }
    return false;
}

bool SMCGarnetGPU::driverPublishHandler(void *target, void *,
                                        IOService *newService, IONotifier *) {
    auto *self = static_cast<SMCGarnetGPU *>(target);
    if (self && newService) {
        self->onGarnetDriverMatched(newService);
    }
    return true;
}

bool SMCGarnetGPU::driverTerminateHandler(void *target, void *,
                                          IOService *service, IONotifier *) {
    auto *self = static_cast<SMCGarnetGPU *>(target);
    if (self && service) {
        self->onGarnetDriverTerminated(service);
    }
    return true;
}

extern "C" kern_return_t smc_garnet_gpu_kmod_start(kmod_info_t *, void *) {
    lilu_get_boot_args("liludelay", &ADDPR(debugPrintDelay),
                       sizeof(ADDPR(debugPrintDelay)));

    auto error = lilu.requestAccess();
    if (error == LiluAPI::Error::NoError) {
        error = lilu.shouldLoad(
            ADDPR(config).product, ADDPR(config).version, ADDPR(config).runmode,
            ADDPR(config).disableArg, ADDPR(config).disableArgNum,
            ADDPR(config).debugArg, ADDPR(config).debugArgNum,
            ADDPR(config).betaArg, ADDPR(config).betaArgNum,
            ADDPR(config).minKernel, ADDPR(config).maxKernel,
            ADDPR(debugEnabled));
        if (error == LiluAPI::Error::NoError) {
            ADDPR(config).pluginStart();
        } else {
            SYSLOG("gsmc", "Lilu declined plugin load (%d)", error);
        }
        lilu.releaseAccess();
    } else {
        SYSLOG("gsmc", "failed to contact Lilu (%d)", error);
    }

    if (checkKernelArgument("-vsmcdbg") || checkKernelArgument("-liludbgall")) {
        ADDPR(debugEnabled) = true;
    }
    return KERN_SUCCESS;
}

extern "C" kern_return_t smc_garnet_gpu_kmod_stop(kmod_info_t *, void *) {
    // VirtualSMC plugins cannot be safely unloaded after submitting keys.
    return gPluginAllowed ? KERN_FAILURE : KERN_SUCCESS;
}
