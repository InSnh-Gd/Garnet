//
//  syskc_latebind.hpp — Opt-in BootKC late-binding interface for Garnet.kext.
//
//  When GARNET_BOOTKC_LATEBIND=0 (default AuxKC builds), this module is a
//  zero-overhead no-op unless diagnostic boot-arg `garnet-bootkc=1` is passed.
//  When GARNET_BOOTKC_LATEBIND=1, it resolves IOGraphicsFamily from
//  SystemKernelExtensions.kc after APFS root mount, verifies KASLR slide,
//  live LC_UUID, IOFramebuffer class size (464), 350-slot vtable + prologues,
//  synthesizes the runtime vtable, and registers AMDGarnetPrimaryFramebuffer
//  via OSMetaClass::preModLoad/postModLoad without static IOGraphicsFamily links.
//
#pragma once

#include <stdint.h>

class GarnetDriver;

namespace garnet_latebind {

// Invoked from GarnetDriver::start() after GPU bring-up & APFS root mount.
// Returns true when BootKC late-binding is not needed (AuxKC default) or succeeded;
// returns false on fail-closed gate failure when GARNET_BOOTKC_LATEBIND=1.
bool on_driver_ready(GarnetDriver *driver);

// Clean teardown on GarnetDriver::stop() / unload path.
void on_driver_stop();

// Human-readable status string published to IORegistry ("Garnet,BootKCLateBind").
const char *runtime_status_string();

} // namespace garnet_latebind
