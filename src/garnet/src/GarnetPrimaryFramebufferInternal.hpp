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
#include "dcn/dcn41_ddc_pad_pure.h"
#include "dcn/dcn41_det_pure.h"
#include "dcn/dcn41_modeset.h"
#include "dcn/dcn_audio_pure.h"

namespace garnet_primary_fb_internal {

extern IOLock                      *gPrimaryFbRegLock;
extern AMDGarnetPrimaryFramebuffer *gPrimaryFb;
extern volatile uint32_t            gSystemTransitionsBlocked;

struct PrimaryHwCookie {
    GarnetDriver                  *drv { nullptr };
    const rdna4aux::ActiveOutput  *out { nullptr };
    const char                    *tag { "primaryfb" };
    uint32_t                       maxDispClkKhz { 0u };
    uint32_t                       maxDppClkKhz  { 0u };
};

void                         ensure_primary_fb_lock();
AMDGarnetPrimaryFramebuffer *retain_primary_fb();
uint64_t                     fb_now_ns();
rdna4modeset::Hw             make_modeset_hw(PrimaryHwCookie *cookie);
rdna4ddcpad::DdcPadHw        make_ddc_pad_hw(PrimaryHwCookie *cookie);
rdna4audio::AudioHw          make_audio_hw(PrimaryHwCookie *cookie);
rdna4det::Hw                 make_det_hw(PrimaryHwCookie *cookie);
void                         query_max_display_clocks(GarnetDriver *drv,
                                                      uint32_t *maxDispKhz,
                                                      uint32_t *maxDppKhz);

} // namespace garnet_primary_fb_internal

#endif /* !GARNET_BOOTKC_LATEBIND */

#endif /* GarnetPrimaryFramebufferInternal_hpp */
