// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetPrimaryFramebufferInternal.hpp: Private shared globals & helpers
// across the 6 decomposed AMDGarnetPrimaryFramebuffer translation units.

#ifndef GarnetPrimaryFramebufferInternal_hpp
#define GarnetPrimaryFramebufferInternal_hpp

#include "GarnetPrimaryFramebuffer.hpp"

#if !GARNET_BOOTKC_LATEBIND

#include <kern/clock.h>
#include "GarnetDriver.hpp"

namespace garnet_primary_fb_internal {

extern IOLock                      *gPrimaryFbRegLock;
extern AMDGarnetPrimaryFramebuffer *gPrimaryFb;
extern volatile uint32_t            gSystemTransitionsBlocked;

void                         ensure_primary_fb_lock();
AMDGarnetPrimaryFramebuffer *retain_primary_fb();
uint64_t                     fb_now_ns();

} // namespace garnet_primary_fb_internal

#endif /* !GARNET_BOOTKC_LATEBIND */

#endif /* GarnetPrimaryFramebufferInternal_hpp */
