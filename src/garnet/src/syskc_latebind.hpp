//
//  syskc_latebind.hpp — Opt-in BootKC late-binding interface for Garnet.kext.
//
//  When GARNET_BOOTKC_LATEBIND=0 (default AuxKC builds), this module is a
//  zero-overhead no-op unless diagnostic boot-arg `garnet-bootkc=1` is passed.
//  When GARNET_BOOTKC_LATEBIND=1, it resolves IOGraphicsFamily from
//  SystemKernelExtensions.kc after APFS root mount, verifies KASLR slide,
//  live LC_UUID, IOFramebuffer / IOI2CInterface / IODisplayParameterHandler
//  vtables + prologues, synthesizes runtime vtables, registers
//  AMDGarnetPrimaryFramebuffer, GarnetI2CInterface, and
//  GarnetDisplayParameterHandler via OSMetaClass::preModLoad/postModLoad,
//  and publishes the AMDGarnetPrimaryFramebuffer personality into IOCatalogue.
//
#pragma once

#include <stdint.h>
#include <IOKit/IOReturn.h>
#include "syskc_latebind_pure.h"

class GarnetDriver;
class IOPCIDevice;
class IOService;
class OSArray;
class OSDictionary;
class OSMetaClass;
class OSObject;
class OSSymbol;

namespace garnet_latebind {

enum class DisplayKeyId : uint8_t {
    kParameters = 0,
    kBrightness,
    kContrast,
    kSpeakerVolume,
    kAudioMute,
    kParametersCommit,
    kCapabilityString,
    kCount,
};

bool on_driver_ready(GarnetDriver *driver);
bool wait_until_settled(uint32_t maxWaitMs, LateBindStatus *outStatus = nullptr);
void on_driver_stop();
const char *runtime_status_string();
bool ddc_supported();
void release_boot_fb_hold_for_pci(IOPCIDevice *pci, bool triggerRematch = true);
bool is_boot_fb_hold_released_for_pci(IOPCIDevice *pci);

// Runtime parent dispatch helpers used by AMDGarnetPrimaryFramebuffer & GarnetDisplayDdc
// when compiled with GARNET_BOOTKC_LATEBIND=1 (zero static SysKC symbol imports).
bool     parent_fb_start(void *self, IOService *provider);
void     parent_fb_stop(void *self, IOService *provider);
void     parent_fb_free(void *self);
IOReturn parent_fb_message(void *self, uint32_t type, IOService *provider, void *argument);
IOReturn parent_fb_set_properties(void *self, OSObject *properties);
IOReturn parent_fb_validate_detailed_timing(void *self, void *description, uint64_t descripSize);
IOReturn parent_fb_set_detailed_timings(void *self, OSArray *array);
IOReturn parent_fb_set_attribute(void *self, uint32_t attribute, uintptr_t value);
IOReturn parent_fb_get_attribute(void *self, uint32_t attribute, uintptr_t *value);
IOReturn parent_fb_set_attribute_for_connection(void *self, int32_t connectIndex,
                                                uint32_t attribute, uintptr_t value);
IOReturn parent_fb_get_attribute_for_connection(void *self, int32_t connectIndex,
                                                uint32_t attribute, uintptr_t *value);
IOReturn parent_fb_handle_event(void *self, int event, void *info);
bool     parent_fb_convert_cursor_image(void *self, void *cursorImage, void *desc, void *info);

IOService      *create_late_i2c_interface(uint32_t headIndex, uint64_t interfaceId, bool isDp);
bool            register_late_i2c_interface(IOService *i2cObj, uint64_t interfaceId);
IOService      *create_late_display_param_handler(uint32_t headIndex);
bool            late_display_add_parameter(OSDictionary *params, const OSSymbol *paramName,
                                           int32_t minVal, int32_t maxVal);
bool            late_display_set_parameter(OSDictionary *params, const OSSymbol *paramName,
                                           int32_t value);
const OSSymbol *late_display_key(DisplayKeyId key);
const OSMetaClass *primary_fb_metaclass();

} // namespace garnet_latebind
