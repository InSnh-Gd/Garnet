// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn_scanout_mt.h: Multi-pipe VBL sampling declarations for DCN scanout.
#pragma once

#include <stdint.h>

namespace rdna4dcn {

bool vblSampleForOtg(uint32_t otg,
                     uint64_t fallbackPixClkHz,
                     uint64_t *periodNsOut,
                     uint64_t *delayNsOut,
                     uint64_t *nowAbsOut);
void vblInvalidateOtg(uint32_t otg);

} // namespace rdna4dcn
