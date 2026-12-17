// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// GarnetDisplayDdc.hpp: Zero-fbLock GarnetI2CInterface, GarnetDisplayParameterHandler,
// and decoupled per-head display DDC/CI lifecycle facade for AMDGarnetPrimaryFramebuffer
// and secondary GarnetDisplayNub framebuffers.

#ifndef GARNET_DISPLAY_DDC_HPP
#define GARNET_DISPLAY_DDC_HPP

#include <stdint.h>

#ifndef GARNET_BOOTKC_LATEBIND
#define GARNET_BOOTKC_LATEBIND 0
#endif

#include <IOKit/IOService.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <IOKit/i2c/IOI2CInterface.h>
#if !GARNET_BOOTKC_LATEBIND
#include <IOKit/graphics/IODisplay.h>
#include <IOKit/graphics/IOFramebuffer.h>
#endif

#include "dcn41_ddc_ci_pure.h"

struct GarnetDdcHeadConfig {
    uint32_t headIndex = 0u;    // 0..3
    bool isDp = false;          // true = DisplayPort (DP_AUX), false = HDMI/DVI (DC_I2C)
    uint8_t ddcLine = 0u;       // 0..3 for HDMI/DVI DC_I2C
    uint8_t auxInst = 0u;       // 0..3 for DP_AUX0..3
    uint8_t hpdInst = 0u;       // 0..3 for HPD0..3
    bool mstActive = false;     // direct AUX DDC/CI gated to SST
    bool hdr10Active = false;   // current HDR10 PQ state
    uint64_t interfaceId = 0u;  // 0 = derive from framebuffer registry ID + headIndex
};

#if !GARNET_BOOTKC_LATEBIND

// Overrides IOI2CInterface::startIO directly on Garnet per-bus locks without acquiring fbLock.
class GarnetI2CInterface : public IOI2CInterface {
    OSDeclareDefaultStructors(GarnetI2CInterface)

public:
    static GarnetI2CInterface *withHead(uint32_t headIndex, uint64_t interfaceId, bool isDp);
    IOReturn startIO(IOI2CRequest *request) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;

private:
    uint32_t fHeadIndex { 0u };
    bool fIsDp { false };
};

// Auto-discovered by IODisplay::searchParameterHandlers on the parent IOFramebuffer.
// Publishes only hardware-verified VCP parameters; writes return in < 10 us into a coalesced worker.
class GarnetDisplayParameterHandler : public IODisplayParameterHandler {
    OSDeclareDefaultStructors(GarnetDisplayParameterHandler)

public:
    static GarnetDisplayParameterHandler *withHead(uint32_t headIndex);

    bool setDisplay(IODisplay *display) APPLE_KEXT_OVERRIDE;
    bool doIntegerSet(OSDictionary *params, const OSSymbol *paramName,
                      UInt32 value) APPLE_KEXT_OVERRIDE;
    bool doDataSet(const OSSymbol *paramName, OSData *value) APPLE_KEXT_OVERRIDE;
    bool doUpdate(void) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;

private:
    uint32_t fHeadIndex { 0u };
};

#endif  // !GARNET_BOOTKC_LATEBIND

class OSData;
class OSDictionary;
class OSSymbol;

// Clean C++ lifecycle facade for AMDGarnetPrimaryFramebuffer and GarnetDisplayNub.
bool garnet_ddc_attach_display(IOService *fb, const GarnetDdcHeadConfig &cfg);
void garnet_ddc_detach_display(uint32_t headIndex);
void garnet_ddc_on_hpd(uint32_t headIndex, bool connected,
                       const GarnetDdcHeadConfig *updatedCfg = nullptr);
void garnet_ddc_on_s3_suspend(uint32_t headIndex);
void garnet_ddc_on_s3_resume(uint32_t headIndex);
void garnet_ddc_on_dpms(uint32_t headIndex, bool blanked);
void garnet_ddc_on_modeset_complete(uint32_t headIndex);
void garnet_ddc_set_hdr_active(uint32_t headIndex, bool hdr10Active);
void garnet_ddc_sync_hdr_refwhite(uint32_t headIndex, uint32_t effNits, uint32_t sliderMaxNits);
IOReturn garnet_ddc_do_i2c_request(uint32_t headIndex, IOI2CRequest *request);
IOReturn garnet_ddc_late_i2c_start_io(uint32_t headIndex, IOI2CRequest *request);
void garnet_ddc_late_i2c_stop(uint32_t headIndex);
bool garnet_ddc_late_param_set_display(uint32_t headIndex, IOService *display);
bool garnet_ddc_late_param_do_integer_set(uint32_t headIndex, OSDictionary *params,
                                          const OSSymbol *paramName, uint32_t value);
bool garnet_ddc_late_param_do_data_set(uint32_t headIndex, const OSSymbol *paramName,
                                       OSData *value);
bool garnet_ddc_late_param_do_update(uint32_t headIndex);
void garnet_ddc_late_param_stop(uint32_t headIndex);

#endif  // GARNET_DISPLAY_DDC_HPP
