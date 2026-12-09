// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// Non-blocking VirtualSMC fan write handlers (F0Tg, F0Md, FS! ).
// VirtualSMC invokes update/writeAccess under IOSimpleLock; writes only stage
// atomic state and schedule a 100 ms thread_call_enter_delayed flush.

#include <kern/clock.h>
#include <VirtualSMCSDK/kern_vsmcapi.hpp>

#include "smc_fan_bridge.hpp"

namespace {

uint64_t current_time_ns() {
    uint64_t now = 0;
    clock_get_uptime(&now);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(now, &ns);
    return ns;
}

class GarnetFanTargetValue : public VirtualSMCValue {
public:
    explicit GarnetFanTargetValue(SMCGarnetGPU *owner) : owner_(owner) {}

protected:
    SMC_RESULT readAccess() override {
        garnet_smc::smc_eval_key_read(owner_->binding(),
                                      garnet_smc::SmcKeyKind::FanTarget,
                                      data, size);
        return SmcSuccess;
    }

    SMC_RESULT update(const SMC_DATA *src) override {
        SMC_RESULT r = VirtualSMCValue::update(src);
        if (r != SmcSuccess) return r;
        uint16_t rpm = garnet_smc::smc_decode_fpe2(src);
        owner_->fanDebounce().stage_target_rpm(rpm, current_time_ns());
        owner_->scheduleFanDebounce();
        return SmcSuccess;
    }

private:
    SMCGarnetGPU *owner_;
};

class GarnetFanModeValue : public VirtualSMCValue {
public:
    explicit GarnetFanModeValue(SMCGarnetGPU *owner) : owner_(owner) {}

protected:
    SMC_RESULT readAccess() override {
        garnet_smc::smc_eval_key_read(owner_->binding(),
                                      garnet_smc::SmcKeyKind::FanMode,
                                      data, size);
        return SmcSuccess;
    }

    SMC_RESULT update(const SMC_DATA *src) override {
        SMC_RESULT r = VirtualSMCValue::update(src);
        if (r != SmcSuccess) return r;
        owner_->fanDebounce().stage_mode(src[0], current_time_ns());
        owner_->scheduleFanDebounce();
        return SmcSuccess;
    }

private:
    SMCGarnetGPU *owner_;
};

class GarnetFanForceMaskValue : public VirtualSMCValue {
public:
    explicit GarnetFanForceMaskValue(SMCGarnetGPU *owner) : owner_(owner) {}

protected:
    SMC_RESULT readAccess() override {
        garnet_smc::smc_eval_key_read(owner_->binding(),
                                      garnet_smc::SmcKeyKind::FanForceMask,
                                      data, size);
        return SmcSuccess;
    }

    SMC_RESULT update(const SMC_DATA *src) override {
        SMC_RESULT r = VirtualSMCValue::update(src);
        if (r != SmcSuccess) return r;
        uint16_t mask = garnet_smc::smc_decode_ui16_be(src);
        owner_->fanDebounce().stage_force_mask(mask, current_time_ns());
        owner_->scheduleFanDebounce();
        return SmcSuccess;
    }

private:
    SMCGarnetGPU *owner_;
};

} // namespace

void SMCGarnetGPU::scheduleFanDebounce() {
    if (!fanDebounceCall_) return;
    uint64_t deadline = 0;
    clock_interval_to_deadline(100u, kMillisecondScale, &deadline);
    thread_call_enter_delayed(fanDebounceCall_, deadline);
}

void SMCGarnetGPU::flushFanDebounce() {
    fanDebounce_.flush(binding_, current_time_ns(), true);
}

void SMCGarnetGPU::fanDebounceEntry(thread_call_param_t param0,
                                    thread_call_param_t) {
    auto *self = static_cast<SMCGarnetGPU *>(param0);
    if (self) {
        self->flushFanDebounce();
    }
}

VirtualSMCValue *garnet_smc_make_fan_target_value(SMCGarnetGPU *owner) {
    static const SMC_DATA zero2[2] = {0, 0};
    return VirtualSMCAPI::valueWithData(
        zero2, sizeof(zero2), SmcKeyTypeFpe2,
        new GarnetFanTargetValue(owner),
        SMC_KEY_ATTRIBUTE_WRITE | SMC_KEY_ATTRIBUTE_READ);
}

VirtualSMCValue *garnet_smc_make_fan_mode_value(SMCGarnetGPU *owner) {
    return VirtualSMCAPI::valueWithUint8(
        0u, new GarnetFanModeValue(owner),
        SMC_KEY_ATTRIBUTE_WRITE | SMC_KEY_ATTRIBUTE_READ);
}

VirtualSMCValue *garnet_smc_make_fan_force_mask_value(SMCGarnetGPU *owner) {
    return VirtualSMCAPI::valueWithUint16(
        0u, new GarnetFanForceMaskValue(owner),
        SMC_KEY_ATTRIBUTE_WRITE | SMC_KEY_ATTRIBUTE_READ);
}
