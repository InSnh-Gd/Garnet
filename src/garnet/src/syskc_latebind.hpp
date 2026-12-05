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
#include "syskc_latebind_pure.h"

class GarnetDriver;

namespace garnet_latebind {

// Invoked from GarnetDriver::start() after GPU bring-up & APFS root mount.
// Returns true when BootKC late-binding is not needed (AuxKC default), armed,
// or asynchronously waiting for SystemKernelExtensions.kc families to load;
// returns false on immediate fail-closed gate failure when GARNET_BOOTKC_LATEBIND=1.
bool on_driver_ready(GarnetDriver *driver);

// Wait up to maxWaitMs for any deferred BootKC late-bind worker to settle.
// Returns true once settled (or if no worker is active) and writes the current
// status to outStatus when non-null.
bool wait_until_settled(uint32_t maxWaitMs, LateBindStatus *outStatus = nullptr);

// Clean teardown on GarnetDriver::stop() / unload path.
void on_driver_stop();

// Human-readable status string published to IORegistry ("Garnet,BootKCLateBind").
const char *runtime_status_string();

} // namespace garnet_latebind
