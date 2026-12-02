//
//  accel_latebind.hpp — Opt-in BootKC late-binding entrypoint for GarnetAccel.kext
//  (compiled active when GARNET_BOOTKC_LATEBIND=1; untouched AuxKC when 0).
//
#pragma once

namespace garnetaccel_latebind {

// Demand-loads SysKC families, runs the 14-class / 2,768-slot structural +
// vtable parity gate, and registers late-bound OSMetaClass singletons only
// when 100% of checks pass. Fail-closed on any mismatch.
bool init_latebind_bootkc();

// Clean shutdown hook on kext stop.
void shutdown_latebind_bootkc();

// Human-readable verdict string for diagnostics.
const char *latebind_status_name();

} // namespace garnetaccel_latebind
